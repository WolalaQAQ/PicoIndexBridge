#include "input_capture.hpp"
#include <openvr_driver.h>
#include <windows.h>
#include <atomic>
#include <array>
#include <cstring>
#include <mutex>

namespace pib {
namespace {
constexpr const char* boolean_paths[] = {
    "/input/a/click", "/input/a/touch", "/input/b/click", "/input/b/touch",
    "/input/system/click", "/input/system/touch", "/input/trigger/click", "/input/trigger/touch",
    "/input/thumbstick/click", "/input/thumbstick/touch", "/input/trackpad/touch",
    "/input/trackpad/click", "/input/grip/touch"
};
constexpr const char* scalar_paths[] = {
    "/input/trigger/value", "/input/trackpad/force", "/input/trackpad/x", "/input/trackpad/y",
    "/input/thumbstick/x", "/input/thumbstick/y", "/input/grip/value", "/input/grip/force",
    "/input/finger/index", "/input/finger/middle", "/input/finger/ring", "/input/finger/pinky"
};
static_assert(std::size(boolean_paths) == PIB_SVR_BOOL_COUNT && std::size(scalar_paths) == PIB_SVR_SCALAR_COUNT);
}

void InputCapture::Register(Bindings& bindings, uint64_t container, uint64_t component, unsigned index) {
    if (!container || !component) return;
    std::unique_lock guard(lock_);
    auto* state = &containers_[container];
    // Reactivation can assign a new handle to an existing component. Retire
    // the old binding; a delayed update on it must not re-press a button.
    for (auto it = bindings.begin(); it != bindings.end(); ++it) {
        if (it->second.state != state || it->second.index != index) continue;
        if (it->first == component) return;
        bindings.erase(it);
        if (&bindings == &booleans_) {
            state->bool_known &= ~(1u << index);
            state->bool_values &= ~(1u << index);
        } else {
            state->scalar_known &= ~(1u << index);
            state->scalars[index] = 0;
        }
        break;
    }
    bindings[component] = {state, index};
}
void InputCapture::RegisterBooleanComponent(uint64_t container, const char* path, uint64_t component) {
    for (unsigned i = 0; path && i < std::size(boolean_paths); ++i)
        if (!std::strcmp(path, boolean_paths[i])) return Register(booleans_, container, component, i);
}
void InputCapture::RegisterScalarComponent(uint64_t container, const char* path, uint64_t component) {
    for (unsigned i = 0; path && i < std::size(scalar_paths); ++i)
        if (!std::strcmp(path, scalar_paths[i])) return Register(scalars_, container, component, i);
}
void InputCapture::RecordBooleanUpdate(uint64_t component, bool value, uint64_t now) {
    std::unique_lock guard(lock_);
    auto it = booleans_.find(component);
    if (it == booleans_.end()) return;
    auto& state = *it->second.state;
    const auto bit = 1u << it->second.index;
    state.bool_known |= bit;
    if (value) state.bool_values |= bit;
    else state.bool_values &= ~bit;
    state.last_input_ms = now;
}
void InputCapture::RecordScalarUpdate(uint64_t component, float value, uint64_t now) {
    std::unique_lock guard(lock_);
    auto it = scalars_.find(component);
    if (it == scalars_.end()) return;
    auto& state = *it->second.state;
    state.scalar_known |= 1u << it->second.index;
    state.scalars[it->second.index] = value;
    state.last_input_ms = now;
}
bool InputCapture::ReadContainerState(uint64_t container, PibSteamVrControllerInput& out) const {
    std::shared_lock guard(lock_);
    auto it = containers_.find(container);
    if (it == containers_.end()) return false;
    out = it->second;
    return true;
}
void InputCapture::ClearContainerState(uint64_t container) {
    std::unique_lock guard(lock_);
    auto it = containers_.find(container);
    if (it != containers_.end()) it->second = {};
}

namespace {
static_assert(sizeof(void*) == 8);
constexpr uint64_t closed = uint64_t{1} << 63;
std::atomic<uint64_t> gate{closed};
InputCapture* capture = nullptr;
bool attempted = false;
struct Table {
    void** slots = nullptr;
    std::atomic<void*> original[4]{};
};
Table tables[3];

// A cached wrapper may be called after Cleanup: its original is immutable and
// the module stays pinned. Only admitted calls can dereference capture.
struct Callback {
    bool admitted = false;
    Callback() {
        auto state = gate.load(std::memory_order_acquire);
        while (!(state & closed)) {
            if (gate.compare_exchange_weak(state, state + 1, std::memory_order_acq_rel)) {
                admitted = true;
                break;
            }
        }
    }
    ~Callback() { if (admitted) gate.fetch_sub(1, std::memory_order_release); }
};

template<unsigned N, typename... Extra>
vr::EVRInputError Create(void* self, vr::PropertyContainerHandle_t container, const char* path,
                         vr::VRInputComponentHandle_t* handle, Extra... extra) {
    const Callback callback;
    constexpr bool scalar = sizeof...(Extra) != 0;
    const auto original = reinterpret_cast<decltype(&Create<N,Extra...>)>(
        tables[N].original[scalar ? 2 : 0].load(std::memory_order_acquire));
    const auto result = original(self, container, path, handle, extra...);
    const DWORD error = GetLastError();
    if (callback.admitted && result == vr::VRInputError_None && handle) {
        try {
            if constexpr (scalar) capture->RegisterScalarComponent(container, path, *handle);
            else capture->RegisterBooleanComponent(container, path, *handle);
        } catch (const std::bad_alloc&) {} // An observation must not fail the driver's creation.
    }
    SetLastError(error);
    return result;
}
template<unsigned N, typename T>
vr::EVRInputError Update(void* self, vr::VRInputComponentHandle_t handle, T value, double offset) {
    const Callback callback;
    constexpr bool scalar = std::is_same_v<T, float>;
    const auto original = reinterpret_cast<decltype(&Update<N,T>)>(
        tables[N].original[scalar ? 3 : 1].load(std::memory_order_acquire));
    const auto result = original(self, handle, value, offset);
    const DWORD error = GetLastError();
    if (callback.admitted && result == vr::VRInputError_None) {
        if constexpr (scalar) capture->RecordScalarUpdate(handle, value, GetTickCount64());
        else capture->RecordBooleanUpdate(handle, value, GetTickCount64());
    }
    SetLastError(error);
    return result;
}
template<unsigned N>
const std::array<void*, 4> wrappers_for = {
    reinterpret_cast<void*>(&Create<N>), reinterpret_cast<void*>(&Update<N,bool>),
    reinterpret_cast<void*>(&Create<N,vr::EVRScalarType,vr::EVRScalarUnits>), reinterpret_cast<void*>(&Update<N,float>)
};
const std::array wrappers = {wrappers_for<0>, wrappers_for<1>, wrappers_for<2>};

bool Prepare(Table& table, void** slots) {
    MEMORY_BASIC_INFORMATION image{};
    if (!VirtualQuery(slots, &image, sizeof(image)) || image.Type != MEM_IMAGE || image.State != MEM_COMMIT ||
        (image.Protect & PAGE_GUARD) || (image.Protect & PAGE_NOACCESS)) return false;
    const auto end = reinterpret_cast<uintptr_t>(image.BaseAddress) + image.RegionSize;
    if (end - reinterpret_cast<uintptr_t>(slots) < sizeof(table.original)) return false;
    table.slots = slots;
    for (unsigned i = 0; i < 4; ++i) {
        auto target = static_cast<void* volatile*>(slots)[i];
        MEMORY_BASIC_INFORMATION code{};
        if (!VirtualQuery(target, &code, sizeof(code)) || code.AllocationBase != image.AllocationBase ||
            code.State != MEM_COMMIT || (code.Protect & PAGE_GUARD) ||
            !(code.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)))
            return false;
        table.original[i].store(target, std::memory_order_release);
    }
    return true;
}
bool Exchange(unsigned index, bool install) {
    auto& t = tables[index];
    DWORD old = 0;
    if (!VirtualProtect(t.slots, sizeof(t.original), PAGE_READWRITE, &old)) return false;
    bool success = true;
    for (unsigned i = 0; i < 4; ++i) {
        auto original = t.original[i].load(std::memory_order_acquire);
        auto expected = install ? original : wrappers[index][i];
        auto desired = install ? wrappers[index][i] : original;
        if (InterlockedCompareExchangePointer(t.slots + i, desired, expected) != expected) success = false;
    }
    DWORD ignored;
    return VirtualProtect(t.slots, sizeof(t.original), old, &ignored) && success;
}
}

bool InputCapture::Start(vr::IVRDriverContext* context) {
    if (attempted || !context) return false;
    attempted = true;
    unsigned count = 0;
    for (const char* version : {"IVRDriverInput_005", "IVRDriverInput_004", "IVRDriverInput_003"}) {
        vr::EVRInitError error{};
        auto object = static_cast<void***>(context->GetGenericInterface(version, &error));
        if (!object || error) continue;
        bool duplicate = false;
        for (unsigned i = 0; i < count; ++i) duplicate |= tables[i].slots == *object;
        if (duplicate) continue;
        if (!Prepare(tables[count], *object)) return false;
        ++count;
    }
    HMODULE module;
    if (!count || !GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_PIN | GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
                                      reinterpret_cast<LPCWSTR>(&gate), &module)) return false;
    for (unsigned i = 0; i < count; ++i) {
        if (!Exchange(i, true)) {
            for (unsigned j = 0; j <= i; ++j) Exchange(j, false);
            return false;
        }
    }
    for (unsigned i = 0; i < count; ++i) {
        for (unsigned slot = 0; slot < 4; ++slot) {
            if (static_cast<void* volatile*>(tables[i].slots)[slot] != wrappers[i][slot]) {
                for (unsigned j = 0; j < count; ++j) Exchange(j, false);
                return false;
            }
        }
    }
    capture = this;
    gate.store(0, std::memory_order_release);
    return true;
}
void InputCapture::Stop() {
    gate.fetch_or(closed, std::memory_order_acq_rel);
    while (gate.load(std::memory_order_acquire) != closed) Sleep(0);
    capture = nullptr;
}
}
