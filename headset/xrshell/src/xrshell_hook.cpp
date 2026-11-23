// PicoIndexBridge - Dynamic 3D Valve Index Knuckles Renderer Hook for com.picoxr.xrshell.
//
// Design:
//   - Registers an xevol3d::asset::xFolderProvider pointing at the Magisk payload xrshell_assets/
//     directory into xevol3d::asset::gRenderAssetManager (protocol "asset"). Existing XRShell APK
//     assets always hit provider #0 first; only our custom PIB_Knuckles assets fall through to #1.
//   - Instantiates a companion ControllerPhoenix model ("shader/sa_pib_knuckles.xml",
//     "mesh/PIB_Knuckles/") right after Scene::make() constructs the stock PICO4Controller model.
//   - Dynamically switches per hand between stock PICO 4 and Valve Index Knuckles based on the
//     live mmap state published by libpib_hook.so (with automatic lease-expiry fail-safe).
//   - Preserves Knuckles-exact .xra trigger/thumbstick/button animations by skipping PICO4's
//     hardcoded modifyActionFrame/setBoneInitInverseMatrix overrides ONLY during Knuckles init.
//   - Zero conflict with VD-PicoEnhance libvdhs_shell.so (which only hooks InputManager).

#include <android/log.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <atomic>

#include "shadowhook.h"
#include "xdl.h"
#include "live_state_reader.h"

#define TAG "pib-xrshell"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)

namespace {

constexpr const char* kDefaultAssetDir = "/data/user_de/0/com.pico.xr.openxr_runtime/pib/assets/xrshell_assets/";
constexpr const char* kKnucklesShader  = "shader/sa_pib_knuckles.xml";
constexpr const char* kKnucklesMesh    = "mesh/PIB_Knuckles/";

char g_asset_dir[512] = {};
std::atomic<bool> g_started{false};

// Live state consumer (accessed on XRShell's single render thread)
pib::LiveStateReader g_live_reader;

// Captured stock ControllerPhoenix + RHI + our companion Knuckles ControllerPhoenix
void* g_stock_phoenix = nullptr;
void* g_knuckles_phoenix = nullptr;
void* g_rhi = nullptr;
void* g_folder_provider = nullptr;
bool  g_provider_added = false;

// Thread-local guards for clean zero-offset hooking
thread_local bool     tls_in_knuckles_init = false;
thread_local bool     tls_force_hide_hand  = false;
thread_local void*    tls_hidden_src       = nullptr;
thread_local uint32_t tls_saved_status     = 0;

// Function pointer types matching libxrshell.so ARM64 C++ ABI
using FnSceneMake              = int64_t (*)(void* scene);
using FnSceneAddModel          = void (*)(void* scene, void* model);
using FnPhoenixCtor            = void (*)(void* self, void* rhi, const char* shader, const char* mesh);
using FnPhoenixInit            = void (*)(void* self);
using FnPhoenixSetTexType      = void (*)(void* self, int tex_type);
using FnPhoenixUpdateHand      = uint8_t (*)(void* self, void* clock, uint32_t input_source_type);
using FnGetInputSourceByType   = void* (*)(void* mgr, uint32_t input_source_type);
using FnModelEnablePoseTrack   = void (*)(void* model, uint32_t input_source_type);
using FnFolderProviderCtor     = void (*)(void* self, const char* root_dir, const char* protocol);
using FnFolderProviderLoad     = void* (*)(void* self, const char* path, const char* proto, const char* full, bool is_stream);
using FnAndroidAssetIsFolder   = uint8_t (*)(void* self, const char* path, const char* proto, const char* full);
using FnAssetMgrAddProvider    = void (*)(void* mgr, void* provider);
using FnActorModifyActionFrame = void (*)(void* actor, const void* param);
using FnActorSetBoneInitInv    = void (*)(void* actor, void* str_by_val_ptr, int idx);

// Originals & resolved helpers
FnSceneMake              g_orig_Scene_make              = nullptr;
FnSceneAddModel          g_fn_Scene_addModel            = nullptr;
FnPhoenixCtor            g_orig_Phoenix_ctor            = nullptr;
FnPhoenixInit            g_orig_Phoenix_init            = nullptr;
FnPhoenixSetTexType      g_orig_Phoenix_setTexType      = nullptr;
FnPhoenixUpdateHand      g_orig_Phoenix_updateHand      = nullptr;
FnGetInputSourceByType   g_orig_getInputSource          = nullptr;
FnModelEnablePoseTrack   g_fn_Model_enablePoseTracking  = nullptr;
FnFolderProviderCtor     g_fn_FolderProvider_ctor       = nullptr;
FnFolderProviderLoad     g_orig_FolderProvider_load     = nullptr;
FnAndroidAssetIsFolder   g_orig_AndroidAsset_isFolder   = nullptr;
FnAssetMgrAddProvider    g_fn_AssetMgr_addProvider      = nullptr;
FnActorModifyActionFrame g_orig_Actor_modifyActionFrame = nullptr;
FnActorSetBoneInitInv    g_orig_Actor_setBoneInitInv    = nullptr;
void*                    g_sym_gRenderAssetManager      = nullptr;

void* xdl_find(void* handle, const char* sym) {
    if (!handle || !sym) return nullptr;
    void* p = xdl_sym(handle, sym, nullptr);
    if (!p) p = xdl_dsym(handle, sym, nullptr);
    return p;
}

bool install_hook(void* handle, const char* sym, void* proxy, void** orig_out) {
    void* addr = xdl_find(handle, sym);
    if (!addr) {
        LOGW("symbol missing: %s", sym);
        return false;
    }
    void* stub = shadowhook_hook_func_addr(addr, proxy, orig_out);
    if (!stub) {
        LOGE("hook %s failed errno=%d (%s)", sym, shadowhook_get_errno(),
             shadowhook_to_errmsg(shadowhook_get_errno()));
        return false;
    }
    LOGI("hooked %s @ %p", sym, addr);
    return true;
}

bool knuckles_assets_ready() {
    char check_path[768];
    snprintf(check_path, sizeof(check_path), "%smesh/PIB_Knuckles/face", g_asset_dir);
    struct stat st {};
    if (stat(check_path, &st) != 0 || st.st_size <= 0) return false;
    snprintf(check_path, sizeof(check_path), "%sshader/sa_pib_knuckles.xml", g_asset_dir);
    if (stat(check_path, &st) != 0 || st.st_size <= 0) return false;
    snprintf(check_path, sizeof(check_path), "%stexture/PIB_Knuckles.png", g_asset_dir);
    if (stat(check_path, &st) != 0 || st.st_size <= 0) return false;
    return true;
}

// ---- Hook Proxies ----

static bool is_knuckles_asset_path(const char* s) {
    if (!s) return false;
    return (strstr(s, "PIB_Knuckles") != nullptr) || (strstr(s, "sa_pib_knuckles") != nullptr);
}

uint8_t proxy_AndroidAsset_isFolder(void* self, const char* path, const char* proto, const char* full) {
    // Android NDK AAssetManager_openDir returns non-NULL even for nonexistent APK paths,
    // which otherwise traps xAssetManager::load on provider #0 and prevents fallback to xFolderProvider!
    if (is_knuckles_asset_path(path) || is_knuckles_asset_path(full)) {
        return 0;
    }
    return g_orig_AndroidAsset_isFolder ? g_orig_AndroidAsset_isFolder(self, path, proto, full) : 0;
}

void* proxy_FolderProvider_load(void* self, const char* path, const char* proto, const char* full, bool is_stream) {
    if (self == g_folder_provider && path) {
        // xFileSystem::IsFileExist uses access(F_OK), which returns true for directories too!
        // Return nullptr for directories (e.g. mesh/PIB_Knuckles/) so xAssetManager falls through to isFolder().
        const char* rel = (path[0] == '/') ? (path + 1) : path;
        char full_disk[1024];
        snprintf(full_disk, sizeof(full_disk), "%s%s", g_asset_dir, rel);
        struct stat st {};
        if (stat(full_disk, &st) != 0 || !S_ISREG(st.st_mode)) {
            return nullptr;
        }
    }
    return g_orig_FolderProvider_load ? g_orig_FolderProvider_load(self, path, proto, full, is_stream) : nullptr;
}

void proxy_Phoenix_ctor(void* self, void* rhi, const char* shader, const char* mesh) {
    if (g_orig_Phoenix_ctor) {
        g_orig_Phoenix_ctor(self, rhi, shader, mesh);
    }
    if (mesh && strstr(mesh, "PICO4Controller") != nullptr) {
        g_stock_phoenix = self;
        g_rhi = rhi;
        LOGI("captured stock ControllerPhoenix=%p rhi=%p", self, rhi);
    }
}

void proxy_Phoenix_init(void* self) {
    if (!g_orig_Phoenix_init) return;
    if (self == g_knuckles_phoenix) {
        tls_in_knuckles_init = true;
        g_orig_Phoenix_init(self);
        tls_in_knuckles_init = false;
    } else {
        g_orig_Phoenix_init(self);
    }
}

void proxy_Actor_modifyActionFrame(void* actor, const void* param) {
    if (tls_in_knuckles_init) {
        // Keep Knuckles-exact .xra keyframes intact (skip PICO4 hardcoded rotations/translations).
        return;
    }
    if (g_orig_Actor_modifyActionFrame) {
        g_orig_Actor_modifyActionFrame(actor, param);
    }
}

void proxy_Actor_setBoneInitInv(void* actor, void* str_by_val_ptr, int idx) {
    if (tls_in_knuckles_init) {
        return;
    }
    if (g_orig_Actor_setBoneInitInv) {
        g_orig_Actor_setBoneInitInv(actor, str_by_val_ptr, idx);
    }
}

void proxy_Phoenix_setTexType(void* self, int tex_type) {
    if (self == g_knuckles_phoenix) {
        // Never overwrite PIB_Knuckles.png with PICO4Merge.png / PICO4Merge_Dark.png!
        return;
    }
    if (g_orig_Phoenix_setTexType) {
        g_orig_Phoenix_setTexType(self, tex_type);
    }
}

void* proxy_InputManager_getInputSource(void* mgr, uint32_t input_source_type) {
    void* src = g_orig_getInputSource ? g_orig_getInputSource(mgr, input_source_type) : nullptr;
    if (tls_force_hide_hand && src != nullptr && tls_hidden_src == nullptr) {
        auto* status_ptr = reinterpret_cast<uint32_t*>(reinterpret_cast<uint8_t*>(src) + 0x20);
        tls_saved_status = *status_ptr;
        tls_hidden_src = src;
        *status_ptr = 0u;
    }
    return src;
}

uint8_t proxy_Phoenix_updateHand(void* self, void* clock, uint32_t input_source_type) {
    if (!g_orig_Phoenix_updateHand) return 0;

    // Only dynamically toggle if our Knuckles model is successfully instantiated!
    if (!g_knuckles_phoenix || (self != g_stock_phoenix && self != g_knuckles_phoenix)) {
        return g_orig_Phoenix_updateHand(self, clock, input_source_type);
    }

    int hand_idx = -1;
    if (input_source_type == 2u) {
        hand_idx = 0; // Left
    } else if (input_source_type == 4u) {
        hand_idx = 1; // Right
    }
    if (hand_idx < 0) {
        return g_orig_Phoenix_updateHand(self, clock, input_source_type);
    }

    PibLiveState st {};
    const bool fresh = g_live_reader.Read(pib::LiveStateNowBoottimeMs(), &st);
    const bool hand_virt = fresh &&
                           ((st.active_mask & (1u << hand_idx)) != 0u) &&
                           (st.phys_connected[hand_idx] == 0u);

    const bool want_hide = (self == g_stock_phoenix) ? hand_virt : !hand_virt;
    if (want_hide) {
        tls_hidden_src = nullptr;
        tls_saved_status = 0u;
        tls_force_hide_hand = true;
        uint8_t r = g_orig_Phoenix_updateHand(self, clock, input_source_type);
        tls_force_hide_hand = false;
        if (tls_hidden_src != nullptr) {
            *reinterpret_cast<uint32_t*>(reinterpret_cast<uint8_t*>(tls_hidden_src) + 0x20) = tls_saved_status;
            tls_hidden_src = nullptr;
        }
        return r;
    }
    return g_orig_Phoenix_updateHand(self, clock, input_source_type);
}

int64_t proxy_Scene_make(void* scene) {
    int64_t ret = g_orig_Scene_make ? g_orig_Scene_make(scene) : 0;

    if (g_knuckles_phoenix || !g_stock_phoenix || !g_rhi) {
        return ret;
    }
    if (!g_fn_FolderProvider_ctor || !g_fn_AssetMgr_addProvider ||
        !g_sym_gRenderAssetManager || !g_fn_Scene_addModel || !g_fn_Model_enablePoseTracking) {
        LOGW("Scene::make: missing helper symbols; staying on stock PICO 4 model");
        return ret;
    }
    if (!knuckles_assets_ready()) {
        LOGW("Scene::make: Knuckles assets missing under %s; staying on stock PICO 4 model", g_asset_dir);
        return ret;
    }

    if (!g_provider_added) {
        void* fp = calloc(1, 0x60); // sizeof(xevol3d::asset::xFolderProvider) == 0x40 (+32B safety margin)
        if (!fp) return ret;
        g_fn_FolderProvider_ctor(fp, g_asset_dir, "asset");
        g_folder_provider = fp;
        g_fn_AssetMgr_addProvider(g_sym_gRenderAssetManager, fp);
        g_provider_added = true;
        LOGI("registered xFolderProvider(%s, \"asset\") into gRenderAssetManager", g_asset_dir);
    }

    // Allocate & initialize companion ControllerPhoenix (exact size 0xF8 from Scene::make 0x1f116c)
    void* knu = calloc(1, 0xF8);
    if (!knu) return ret;

    g_knuckles_phoenix = knu;
    g_orig_Phoenix_ctor(knu, g_rhi, kKnucklesShader, kKnucklesMesh);
    g_fn_Model_enablePoseTracking(knu, 2u);
    *(reinterpret_cast<uint8_t*>(knu) + 88) = 1;

    // Directly invoke our proxy_Phoenix_init (sets tls_in_knuckles_init=true -> g_orig_Phoenix_init)
    proxy_Phoenix_init(knu);

    g_fn_Scene_addModel(scene, knu);
    LOGI("instantiated companion 3D Valve Index Knuckles model=%p in Scene=%p", knu, scene);
    return ret;
}

void* worker_thread(void*) {
    pthread_setname_np(pthread_self(), "pib-xrshell");

    // Poll fast (15 ms) so hooks attach right as libxrshell.so maps, BEFORE Scene::make() runs!
    void* lib = nullptr;
    for (int i = 0; i < 4000; ++i) {
        lib = xdl_open("libxrshell.so", XDL_DEFAULT);
        if (lib) break;
        usleep(15 * 1000);
    }
    if (!lib) {
        LOGE("libxrshell.so never loaded; exiting passive");
        return nullptr;
    }

    int sh_rc = shadowhook_init(SHADOWHOOK_MODE_UNIQUE, false);
    if (sh_rc != 0) {
        LOGE("shadowhook_init failed rc=%d errno=%d", sh_rc, shadowhook_get_errno());
        xdl_close(lib);
        return nullptr;
    }

    g_fn_Scene_addModel           = reinterpret_cast<FnSceneAddModel>(xdl_find(lib, "_ZN5Scene8addModelEP5Model"));
    g_fn_Model_enablePoseTracking = reinterpret_cast<FnModelEnablePoseTrack>(xdl_find(lib, "_ZN5Model18enablePoseTrackingE15InputSourceType"));
    g_fn_FolderProvider_ctor      = reinterpret_cast<FnFolderProviderCtor>(xdl_find(lib, "_ZN7xevol3d5asset15xFolderProviderC1EPKcS3_"));
    g_fn_AssetMgr_addProvider     = reinterpret_cast<FnAssetMgrAddProvider>(xdl_find(lib, "_ZN7xevol3d5asset13xAssetManager11addProviderEPNS0_14xAssetProviderE"));
    g_sym_gRenderAssetManager     = xdl_find(lib, "_ZN7xevol3d5asset19gRenderAssetManagerE");

    bool ok = true;
    ok &= install_hook(lib, "_ZN5Scene4makeEv",
                       reinterpret_cast<void*>(proxy_Scene_make),
                       reinterpret_cast<void**>(&g_orig_Scene_make));
    ok &= install_hook(lib, "_ZN17ControllerPhoenixC1EPN7xevol3d8graphics3rhi11xGraphicRHIEPKcS6_",
                       reinterpret_cast<void*>(proxy_Phoenix_ctor),
                       reinterpret_cast<void**>(&g_orig_Phoenix_ctor));
    ok &= install_hook(lib, "_ZN17ControllerPhoenix10initializeEv",
                       reinterpret_cast<void*>(proxy_Phoenix_init),
                       reinterpret_cast<void**>(&g_orig_Phoenix_init));
    ok &= install_hook(lib, "_ZN17ControllerPhoenix14setTextureTypeE11TextureType",
                       reinterpret_cast<void*>(proxy_Phoenix_setTexType),
                       reinterpret_cast<void**>(&g_orig_Phoenix_setTexType));
    ok &= install_hook(lib, "_ZN17ControllerPhoenix6updateEPN7xevol3d5async16xClasicTimeClockE15InputSourceType",
                       reinterpret_cast<void*>(proxy_Phoenix_updateHand),
                       reinterpret_cast<void**>(&g_orig_Phoenix_updateHand));
    ok &= install_hook(lib, "_ZN12InputManager25getInputSourceByInputTypeE15InputSourceType",
                       reinterpret_cast<void*>(proxy_InputManager_getInputSource),
                       reinterpret_cast<void**>(&g_orig_getInputSource));
    ok &= install_hook(lib, "_ZN7xevol3d5asset28xAndroidAssetManagerProvider8isFolderEPKcS3_S3_",
                       reinterpret_cast<void*>(proxy_AndroidAsset_isFolder),
                       reinterpret_cast<void**>(&g_orig_AndroidAsset_isFolder));
    ok &= install_hook(lib, "_ZN7xevol3d5asset15xFolderProvider4loadEPKcS3_S3_b",
                       reinterpret_cast<void*>(proxy_FolderProvider_load),
                       reinterpret_cast<void**>(&g_orig_FolderProvider_load));

    install_hook(lib, "_ZN7xevol3d8graphics3rhi23xSkeletonAnimationActor17modifyActionFrameERKNS2_22ModifyActionFrameParamE",
                 reinterpret_cast<void*>(proxy_Actor_modifyActionFrame),
                 reinterpret_cast<void**>(&g_orig_Actor_modifyActionFrame));
    install_hook(lib, "_ZN7xevol3d8graphics3rhi23xSkeletonAnimationActor24setBoneInitInverseMatrixENSt6__ndk112basic_stringIcNS3_11char_traitsIcEENS3_9allocatorIcEEEEi",
                 reinterpret_cast<void*>(proxy_Actor_setBoneInitInv),
                 reinterpret_cast<void**>(&g_orig_Actor_setBoneInitInv));

    xdl_close(lib);
    LOGI("libpib_xrshell hooks installed (core_ok=%d, assets_ready=%d, dir=%s)",
         ok ? 1 : 0, knuckles_assets_ready() ? 1 : 0, g_asset_dir);
    return nullptr;
}

} // namespace

extern "C" __attribute__((visibility("default")))
int pib_xrshell_init(const char* asset_dir) {
    if (g_started.exchange(true)) return 0;
    const char* src = (asset_dir && asset_dir[0]) ? asset_dir : kDefaultAssetDir;
    snprintf(g_asset_dir, sizeof(g_asset_dir), "%s", src);
    size_t n = strlen(g_asset_dir);
    if (n > 0 && n + 1 < sizeof(g_asset_dir) && g_asset_dir[n - 1] != '/') {
        g_asset_dir[n] = '/';
        g_asset_dir[n + 1] = '\0';
    }

    pthread_t tid;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    int rc = pthread_create(&tid, &attr, worker_thread, nullptr);
    pthread_attr_destroy(&attr);
    return rc == 0 ? 0 : -1;
}
