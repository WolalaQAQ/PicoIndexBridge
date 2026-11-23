#include "live_state_reader.h"
#include "pib/tracking_client_hook.h"
#include "../../../protocol/pib_protocol.h"
#include "shadowhook.h"
#include "xdl.h"

#include <android/log.h>
#include <dlfcn.h>
#include <link.h>
#include <pthread.h>

#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <initializer_list>
#include <string>
#include <utility>
#include <vector>

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, "pib-vrshell", __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, "pib-vrshell", __VA_ARGS__)

namespace {

struct Object;
struct Domain;
struct Assembly;
struct Image;
struct Class;
struct Method;
struct Type;
struct Field;
struct Thread;

struct Api {
    Domain* (*domain_get)();
    const Assembly** (*domain_get_assemblies)(const Domain*, size_t*);
    const Image* (*assembly_get_image)(const Assembly*);
    Class* (*class_from_name)(const Image*, const char*, const char*);
    const char* (*class_get_name)(Class*);
    const char* (*class_get_namespace)(Class*);
    Class* (*class_get_element_class)(Class*);
    const Method* (*class_get_method_from_name)(Class*, const char*, int);
    const Method* (*class_get_methods)(Class*, void**);
    const char* (*method_get_name)(const Method*);
    bool (*method_is_generic)(const Method*);
    uint32_t (*method_get_flags)(const Method*, uint32_t*);
    uint32_t (*method_get_param_count)(const Method*);
    const Type* (*method_get_param)(const Method*, uint32_t);
    const Type* (*method_get_return_type)(const Method*);
    Class* (*type_get_class_or_element_class)(const Type*);
    Class* (*class_from_type)(const Type*);
    int (*class_get_rank)(const Class*);
    const Type* (*class_get_type)(Class*);
    Object* (*type_get_object)(const Type*);
    Field* (*class_get_field_from_name)(Class*, const char*);
    void (*field_get_value)(Object*, Field*, void*);
    Object* (*runtime_invoke)(const Method*, void*, void**, Object**);
    Object* (*object_new)(const Class*);
    Class* (*object_get_class)(Object*);
    void* (*object_unbox)(Object*);
    Object* (*array_new)(Class*, uintptr_t);
    uintptr_t (*array_length)(Object*);
    uint32_t (*array_object_header_size)();
    int32_t (*array_element_size)(const Class*);
    Object* (*string_new)(const char*);
    int32_t (*string_length)(Object*);
    const uint16_t* (*string_chars)(Object*);
    void (*format_exception)(const Object*, char*, int);
    Thread* (*thread_attach)(Domain*);
    void (*thread_detach)(Thread*);
    uint32_t (*gchandle_new)(Object*, bool);
    Object* (*gchandle_get_target)(uint32_t);
    void (*gchandle_free)(uint32_t);
} api{};

struct Bindings {
    Class *game_object, *mesh, *material, *texture, *mesh_filter, *mesh_renderer;
    Class *vec3, *vec2, *int32, *byte, *renderer;
    Field *hand, *focus, *prefab[2], *connected[2], *loaded;
    const Method *update, *game_ctor, *mesh_ctor, *material_ctor, *texture_ctor,
        *alive, *destroy, *name, *application_focus, *transform, *game, *go_transform, *parent, *set_parent,
        *child_count, *child, *active, *layer, *set_layer, *add_component, *components_internal,
        *local_pos, *local_rot, *local_scale, *set_pos, *set_rot, *set_scale,
        *enabled, *set_enabled, *stock_material, *set_material, *set_main_texture,
        *set_mesh, *vertices, *normals, *uv, *triangles, *bounds, *load_image,
        *set_active, *shader, *has_property, *set_color, *color_space, *graphics_format, *frame_count;
} u{};

struct Vec2 { float x, y; };
struct Vec3 { float x, y, z; };
struct Quat { float x, y, z, w; };
enum PartId { Body, Trigger, Stick, ButtonA, ButtonB, System, Battery, Led, PartCount };
constexpr const char* kPartNames[]{"body", "trigger", "thumbstick", "btn_a", "btn_b", "btn_system", "battery", "led"};
constexpr size_t kLevels = 6;
struct PartAsset {
    size_t offset = 0;
    uint32_t count = 0;
    Vec3 pivot{}, axis_x{}, axis_y{}, press{};
    float travel[4]{};
    std::vector<int32_t> indices;
};
struct MeshData {
    std::vector<uint8_t> bytes;
    PartAsset parts[PartCount];
    float level_u[kLevels]{};
    uint32_t count = 0;
};
static_assert(sizeof(Vec2) == 8 && sizeof(Vec3) == 12 && sizeof(Quat) == 16);

using UpdateFn = void (*)(Object*, const Method*);
UpdateFn original_update = nullptr;
struct {
    int32_t (*frame_count)(const Method*);
    bool (*alive)(Object*, const Method*);
    bool (*active)(Object*, const Method*);
    bool (*enabled)(Object*, const Method*);
    bool (*application_focus)(const Method*);
    int32_t (*child_count)(Object*, const Method*);
} fast{};
std::atomic<bool> ready{false};
std::atomic<bool> started{false};
pib::LiveStateReader live;
std::string asset_dir;
MeshData models[2];
std::vector<uint8_t> png;

// Unity wrappers may be collected independently of their native objects.
struct Ref {
    uint32_t handle = 0;
    Ref() = default;
    explicit Ref(Object* object) { reset(object); }
    Ref(const Ref&) = delete;
    Ref& operator=(const Ref&) = delete;
    Ref(Ref&& other) noexcept : handle(std::exchange(other.handle, 0)) {}
    Ref& operator=(Ref&& other) noexcept {
        reset();
        handle = std::exchange(other.handle, 0);
        return *this;
    }
    ~Ref() { reset(); }
    Object* get() const { return handle ? api.gchandle_get_target(handle) : nullptr; }
    void reset(Object* object = nullptr) {
        if (handle) api.gchandle_free(handle);
        handle = object ? api.gchandle_new(object, false) : 0;
    }
};

bool invoke(const Method* method, Object* self, void** args = nullptr, Object** out = nullptr) {
    Object* exception = nullptr;
    Object* result = api.runtime_invoke(method, self, args, &exception);
    if (out) *out = exception ? nullptr : result;
    if (!exception) return true;
    static std::vector<std::pair<const Method*, Class*>> logged;
    auto* klass = api.object_get_class(exception);
    for (const auto& e : logged) {
        if (e.first == method && e.second == klass) return false;
    }
    logged.emplace_back(method, klass);
    if (klass) {
        char text[384]{};
        api.format_exception(exception, text, sizeof(text));
        LOGW("%s threw %s.%s: %s", api.method_get_name(method),
             api.class_get_namespace(klass), api.class_get_name(klass), text);
    } else {
        LOGW("%s threw an IL2CPP exception with no class", api.method_get_name(method));
    }
    return false;
}

Object* get(const Method* method, Object* self, void** args = nullptr) {
    Object* object = nullptr;
    invoke(method, self, args, &object);
    return object;
}

std::string object_name(Object* object) {
    auto* str = object ? get(u.name, object) : nullptr;
    if (!str) return "<null>";
    std::string name;
    const auto* chars = api.string_chars(str);
    const int32_t n = api.string_length(str);
    for (int32_t i = 0; i < n; ++i) {
        unsigned c = chars[i];
        if (c >= 0xd800 && c <= 0xdbff && i + 1 < n &&
            chars[i + 1] >= 0xdc00 && chars[i + 1] <= 0xdfff) {
            c = 0x10000 + ((c - 0xd800) << 10) + (chars[++i] - 0xdc00);
        }
        if (c < 0x80) name += static_cast<char>(c);
        else {
            const int lead = c < 0x800 ? 1 : c < 0x10000 ? 2 : 3;
            name += static_cast<char>((0xffu << (7 - lead)) | (c >> (6 * lead)));
            for (int j = lead - 1; j >= 0; --j) name += static_cast<char>(0x80 | ((c >> (6 * j)) & 0x3f));
        }
    }
    return name;
}

template <class T>
bool value(const Method* method, Object* self, T& val, void** args = nullptr) {
    Object* boxed = get(method, self, args);
    if (!boxed) return false;
    const void* raw = api.object_unbox(boxed);
    if (!raw) return false;
    memcpy(&val, raw, sizeof(T));
    return true;
}

bool exists(Object* object) {
    return object && fast.alive(object, u.alive);
}

void destroy(Object* object) {
    if (exists(object)) {
        void* args[]{object};
        invoke(u.destroy, nullptr, args);
    }
}

bool render(Object* renderer, uint8_t enabled) {
    void* args[]{&enabled};
    return invoke(u.set_enabled, renderer, args);
}

bool is_active(Object* component) {
    auto* go = get(u.game, component);
    return exists(go) && fast.active(go, u.active);
}

uint8_t* elements(Object* array) {
    return reinterpret_cast<uint8_t*>(array) + api.array_object_header_size();
}

Ref array_of(Class* type, const void* data, size_t count, size_t stride) {
    Ref array(api.array_new(type, count));
    Object* object = array.get();
    if (!object || api.array_length(object) != count ||
        api.array_element_size(api.object_get_class(object)) != static_cast<int32_t>(stride)) return {};
    memcpy(elements(object), data, count * stride);
    return array;
}

bool set_array(Object* self, const Method* method, Class* type, const void* data,
               size_t count, size_t stride) {
    Ref array = array_of(type, data, count, stride);
    void* args[]{array.get()};
    return args[0] && invoke(method, self, args);
}

struct Stock {
    Ref renderer;
    bool hidden = false;
};

struct Part {
    Ref transform, mesh, renderer, mutable_uv;
};

struct Hand {
    Ref owner, parent, stock_child, go, texture, material;
    Part parts[PartCount];
    std::vector<Stock> stock;
    PibLiveHandInput input{0, 0, 0, 128, 128};
    int battery = 0;
    int children = -1;
    uint64_t next_scan_ms = 0;
    bool reported_scan = false;
    bool reported_stock = false;
    bool reported_focus = false;
    bool reported_template = false;
    bool attempted = false;
    bool showing = false;
    bool input_valid = false;
};

bool activate(Object* go, uint8_t on) {
    void* args[]{&on};
    return invoke(u.set_active, go, args);
}

void restore(Hand& h) {
    if (h.showing && exists(h.go.get())) activate(h.go.get(), 0);
    for (auto& stock : h.stock) {
        if (!stock.hidden) continue;
        Object* renderer = stock.renderer.get();
        if (!exists(renderer) || render(renderer, 1)) stock.hidden = false;
    }
    h.showing = false;
}

void clear_model(Hand& h) {
    restore(h);
    destroy(h.go.get());
    for (auto& part : h.parts) destroy(part.mesh.get());
    destroy(h.texture.get());
    destroy(h.material.get());
    h = {};
}

int collect_renderers(Object* go, std::vector<Stock>& renderers) {
    if (!exists(go)) return -1;
    Ref renderer_type(api.type_get_object(api.class_get_type(u.renderer)));
    // Reference arguments are managed object pointers, value arguments are
    // addresses of their ABI-sized values; the final object argument is null.
    uint8_t typed_array = 1, recursive = 1, include_inactive = 1, reverse = 0;
    void* args[]{renderer_type.get(), &typed_array, &recursive, &include_inactive, &reverse, nullptr};
    if (!args[0]) return -1;
    Object* result = nullptr;
    if (!invoke(u.components_internal, go, args, &result)) return -1;
    Ref found(result);
    auto* array = found.get();
    auto* array_class = array ? api.object_get_class(array) : nullptr;
    if (!array_class || api.class_get_element_class(array_class) != u.renderer ||
        api.array_element_size(array_class) != sizeof(Object*)) return -1;
    const uintptr_t count = api.array_length(array);
    for (uintptr_t i = 0; i < count; ++i) {
        Object* renderer = nullptr;
        memcpy(&renderer, elements(array) + i * sizeof(renderer), sizeof(renderer));
        if (exists(renderer)) renderers.push_back({Ref(renderer), false});
    }
    return static_cast<int>(count);
}

Object* add_component(Object* go, Class* klass) {
    Ref type(api.type_get_object(api.class_get_type(klass)));
    void* args[]{type.get()};
    return args[0] ? get(u.add_component, go, args) : nullptr;
}

void report_stock_pose(int side, const char* node, Object* transform);

bool set_pos(Object* transform, Vec3 p) {
    void* args[]{&p};
    return invoke(u.set_pos, transform, args);
}

bool set_rotation(Object* transform, Quat q) {
    void* args[]{&q};
    return invoke(u.set_rot, transform, args);
}

bool make_part(Part& part, const MeshData& model, unsigned id, Object* root, Object* material, int32_t layer) {
    const auto& asset = model.parts[id];
    Ref go(api.object_new(u.game_object));
    part.mesh.reset(api.object_new(u.mesh));
    Object* label = api.string_new(kPartNames[id]);
    void* name_args[]{label};
    void* layer_args[]{&layer};
    if (!go.get() || !part.mesh.get() || !label ||
        !invoke(u.game_ctor, go.get(), name_args)) return false;
    uint8_t world = 0;
    void* parent_args[]{root, &world};
    part.transform.reset(get(u.go_transform, go.get()));
    if (!part.transform.get() || !invoke(u.set_parent, part.transform.get(), parent_args)) {
        destroy(go.get());
        return false;
    }
    if (!invoke(u.mesh_ctor, part.mesh.get()) || !invoke(u.set_layer, go.get(), layer_args) ||
        !set_pos(part.transform.get(), asset.pivot)) return false;
    Ref filter(add_component(go.get(), u.mesh_filter));
    part.renderer.reset(add_component(go.get(), u.mesh_renderer));
    if (!filter.get() || !part.renderer.get() || (id >= Battery && !render(part.renderer.get(), 0))) return false;
    const auto* pos = model.bytes.data() + asset.offset;
    const auto* uv = pos + asset.count * 24;
    void* mesh_args[]{part.mesh.get()};
    void* mat_args[]{material};
    if (!set_array(part.mesh.get(), u.vertices, u.vec3, pos, asset.count, 12) ||
        !set_array(part.mesh.get(), u.normals, u.vec3, pos + asset.count * 12, asset.count, 12) ||
        !set_array(part.mesh.get(), u.uv, u.vec2, uv, asset.count, 8) ||
        !set_array(part.mesh.get(), u.triangles, u.int32, asset.indices.data(), asset.indices.size(), 4) ||
        !invoke(u.bounds, part.mesh.get()) || !invoke(u.set_mesh, filter.get(), mesh_args) ||
        !invoke(u.set_material, part.renderer.get(), mat_args)) return false;
    if (id >= Battery) {
        part.mutable_uv = array_of(u.vec2, uv, asset.count, 8);
        return part.mutable_uv.handle != 0;
    }
    return true;
}

bool create_model(Hand& h, unsigned hand, Object* source, Object* loader_transform) {
    const auto& m = models[hand];
    if (!m.count || png.empty()) return false;
    auto* original_material = get(u.stock_material, source);
    if (!exists(original_material)) return false;
    auto* stock_go = get(u.game, source);
    int32_t layer = 0;
    if (!stock_go || !value(u.layer, stock_go, layer)) return false;

    Ref go(api.object_new(u.game_object)),
        texture(api.object_new(u.texture)), material(api.object_new(u.material));
    if (!go.get() || !texture.get() || !material.get()) return false;
    Object* name = api.string_new(hand == 0 ? "PIB_Knuckles_Left" : "PIB_Knuckles_Right");
    if (!name) return false;
    void* name_arg[]{name};
    void* material_arg[]{original_material};
    int32_t size = 2;
    int32_t rgba32 = 4; // UnityEngine.TextureFormat.RGBA32
    uint8_t mip_chain = 0, linear = 0; // The atlas is sRGB even in Linear projects.
    void* texture_args[]{&size, &size, &rgba32, &mip_chain, &linear};
    std::array<Part, PartCount> parts;
    uint8_t fresnel = 0;
    auto build = [&] {
        if (!invoke(u.game_ctor, go.get(), name_arg) || !activate(go.get(), 0) ||
            !invoke(u.texture_ctor, texture.get(), texture_args) ||
            !invoke(u.material_ctor, material.get(), material_arg)) return false;
        void* layer_arg[]{&layer};
        if (!invoke(u.set_layer, go.get(), layer_arg)) return false;
        Ref transform(get(u.go_transform, go.get()));
        if (!transform.get()) return false;
        uint8_t world_position_stays = 0;
        void* parent_args[]{h.parent.get(), &world_position_stays};
        if (!invoke(u.set_parent, transform.get(), parent_args)) return false;
        Vec3 p{}, s{};
        Quat q{};
        if (!value(u.local_pos, loader_transform, p) || !value(u.local_rot, loader_transform, q) ||
            !value(u.local_scale, loader_transform, s)) return false;
        void* s_arg[]{&s};
        if (!set_pos(transform.get(), p) || !set_rotation(transform.get(), q) ||
            !invoke(u.set_scale, transform.get(), s_arg)) return false;

        Ref encoded = array_of(u.byte, png.data(), png.size(), 1);
        uint8_t loaded = 0, no_cpu_copy = 1;
        void* image_args[]{texture.get(), encoded.get(), &no_cpu_copy};
        if (!encoded.get() || !value(u.load_image, nullptr, loaded, image_args) || !loaded) return false;
        Ref property(api.string_new("_FresnelCol"));
        void* prop_args[]{property.get()};
        if (!prop_args[0] || !value(u.has_property, material.get(), fresnel, prop_args)) return false;
        if (fresnel) {
            float color[]{0, 0, 0, 1};
            void* args[]{property.get(), color};
            if (!invoke(u.set_color, material.get(), args)) return false;
        }
        void* tex_arg[]{texture.get()};
        if (!invoke(u.set_main_texture, material.get(), tex_arg)) return false;
        for (unsigned i = 0; i < PartCount; ++i) {
            if (!make_part(parts[i], m, i, transform.get(), material.get(), layer)) {
                LOGW("failed to build part %s", kPartNames[i]);
                return false;
            }
        }
        return true;
    };
    if (!build()) {
        destroy(go.get());
        for (auto& part : parts) destroy(part.mesh.get());
        destroy(texture.get());
        destroy(material.get());
        return false;
    }
    h.go = std::move(go);
    h.texture = std::move(texture);
    h.material = std::move(material);
    for (unsigned i = 0; i < PartCount; ++i) h.parts[i] = std::move(parts[i]);
    int32_t color_space = -1, format = -1;
    value(u.color_space, nullptr, color_space);
    value(u.graphics_format, h.texture.get(), format);
    const auto shader = object_name(get(u.shader, h.material.get()));
    LOGI("created %s: PBUM v2 parts=%u vertices=%u shader.name=%s activeColorSpace=%d graphicsFormat=%d fresnel_removed=%u",
         hand ? "right" : "left", static_cast<unsigned>(PartCount), m.count, shader.c_str(), color_space, format, fresnel);
    report_stock_pose(hand, "loader_at_create", loader_transform);
    if (auto* stock = h.stock_child.get()) report_stock_pose(hand, "model_root_at_create", stock);
    return true;
}

void report_access(const char* phase, bool fresh) {
    char context[128]{};
    int fd = open("/proc/self/attr/current", O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        const auto n = read(fd, context, sizeof(context) - 1);
        if (n > 0 && context[n - 1] == '\n') context[n - 1] = '\0';
        close(fd);
    }
    fd = open(PIB_LIVE_STATE_PATH, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    const int result = fd < 0 ? errno : 0;
    if (fd >= 0) close(fd);
    LOGI("%s uid=%u context=%s live_open_errno=%d fresh=%d assets L/R/PNG=%u/%u/%zu",
         phase, getuid(), context, result, fresh, models[0].count, models[1].count, png.size());
}

void report_stock_pose(int side, const char* node, Object* transform) {
    Vec3 pos{}, scale{};
    if (value(u.local_pos, transform, pos) && value(u.local_scale, transform, scale)) {
        LOGI("%s stock %s localPosition=(%.4f,%.4f,%.4f) localScale=(%.4f,%.4f,%.4f)",
             side ? "right" : "left", node, pos.x, pos.y, pos.z, scale.x, scale.y, scale.z);
    } else {
        LOGW("%s stock %s local transform unavailable", side ? "right" : "left", node);
    }
}

Vec3 scale_by(Vec3 a, float k) { return {a.x * k, a.y * k, a.z * k}; }
Vec3 plus(Vec3 a, Vec3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }

Quat rotation_vector(Vec3 v) {
    const float angle = std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z);
    if (angle == 0) return {0, 0, 0, 1};
    const float half = angle * (3.14159265358979323846f / 360);
    const float s = std::sin(half) / angle;
    return {v.x * s, v.y * s, v.z * s, std::cos(half)};
}

float stick_axis(uint8_t wire) {
    const int delta = int(wire) - 128;
    return delta / (delta > 0 ? 127.f : 128.f);
}

bool animate(Hand& h, unsigned hand, const PibLiveHandInput& input, bool valid, unsigned level) {
    if (!h.go.handle) return true;
    const auto& model = models[hand];
    const auto& assets = model.parts;
    const auto& old = h.input;
    const unsigned changed = input.buttons ^ old.buttons;
    if (input.trigger != old.trigger || (changed & PIB_BTN_TRIGGER)) {
        const auto& a = assets[Trigger];
        const float degrees = input.buttons & PIB_BTN_TRIGGER ? a.travel[2] :
            a.travel[0] + (a.travel[1] - a.travel[0]) * (input.trigger / 255.f);
        if (!set_rotation(h.parts[Trigger].transform.get(), rotation_vector(scale_by(a.axis_x, degrees)))) return false;
    }
    if (input.stick_x != old.stick_x || input.stick_y != old.stick_y) {
        const auto& a = assets[Stick];
        float x = stick_axis(input.stick_x), y = stick_axis(input.stick_y);
        const float norm = std::sqrt(x * x + y * y);
        if (norm > 1.f) { x /= norm; y /= norm; }
        const auto delta = plus(scale_by(a.axis_x, std::fabs(x) * a.travel[x >= 0 ? 1 : 0]),
                                scale_by(a.axis_y, std::fabs(y) * a.travel[y >= 0 ? 3 : 2]));
        if (!set_rotation(h.parts[Stick].transform.get(), rotation_vector(delta))) return false;
    }
    // The right wire request is deliberately still on the right at this point;
    // PICO's later left-menu merge never reaches the mesh animation.
    const unsigned sys = PIB_BTN_LEFT_MENU_REQUEST | (hand == 0 ? PIB_BTN_APP : 0);
    const unsigned bits[]{PIB_BTN_THUMBSTICK, PIB_BTN_AX, PIB_BTN_BY, sys};
    const PartId ids[]{Stick, ButtonA, ButtonB, System};
    for (unsigned i = 0; i < 4; ++i) {
        if (!(changed & bits[i])) continue;
        const auto id = ids[i];
        const auto& a = assets[id];
        if (!set_pos(h.parts[id].transform.get(),
                     (input.buttons & bits[i]) ? plus(a.pivot, a.press) : a.pivot)) return false;
    }
    if (level != static_cast<unsigned>(h.battery)) {
        for (unsigned id : {Battery, Led}) {
            auto& part = h.parts[id];
            const auto& a = assets[id];
            if (level != 0) {
                auto* arr = part.mutable_uv.get();
                uint8_t* dst = elements(arr);
                const auto* base = model.bytes.data() + a.offset + a.count * 24;
                for (unsigned i = 0; i < a.count; ++i) {
                    Vec2 uv;
                    memcpy(&uv, base + i * sizeof(Vec2), sizeof(Vec2));
                    uv.x += model.level_u[level];
                    memcpy(dst + i * sizeof(Vec2), &uv, sizeof(Vec2));
                }
                void* args[]{arr};
                if (!invoke(u.uv, part.mesh.get(), args)) return false;
            }
            if (!render(part.renderer.get(), level != 0)) return false;
        }
    }
    if (valid != h.input_valid || (changed & (PIB_BTN_AX | PIB_BTN_BY | sys | PIB_BTN_TRIGGER)) ||
        level != static_cast<unsigned>(h.battery)) {
        LOGI("anim %s valid=%d buttons=0x%04x system=%d trigger=%u stick=%u,%u bat_lvl=%u",
             hand ? "right" : "left", valid, input.buttons, !!(input.buttons & sys),
             input.trigger, input.stick_x, input.stick_y, level);
    }
    h.input = input;
    h.input_valid = valid;
    h.battery = static_cast<int>(level);
    return true;
}

void report_switch(int side, bool want, const Hand& h, int stock_visible) {
    struct Status {
        int want = -1;
        size_t stock_count = 0;
        int stock_visible = -1; // not checked this frame
        bool created = false;
        bool showing = false;
    };
    static Status previous[2];
    const Status current{want, h.stock.size(), stock_visible, h.go.handle != 0, h.showing};
    auto& last = previous[side];
    if (last.want == current.want && last.stock_count == current.stock_count &&
        last.stock_visible == current.stock_visible && last.created == current.created &&
        last.showing == current.showing) return;
    last = current;
    LOGI("%s want_knuckles=%d stock_count=%zu stock_visible=%d created=%d showing=%d",
         side ? "right" : "left", want, current.stock_count, stock_visible, current.created, current.showing);
}

void update_hand(Hand& h, Object* self, int side, bool want, uint64_t now, int& stock_visible) {
    if (!want) {
        restore(h);
        if (!h.go.handle) h.attempted = false;
        return;
    }
    const char* side_name = side ? "right" : "left";
    uint8_t focused = 0;
    api.field_get_value(self, u.focus, &focused);
    auto* loader_go = get(u.game, self);
    if (!exists(loader_go) || !fast.active(loader_go, u.active)) {
        restore(h);
        return;
    }

    auto* loader_transform = get(u.transform, self);
    auto* parent = loader_transform ? get(u.parent, loader_transform) : nullptr;
    if (!exists(parent)) {
        clear_model(h);
        return;
    }
    if (h.parent.get() != parent || (h.go.handle && !exists(h.go.get()))) {
        clear_model(h);
        h.owner.reset(self);
        h.parent.reset(parent);
    }
    const int32_t count = fast.child_count(loader_transform, u.child_count);
    if (count != h.children || (h.stock_child.handle && !exists(h.stock_child.get()))) {
        restore(h);
        h.stock.clear();
        h.stock_child.reset();
        h.children = count;
        h.attempted = false;
        h.next_scan_ms = 0;
    }
    if (h.stock.empty() && now >= h.next_scan_ms) {
        h.next_scan_ms = now + 250;
        const bool trace = !h.reported_scan || (count > 0 && !h.reported_stock);
        for (int32_t i = 0; i < count; ++i) {
            void* args[]{&i};
            auto* child = get(u.child, loader_transform, args);
            auto* child_go = child ? get(u.game, child) : nullptr;
            const auto before = h.stock.size();
            const int returned = collect_renderers(child_go, h.stock);
            if (!h.stock_child.handle && h.stock.size() > before) h.stock_child.reset(child);
            if (trace) {
                LOGI("%s stock child[%d]=%s GetComponentsInternal=%d",
                     side_name, i, object_name(child_go).c_str(), returned);
            }
        }
        if (trace) {
            uint8_t connected = 0, loaded = 0;
            api.field_get_value(self, u.connected[side], &connected);
            api.field_get_value(self, u.loaded, &loaded);
            LOGI("%s stock loader=%s childCount=%d stock_count=%zu connected=%u loadModelSuccess=%u isAppFocus=%u",
                 side_name, object_name(loader_go).c_str(), count, h.stock.size(), connected, loaded, focused);
            report_stock_pose(side, "loader", loader_transform);
            if (auto* child = h.stock_child.get()) report_stock_pose(side, "model_root", child);
        }
        h.reported_scan = true;
        if (count > 0) h.reported_stock = true;
    }

    const bool application_focused = !focused && fast.application_focus(u.application_focus);
    if (!h.reported_focus) {
        LOGI("%s focus gate stock=%u application=%u", side_name, focused, application_focused);
        h.reported_focus = true;
    }
    if (!focused && !application_focused) {
        restore(h);
        return;
    }
    Object* visible = nullptr;
    for (auto& stock : h.stock) {
        auto* renderer = stock.renderer.get();
        if (exists(renderer) && is_active(renderer) &&
            (stock.hidden || fast.enabled(renderer, u.enabled))) {
            visible = renderer;
            break;
        }
    }
    // A renderer we hid still counts as eligible until the rig or lease changes.
    stock_visible = visible != nullptr;
    // If a real clone exists but is hidden, preserve that stock visibility.
    // An empty loader has no stock visibility to inherit. Use its serialized
    // prefab only as a material source; never instantiate or hide the prefab.
    if (!visible && count > 0) {
        restore(h);
        return;
    }
    if (h.showing) return;
    if (!h.go.handle) {
        if (h.attempted) return;
        h.attempted = true;
        std::vector<Stock> template_renderers;
        if (!visible) {
            Object* prefab = nullptr;
            api.field_get_value(self, u.prefab[side], &prefab);
            const int returned = collect_renderers(prefab, template_renderers);
            if (!h.reported_template) {
                LOGI("%s stock template=%s GetComponentsInternal=%d chosen=%zu",
                     side_name, exists(prefab) ? object_name(prefab).c_str() : "<missing>",
                     returned, template_renderers.size());
                if (exists(prefab)) {
                    if (auto* transform = get(u.go_transform, prefab))
                        report_stock_pose(side, "prefab_root", transform);
                }
                h.reported_template = true;
            }
            if (template_renderers.empty()) return;
            visible = template_renderers.front().renderer.get();
        }
        if (!create_model(h, side, visible, loader_transform)) {
            LOGW("could not create %s model; keeping stock", side ? "right" : "left");
            return;
        }
    }
    for (auto& stock : h.stock) {
        auto* renderer = stock.renderer.get();
        if (exists(renderer) && fast.enabled(renderer, u.enabled)) {
            if (!render(renderer, 0)) {
                restore(h);
                return;
            }
            stock.hidden = true;
        }
    }
    if (!activate(h.go.get(), 1)) {
        restore(h);
        return;
    }
    h.showing = true;
    LOGI("showing %s Knuckles", side ? "right" : "left");
}

void update_model(Object* self) {
    // These handles belong to Unity and never outlive the process. They are
    // released on a rig change, not during cross-library finalization.
    static auto* hands = new Hand[2];
    static bool reported = false;
    struct Frame {
        int32_t id = -1;
        uint64_t now = 0;
        PibLiveState state{};
        PibLiveHandInput input[2]{};
        bool fresh = false;
        bool valid[2]{};
    };
    static Frame frame;
    const int32_t id = fast.frame_count(u.frame_count);
    if (frame.id != id) {
        frame.id = id;
        frame.now = pib::LiveStateNowBoottimeMs();
        frame.fresh = live.Read(frame.now, &frame.state);
        for (unsigned i = 0; i < 2; ++i)
            frame.valid[i] = pib::ReadLiveHandInput(frame.state, frame.now, i, frame.input[i]);
    }
    if (!reported) {
        report_access("first Unity frame", frame.fresh);
        reported = true;
    }
    int32_t side = -1;
    api.field_get_value(self, u.hand, &side);
    if (side != 0 && side != 1) return;
    Hand& h = hands[side];
    const auto& state = frame.state;
    const bool want = frame.fresh && (state.active_mask & (1u << side));
    if (h.owner.get() != self) {
        if (!want) {
            if (!h.owner.handle) report_switch(side, want, h, -1);
            return;
        }
        auto* previous = h.owner.get();
        if (exists(previous) && is_active(previous)) return;
        clear_model(h);
        h.owner.reset(self);
    }
    int stock_visible = -1;
    update_hand(h, self, side, want, frame.now, stock_visible);
    const unsigned level = want && state.battery_level[side] < kLevels ? state.battery_level[side] : 0;
    if (exists(h.go.get()) && !animate(h, side, frame.input[side], frame.valid[side], level))
        restore(h);
    report_switch(side, want, h, stock_visible);
}

void proxy_update(Object* self, const Method* method) {
    if (original_update) original_update(self, method);
    if (self && ready.load(std::memory_order_acquire)) update_model(self);
}

std::vector<uint8_t> read_asset(const char* name, size_t limit) {
    const std::string path = asset_dir + "/" + name;
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) {
        LOGW("open %s: %s", name, strerror(errno));
        return {};
    }
    std::vector<uint8_t> data;
    if (fseek(f, 0, SEEK_END) == 0) {
        const long size = ftell(f);
        if (size > 0 && static_cast<size_t>(size) <= limit && fseek(f, 0, SEEK_SET) == 0) {
            data.resize(size);
            if (fread(data.data(), 1, data.size(), f) != data.size()) data.clear();
        }
    }
    fclose(f);
    return data;
}

MeshData read_mesh(const char* name) {
    MeshData m;
    m.bytes = read_asset(name, 4 * 1024 * 1024);
    uint32_t hdr[4]{};
    if (m.bytes.size() < sizeof(hdr) || memcmp(m.bytes.data(), "PBUM", 4) != 0) return {};
    memcpy(hdr, m.bytes.data(), sizeof(hdr));
    if (hdr[1] != 2 || hdr[2] != PartCount || hdr[3] != kLevels ||
        m.bytes.size() < sizeof(hdr) + sizeof(m.level_u)) return {};
    const uint8_t* const bytes = m.bytes.data();
    memcpy(m.level_u, bytes + sizeof(hdr), sizeof(m.level_u));
    for (float offset : m.level_u)
        if (!std::isfinite(offset) || offset < 0 || offset >= 1) return {};
    size_t cursor = sizeof(hdr) + sizeof(m.level_u);
    struct Record {
        char name[16];
        uint32_t nv, ni;
        Vec3 pivot, axis_x, axis_y, press;
        float travel[4];
    };
    static_assert(sizeof(Record) == 88);
    for (unsigned part = 0; part < PartCount; ++part) {
        auto& a = m.parts[part];
        Record r{};
        if (m.bytes.size() - cursor < sizeof(r)) return {};
        memcpy(&r, bytes + cursor, sizeof(r));
        cursor += sizeof(r);
        if (strncmp(r.name, kPartNames[part], sizeof(r.name)) != 0 ||
            r.nv == 0 || r.nv >= 65536 || r.ni == 0 || r.ni % 3) return {};
        const size_t vertex_bytes = size_t(r.nv) * 32;
        const size_t part_bytes = vertex_bytes + size_t(r.ni) * 2;
        if (m.bytes.size() - cursor < part_bytes) return {};
        a.offset = cursor;
        a.count = r.nv;
        a.pivot = r.pivot;
        a.axis_x = r.axis_x;
        a.axis_y = r.axis_y;
        a.press = r.press;
        memcpy(a.travel, r.travel, sizeof(a.travel));
        a.indices.resize(r.ni);
        const auto* idx = bytes + cursor + vertex_bytes;
        for (uint32_t i = 0; i < r.ni; ++i) {
            const uint16_t v = idx[2 * i] | (idx[2 * i + 1] << 8);
            if (v >= r.nv) return {};
            a.indices[i] = v;
        }
        m.count += r.nv;
        cursor += part_bytes;
    }
    if (cursor != m.bytes.size()) return {};
    return m;
}

bool bind_api(void* handle, void* xhandle) {
#define BIND(name) \
    api.name = reinterpret_cast<decltype(api.name)>(handle ? dlsym(handle, "il2cpp_" #name) : nullptr); \
    if (!api.name && xhandle) api.name = reinterpret_cast<decltype(api.name)>(xdl_sym(xhandle, "il2cpp_" #name, nullptr)); \
    if (!api.name) { LOGW("missing il2cpp_%s", #name); return false; }
    BIND(domain_get) BIND(domain_get_assemblies) BIND(assembly_get_image) BIND(class_from_name)
    BIND(class_get_name) BIND(class_get_namespace) BIND(class_get_element_class)
    BIND(class_get_method_from_name) BIND(class_get_methods) BIND(method_get_name) BIND(method_is_generic)
    BIND(method_get_flags) BIND(class_from_type) BIND(class_get_rank)
    BIND(method_get_param_count) BIND(method_get_param) BIND(method_get_return_type)
    BIND(type_get_class_or_element_class)
    BIND(class_get_type) BIND(type_get_object) BIND(class_get_field_from_name) BIND(field_get_value)
    BIND(runtime_invoke) BIND(object_new) BIND(object_get_class) BIND(object_unbox)
    BIND(array_new) BIND(array_length) BIND(array_object_header_size) BIND(array_element_size)
    BIND(string_new) BIND(string_length) BIND(string_chars)
    BIND(format_exception) BIND(thread_attach) BIND(thread_detach)
    BIND(gchandle_new) BIND(gchandle_get_target) BIND(gchandle_free)
#undef BIND
    return true;
}

bool callable(const Method* method) {
    if (!method || api.method_is_generic(method)) return false;
    // The Build ID gate below restricts us to the audited MethodInfo layout.
    void* entry = nullptr;
    memcpy(&entry, method, sizeof(entry));
    return entry != nullptr;
}

bool executable_il2cpp(void* method);

template <class Fn>
bool bind_fast(const Method* method, Fn& target) {
    void* entry = nullptr;
    memcpy(&entry, method, sizeof(entry));
    if (!executable_il2cpp(entry)) return false;
    target = reinterpret_cast<Fn>(entry);
    return true;
}

bool bind_unity(Domain* domain) {
    size_t count = 0;
    const Assembly** assemblies = api.domain_get_assemblies(domain, &count);
    auto find = [&](const char* ns, const char* name) -> Class* {
        for (size_t i = 0; assemblies && i < count; ++i) {
            const Image* image = api.assembly_get_image(assemblies[i]);
            if (image) if (auto* c = api.class_from_name(image, ns, name)) return c;
        }
        return nullptr;
    };
    Class* loader = find("Unity.XR.PXR", "PXR_ControllerLoader");
    if (!loader) return false;
#define CLASS(var, ns, name) auto* var = find(ns, name); if (!var) { LOGW("missing %s.%s", ns, name); return false; }
    CLASS(game_object, "UnityEngine", "GameObject")
    CLASS(application, "UnityEngine", "Application")
    CLASS(component, "UnityEngine", "Component")
    CLASS(transform, "UnityEngine", "Transform")
    CLASS(renderer, "UnityEngine", "Renderer")
    CLASS(mesh_filter, "UnityEngine", "MeshFilter")
    CLASS(mesh_renderer, "UnityEngine", "MeshRenderer")
    CLASS(mesh, "UnityEngine", "Mesh")
    CLASS(material, "UnityEngine", "Material")
    CLASS(texture, "UnityEngine", "Texture2D")
    CLASS(texture_base, "UnityEngine", "Texture")
    CLASS(time, "UnityEngine", "Time")
    CLASS(quality, "UnityEngine", "QualitySettings")
    CLASS(shader, "UnityEngine", "Shader")
    CLASS(color_space, "UnityEngine", "ColorSpace")
    CLASS(graphics_format, "UnityEngine.Experimental.Rendering", "GraphicsFormat")
    CLASS(color, "UnityEngine", "Color")
    CLASS(string, "System", "String")
    CLASS(void_type, "System", "Void")
    CLASS(image, "UnityEngine", "ImageConversion")
    CLASS(object, "UnityEngine", "Object")
    CLASS(vec3, "UnityEngine", "Vector3")
    CLASS(vec2, "UnityEngine", "Vector2")
    CLASS(quat, "UnityEngine", "Quaternion")
    CLASS(texture_format, "UnityEngine", "TextureFormat")
    CLASS(int32, "System", "Int32")
    CLASS(byte, "System", "Byte")
    CLASS(type, "System", "Type")
    CLASS(boolean, "System", "Boolean")
    CLASS(system_object, "System", "Object")
    CLASS(array, "System", "Array")
#undef CLASS
    u.game_object = game_object; u.mesh = mesh; u.material = material; u.texture = texture;
    u.mesh_filter = mesh_filter; u.mesh_renderer = mesh_renderer; u.renderer = renderer;
    u.vec3 = vec3; u.vec2 = vec2; u.int32 = int32; u.byte = byte;
    u.hand = api.class_get_field_from_name(loader, "hand");
    u.focus = api.class_get_field_from_name(loader, "isAppFocus");
    u.prefab[0] = api.class_get_field_from_name(loader, "PICO_4L");
    u.prefab[1] = api.class_get_field_from_name(loader, "PICO_4R");
    u.connected[0] = api.class_get_field_from_name(loader, "leftControllerState");
    u.connected[1] = api.class_get_field_from_name(loader, "rightControllerState");
    u.loaded = api.class_get_field_from_name(loader, "loadModelSuccess");
    if (!u.hand || !u.focus || !u.prefab[0] || !u.prefab[1] ||
        !u.connected[0] || !u.connected[1] || !u.loaded) {
        LOGW("PXR_ControllerLoader fields missing");
        return false;
    }
#define METHOD(member, klass, name, argc) \
    u.member = api.class_get_method_from_name(klass, name, argc); \
    if (!callable(u.member)) { LOGW("no callable %s.%s/%d", #klass, name, argc); return false; }
    METHOD(update, loader, "Update", 0)
    METHOD(game_ctor, game_object, ".ctor", 1)
    METHOD(mesh_ctor, mesh, ".ctor", 0)
    METHOD(alive, object, "op_Implicit", 1)
    METHOD(destroy, object, "Destroy", 1)
    METHOD(name, object, "get_name", 0)
    METHOD(application_focus, application, "get_isFocused", 0)
    METHOD(transform, component, "get_transform", 0)
    METHOD(game, component, "get_gameObject", 0)
    METHOD(go_transform, game_object, "get_transform", 0)
    METHOD(parent, transform, "get_parent", 0)
    METHOD(set_parent, transform, "SetParent", 2)
    METHOD(child_count, transform, "get_childCount", 0)
    METHOD(child, transform, "GetChild", 1)
    METHOD(active, game_object, "get_activeInHierarchy", 0)
    METHOD(layer, game_object, "get_layer", 0)
    METHOD(set_layer, game_object, "set_layer", 1)
    METHOD(add_component, game_object, "AddComponent", 1)
    METHOD(components_internal, game_object, "GetComponentsInternal", 6)
    METHOD(local_pos, transform, "get_localPosition", 0)
    METHOD(local_rot, transform, "get_localRotation", 0)
    METHOD(local_scale, transform, "get_localScale", 0)
    METHOD(set_pos, transform, "set_localPosition", 1)
    METHOD(set_rot, transform, "set_localRotation", 1)
    METHOD(set_scale, transform, "set_localScale", 1)
    METHOD(enabled, renderer, "get_enabled", 0)
    METHOD(set_enabled, renderer, "set_enabled", 1)
    METHOD(stock_material, renderer, "get_sharedMaterial", 0)
    METHOD(set_material, renderer, "set_sharedMaterial", 1)
    METHOD(set_main_texture, material, "set_mainTexture", 1)
    METHOD(set_mesh, mesh_filter, "set_mesh", 1)
    METHOD(vertices, mesh, "set_vertices", 1)
    METHOD(normals, mesh, "set_normals", 1)
    METHOD(uv, mesh, "set_uv", 1)
    METHOD(triangles, mesh, "set_triangles", 1)
    METHOD(bounds, mesh, "RecalculateBounds", 0)
    METHOD(load_image, image, "LoadImage", 3)
    METHOD(set_active, game_object, "SetActive", 1)
    METHOD(shader, material, "get_shader", 0)
    METHOD(color_space, quality, "get_activeColorSpace", 0)
    METHOD(graphics_format, texture_base, "get_graphicsFormat", 0)
    METHOD(frame_count, time, "get_frameCount", 0)
#undef METHOD
    const auto signature = [&](const Method* m, bool is_static, Class* result,
                               std::initializer_list<Class*> params) {
        uint32_t iflags = 0;
        if (!callable(m) || !!(api.method_get_flags(m, &iflags) & 0x10u) != is_static ||
            api.class_from_type(api.method_get_return_type(m)) != result ||
            api.method_get_param_count(m) != params.size()) return false;
        uint32_t i = 0;
        for (auto* param : params)
            if (api.class_from_type(api.method_get_param(m, i++)) != param) return false;
        return true;
    };
    auto* uv_array = api.class_from_type(api.method_get_param(u.uv, 0));
    if (!uv_array || api.class_get_rank(uv_array) != 1 || api.class_get_element_class(uv_array) != vec2 ||
        !signature(u.uv, false, void_type, {uv_array}) ||
        !signature(u.set_pos, false, void_type, {vec3}) ||
        !signature(u.set_rot, false, void_type, {quat}) ||
        !signature(u.shader, false, shader, {}) ||
        !signature(u.color_space, true, color_space, {}) ||
        !signature(u.graphics_format, false, graphics_format, {}) ||
        !signature(u.set_active, false, void_type, {boolean}) ||
        !signature(u.frame_count, true, int32, {}) || !bind_fast(u.frame_count, fast.frame_count) ||
        !signature(u.alive, true, boolean, {object}) || !bind_fast(u.alive, fast.alive) ||
        !signature(u.active, false, boolean, {}) || !bind_fast(u.active, fast.active) ||
        !signature(u.enabled, false, boolean, {}) || !bind_fast(u.enabled, fast.enabled) ||
        !signature(u.application_focus, true, boolean, {}) || !bind_fast(u.application_focus, fast.application_focus) ||
        !signature(u.child_count, false, int32, {}) || !bind_fast(u.child_count, fast.child_count)) {
        LOGW("Unity frame/render ABI mismatch");
        return false;
    }
    void* tex_iter = nullptr;
    while (auto* m = api.class_get_methods(texture, &tex_iter)) {
        if (strcmp(api.method_get_name(m), ".ctor") == 0 &&
            signature(m, false, void_type, {int32, int32, texture_format, boolean, boolean})) {
            u.texture_ctor = m;
            break;
        }
    }
    if (!u.texture_ctor) {
        LOGW("missing Texture2D(int,int,TextureFormat,bool,bool)");
        return false;
    }
    const Class* params[]{type, boolean, boolean, boolean, boolean, system_object};
    if (api.type_get_class_or_element_class(api.method_get_return_type(u.components_internal)) != array) {
        LOGW("GetComponentsInternal does not return System.Array");
        return false;
    }
    for (uint32_t i = 0; i < sizeof(params) / sizeof(params[0]); ++i) {
        if (api.type_get_class_or_element_class(api.method_get_param(u.components_internal, i)) != params[i]) {
            LOGW("GetComponentsInternal parameter %u type mismatch", i);
            return false;
        }
    }
    void* iter = nullptr;
    while (auto* m = api.class_get_methods(material, &iter)) {
        const auto* name = api.method_get_name(m);
        if (strcmp(name, ".ctor") == 0 && signature(m, false, void_type, {material}))
            u.material_ctor = m;
        if (strcmp(name, "HasProperty") == 0 && signature(m, false, boolean, {string}))
            u.has_property = m;
        if (strcmp(name, "SetColor") == 0 && signature(m, false, void_type, {string, color}))
            u.set_color = m;
    }
    if (u.material_ctor && u.has_property && u.set_color) return true;
    LOGW("missing Material(Material), HasProperty(string), or SetColor(string, Color)");
    return false;
}

bool executable_il2cpp(void* method) {
    Dl_info a{}, b{};
    if (!method || !dladdr(method, &a) || !dladdr(reinterpret_cast<void*>(api.domain_get), &b) ||
        a.dli_fbase != b.dli_fbase) return false;
    auto addr = reinterpret_cast<uintptr_t>(method);
    return dl_iterate_phdr([](dl_phdr_info* i, size_t, void* p) {
        const auto address = *static_cast<uintptr_t*>(p);
        for (size_t j = 0; j < i->dlpi_phnum; ++j) {
            const auto& ph = i->dlpi_phdr[j];
            const auto start = i->dlpi_addr + ph.p_vaddr;
            if (ph.p_type == PT_LOAD && (ph.p_flags & PF_X) &&
                address >= start && address - start < ph.p_memsz) return 1;
        }
        return 0;
    }, &addr) == 1;
}

const uint8_t* il2cpp_ready_flag() {
    // The domain getter can allocate before Unity's runtime is initialized.
    // In this shipped build Runtime::Init sets this flag after creating the
    // managed AppDomain and initializing thread/GC support. Never assume the
    // same offset for a different ELF build.
    Dl_info info{};
    if (!dladdr(reinterpret_cast<void*>(api.domain_get), &info)) return nullptr;
    struct Search { uintptr_t base; const uint8_t* flag; };
    Search search{reinterpret_cast<uintptr_t>(info.dli_fbase), nullptr};
    dl_iterate_phdr([](dl_phdr_info* image, size_t, void* data) {
        auto& found = *static_cast<Search*>(data);
        if (image->dlpi_addr != found.base) return 0;
        constexpr uint8_t build_id[]{
            0x12,0x03,0x61,0xa8,0x66,0x8c,0xc7,0xac,0x8f,0x41,
            0x66,0x48,0xdb,0x18,0x0e,0xcc,0xdc,0x9b,0xa2,0xf8};
        constexpr uintptr_t flag_rva = 0x2b01a20;
        const uint8_t* flag = nullptr;
        bool matched = false;
        for (size_t i = 0; i < image->dlpi_phnum; ++i) {
            const auto& ph = image->dlpi_phdr[i];
            if (ph.p_type == PT_LOAD && (ph.p_flags & PF_W) &&
                flag_rva >= ph.p_vaddr && flag_rva - ph.p_vaddr < ph.p_memsz) {
                flag = reinterpret_cast<const uint8_t*>(found.base + flag_rva);
            }
            if (ph.p_type != PT_NOTE) continue;
            auto* p = reinterpret_cast<const uint8_t*>(found.base + ph.p_vaddr);
            size_t left = ph.p_filesz;
            while (left >= sizeof(ElfW(Nhdr))) {
                ElfW(Nhdr) n{};
                memcpy(&n, p, sizeof(n));
                p += sizeof(n);
                left -= sizeof(n);
                const size_t name_size = (size_t(n.n_namesz) + 3) & ~size_t(3);
                const size_t desc_size = (size_t(n.n_descsz) + 3) & ~size_t(3);
                if (name_size > left || desc_size > left - name_size) break;
                if (n.n_type == NT_GNU_BUILD_ID && n.n_namesz == 4 &&
                    n.n_descsz == sizeof(build_id) && memcmp(p, "GNU", 4) == 0 &&
                    memcmp(p + name_size, build_id, sizeof(build_id)) == 0) matched = true;
                p += name_size + desc_size;
                left -= name_size + desc_size;
            }
        }
        if (matched) found.flag = flag;
        return 1;
    }, &search);
    return search.flag;
}

void* install(void*) {
    pthread_setname_np(pthread_self(), "pib-unity-load");
    models[0] = read_mesh("knuckles_unity_l.pibmesh");
    models[1] = read_mesh("knuckles_unity_r.pibmesh");
    png = read_asset("knuckles_unity_albedo.png", 8 * 1024 * 1024);
    if (!models[0].count || !models[1].count || png.empty()) {
        LOGW("Unity assets missing or invalid; keeping stock");
        return nullptr;
    }
    void* handle = nullptr;
    void* xhandle = nullptr;
    for (int tries = 0; tries < 240 && !handle && !xhandle; ++tries) {
        handle = dlopen("libil2cpp.so", RTLD_NOLOAD | RTLD_NOW);
        if (!handle) xhandle = xdl_open("libil2cpp.so", XDL_DEFAULT);
        if (!handle && !xhandle) usleep(250000);
    }
    const bool bound = (handle || xhandle) && bind_api(handle, xhandle);
    if (xhandle) xdl_close(xhandle);
    if (!bound) {
        LOGW("libil2cpp not available; keeping stock");
        return nullptr;
    }
    const uint8_t* ready_flag = il2cpp_ready_flag();
    if (!ready_flag) {
        LOGW("unrecognized IL2CPP startup state; keeping stock");
        return nullptr;
    }
    LOGI("waiting for IL2CPP runtime initialization");
    bool resolved = false;
    for (int tries = 0; tries < 240; ++tries) {
        if (__atomic_load_n(ready_flag, __ATOMIC_ACQUIRE) == 1) {
            if (auto* domain = api.domain_get()) {
                if (auto* thread = api.thread_attach(domain)) {
                    resolved = bind_unity(domain);
                    api.thread_detach(thread);
                    if (resolved) break;
                }
            }
        }
        usleep(250000);
    }
    if (!resolved) {
        LOGW("IL2CPP startup or method resolution incomplete; keeping stock");
        return nullptr;
    }
    void* entry = nullptr;
    // Unity 2021 IL2CPP MethodInfo starts with its generated method pointer;
    // resolve the MethodInfo by name and require an executable IL2CPP address.
    if (u.material_ctor && u.update) memcpy(&entry, u.update, sizeof(entry));
    if (!executable_il2cpp(entry) || shadowhook_init(SHADOWHOOK_MODE_UNIQUE, false) != 0 ||
        !shadowhook_hook_func_addr(entry, reinterpret_cast<void*>(proxy_update),
                                   reinterpret_cast<void**>(&original_update))) {
        LOGW("Unity Update unavailable (shadowhook=%d); keeping stock", shadowhook_get_errno());
        return nullptr;
    }
    ready.store(true, std::memory_order_release);
    LOGI("PXR_ControllerLoader.Update ready");
    pib::LiveStateReader boot_probe;
    PibLiveState state{};
    report_access("Unity startup probe", boot_probe.Read(pib::LiveStateNowBoottimeMs(), &state));
    return nullptr;
}

} // namespace

extern "C" __attribute__((visibility("default"))) int pib_vrshell_init(const char* assets) {
    if (!assets || !*assets) return EINVAL;
    if (started.exchange(true)) return 0;
    pib::tracking_client_hook::Start("pib-vrshell");
    asset_dir = assets;
    pthread_t worker;
    const int rc = pthread_create(&worker, nullptr, install, nullptr);
    if (rc == 0) pthread_detach(worker);
    return rc;
}
