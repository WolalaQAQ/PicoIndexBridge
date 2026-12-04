// PicoIndexBridge - Thin multi-target Zygisk loader for PICO 4 Pro (OS 5.13.7, ARM64).
//
// Strictly matches ONLY:
//   1. com.pico.xr.openxr_runtime -> payload/libpib_hook.so     (tracking/input/SHM/live-state publisher)
//   2. com.picoxr.xrshell         -> payload/libpib_xrshell.so  (dynamic 3D Valve Index Knuckles mesh)
//   3. com.picovr.settings        -> payload/libpib_settings.so (dynamic Knuckles UI icons + exact battery)
//   4. com.pvr.vrshell            -> payload/libpib_vrshell.so (Unity desktop model)
//
// Reads the root-owned payload library and config from the Magisk module directory into memory
// before specialization (closing every module FD immediately so no FDs cross specialization and
// api_->exemptFd() is never called), stages the library atomically into the app's private
// directory after specialization, dlopens it (with bionic __loader_dlopen fallback), and calls
// its init entry point. Every other process unloads immediately.
//
// APP_STL=none (libc + liblog + libdl only).
#include <sys/types.h>
#include "zygisk.hpp"

#include <android/log.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/system_properties.h>
#include <unistd.h>

#define TAG "pib-zygisk"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)

namespace {

enum class TargetRole {
    None = 0,
    OpenXrRuntime,
    XrShell,
    Settings,
    VrShell,
};

constexpr const char* kProcOpenXr   = "com.pico.xr.openxr_runtime";
constexpr const char* kProcXrShell  = "com.picoxr.xrshell";
constexpr const char* kProcSettings = "com.picovr.settings";
constexpr const char* kProcVrShell  = "com.pvr.vrshell";

constexpr const char* kSharedAssetRoot = "/data/user_de/0/com.pico.xr.openxr_runtime/pib/assets";
constexpr uint16_t kDefaultUdpPort = 29755;
constexpr uint16_t kDefaultCompanionPort = 29756;
constexpr size_t kMaxPayloadBytes = 16u * 1024u * 1024u;

TargetRole g_role = TargetRole::None;
uint8_t* g_payload_buf = nullptr;
size_t g_payload_size = 0;
JavaVM* g_jvm = nullptr;
char g_token[96] = {};
uint16_t g_udp_port = kDefaultUdpPort;
uint16_t g_companion_port = kDefaultCompanionPort;
int g_suppress_hand = 1;

void clear_payload() {
    free(g_payload_buf);
    g_payload_buf = nullptr;
    g_payload_size = 0;
}

void reset_state() {
    g_role = TargetRole::None;
    clear_payload();
    g_jvm = nullptr;
    g_token[0] = '\0';
    g_udp_port = kDefaultUdpPort;
    g_companion_port = kDefaultCompanionPort;
    g_suppress_hand = 1;
}

const char* payload_rel_path(TargetRole role) {
    switch (role) {
        case TargetRole::OpenXrRuntime: return "payload/libpib_hook.so";
        case TargetRole::XrShell:       return "payload/libpib_xrshell.so";
        case TargetRole::Settings:      return "payload/libpib_settings.so";
        case TargetRole::VrShell:       return "payload/libpib_vrshell.so";
        default:                        return nullptr;
    }
}

const char* payload_so_name(TargetRole role) {
    switch (role) {
        case TargetRole::OpenXrRuntime: return "libpib_hook.so";
        case TargetRole::XrShell:       return "libpib_xrshell.so";
        case TargetRole::Settings:      return "libpib_settings.so";
        case TargetRole::VrShell:       return "libpib_vrshell.so";
        default:                        return nullptr;
    }
}

const char* role_proc_name(TargetRole role) {
    switch (role) {
        case TargetRole::OpenXrRuntime: return kProcOpenXr;
        case TargetRole::XrShell:       return kProcXrShell;
        case TargetRole::Settings:      return kProcSettings;
        case TargetRole::VrShell:       return kProcVrShell;
        default:                        return "";
    }
}

bool is_hex_digit(char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

bool is_valid_hex_token(const char* s) {
    if (!s) return false;
    size_t len = 0;
    for (; s[len] != '\0'; ++len) {
        if (!is_hex_digit(s[len])) return false;
    }
    return len == 64;
}

bool read_small_fd(int fd, char* out, size_t cap) {
    if (!out || cap < 2) return false;
    out[0] = '\0';
    struct stat st {};
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        return false;
    }
    size_t off = 0;
    while (off < cap - 1) {
        ssize_t n = read(fd, out + off, (cap - 1) - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            out[0] = '\0';
            return false;
        }
        if (n == 0) break;
        off += static_cast<size_t>(n);
    }
    if (off == 0) {
        out[0] = '\0';
        return false;
    }
    if (off == cap - 1) {
        // Reject oversized small files instead of silently parsing a truncated prefix.
        char extra = 0;
        ssize_t tail = -1;
        do {
            tail = read(fd, &extra, 1);
        } while (tail < 0 && errno == EINTR);
        if (tail != 0) {
            out[0] = '\0';
            return false;
        }
    }
    out[off] = '\0';
    return true;
}

bool read_small_from_dir(int dir_fd, const char* rel_path, char* out, size_t cap) {
    if (!out || cap < 2) return false;
    out[0] = '\0';
    int fd = openat(dir_fd, rel_path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return false;
    bool ok = read_small_fd(fd, out, cap);
    close(fd);
    return ok;
}

bool read_fd_to_buffer(int fd, uint8_t** out_buf, size_t* out_size) {
    if (!out_buf || !out_size) {
        errno = EINVAL;
        return false;
    }
    struct stat st {};
    if (fstat(fd, &st) != 0) {
        return false;
    }
    if (!S_ISREG(st.st_mode) || st.st_size <= 0) {
        errno = EINVAL;
        return false;
    }
    if (static_cast<uint64_t>(st.st_size) > static_cast<uint64_t>(kMaxPayloadBytes)) {
        errno = EFBIG;
        return false;
    }
    const size_t size = static_cast<size_t>(st.st_size);
    uint8_t* buf = static_cast<uint8_t*>(malloc(size));
    if (!buf) {
        errno = ENOMEM;
        return false;
    }
    size_t off = 0;
    while (off < size) {
        ssize_t n = read(fd, buf + off, size - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            const int err = errno;
            free(buf);
            errno = err;
            return false;
        }
        if (n == 0) {
            free(buf);
            errno = EIO;
            return false;
        }
        off += static_cast<size_t>(n);
    }
    // Verify EOF so a concurrently growing file is not silently truncated.
    uint8_t extra = 0;
    ssize_t tail = -1;
    do {
        tail = read(fd, &extra, 1);
    } while (tail < 0 && errno == EINTR);
    if (tail != 0) {
        const int err = (tail < 0) ? errno : EIO;
        free(buf);
        errno = err;
        return false;
    }
    *out_buf = buf;
    *out_size = size;
    return true;
}

void trim_inplace(char* s) {
    size_t len = strlen(s);
    while (len > 0 && (s[len - 1] == '\n' || s[len - 1] == '\r' || s[len - 1] == ' ' || s[len - 1] == '\t')) {
        s[--len] = '\0';
    }
}

void parse_config(const char* text) {
    if (!text) return;
    const char* p = text;
    while (*p) {
        const char* nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        char line[128];
        if (len > 0 && len < sizeof(line)) {
            memcpy(line, p, len);
            line[len] = '\0';
            trim_inplace(line);
            if (strncmp(line, "udp_port=", 9) == 0) {
                long v = strtol(line + 9, nullptr, 10);
                if (v >= 1024 && v <= 65535) g_udp_port = (uint16_t)v;
            } else if (strncmp(line, "companion_port=", 15) == 0) {
                long v = strtol(line + 15, nullptr, 10);
                if (v >= 1024 && v <= 65535) g_companion_port = (uint16_t)v;
            } else if (strncmp(line, "suppress_hand_tracking=", 23) == 0) {
                g_suppress_hand = (line[23] != '0') ? 1 : 0;
            }
        }
        if (!nl) break;
        p = nl + 1;
    }
}

bool write_buffer_to_file(const uint8_t* data, size_t size, const char* dst) {
    if (!data || size == 0 || !dst || !dst[0]) {
        errno = EINVAL;
        return false;
    }
    char tmp[1280];
    int len = snprintf(tmp, sizeof(tmp), "%s.XXXXXX", dst);
    if (len < 0 || static_cast<size_t>(len) >= sizeof(tmp)) {
        errno = ENAMETOOLONG;
        return false;
    }
    int out = mkostemp(tmp, O_CLOEXEC);
    if (out < 0) return false;

    bool ok = true;
    int saved_err = 0;
    size_t off = 0;
    while (off < size) {
        ssize_t w = write(out, data + off, size - off);
        if (w < 0) {
            if (errno == EINTR) continue;
            saved_err = errno;
            ok = false;
            break;
        }
        if (w == 0) {
            saved_err = EIO;
            ok = false;
            break;
        }
        off += static_cast<size_t>(w);
    }
    if (ok && fchmod(out, 0700) != 0) {
        saved_err = errno;
        ok = false;
    }
    if (close(out) != 0 && ok) {
        saved_err = errno;
        ok = false;
    }
    if (ok && rename(tmp, dst) != 0) {
        saved_err = errno;
        ok = false;
    }
    if (!ok) {
        unlink(tmp);
        errno = saved_err;
    }
    return ok;
}

void* open_payload_library(const char* path) {
    void* handle = dlopen(path, RTLD_NOW | RTLD_GLOBAL);
    if (handle) return handle;
    // Standalone Zygisk implementations (e.g. ReZygisk) hide module libraries from
    // the linker soinfo list, so plain dlopen() falls back to the isolated anonymous
    // namespace and rejects app data paths. Retry through bionic's __loader_dlopen
    // using a default-namespace caller (liblog) so the payload loads in the default
    // linker namespace just as it does under built-in Zygisk.
    const char* primary_err = dlerror();
    char primary_copy[256] = {};
    if (primary_err) snprintf(primary_copy, sizeof(primary_copy), "%s", primary_err);

    using LoaderDlopen = void* (*)(const char*, int, const void*);
    void* libdl = dlopen("libdl.so", RTLD_LAZY | RTLD_NOLOAD);
    void* liblog = dlopen("liblog.so", RTLD_LAZY | RTLD_NOLOAD);
    auto loader_dlopen = reinterpret_cast<LoaderDlopen>(
        dlsym(libdl ? libdl : RTLD_DEFAULT, "__loader_dlopen"));
    const void* caller = liblog ? dlsym(liblog, "__android_log_print") : nullptr;
    if (loader_dlopen && caller) {
        handle = loader_dlopen(path, RTLD_NOW | RTLD_GLOBAL, caller);
    } else {
        LOGE("dlopen fallback unavailable (primary: %s)", primary_copy[0] ? primary_copy : "unknown");
    }
    if (liblog) dlclose(liblog);
    if (libdl) dlclose(libdl);
    return handle;
}

void stage_and_start_payload(const char* stage_dir) {
    uint8_t* payload_buf = g_payload_buf;
    size_t payload_size = g_payload_size;
    g_payload_buf = nullptr;
    g_payload_size = 0;

    const char* so_name = payload_so_name(g_role);
    if (!so_name || !payload_buf || payload_size == 0) {
        free(payload_buf);
        return;
    }
    if (mkdir(stage_dir, 0700) != 0 && errno != EEXIST) {
        LOGE("mkdir %s failed: errno=%d (%s)", stage_dir, errno, strerror(errno));
        free(payload_buf);
        return;
    }

    char dst[1200];
    int dst_len = snprintf(dst, sizeof(dst), "%s/%s", stage_dir, so_name);
    if (dst_len < 0 || static_cast<size_t>(dst_len) >= sizeof(dst)) {
        LOGE("stage path too long for %s/%s", stage_dir, so_name);
        free(payload_buf);
        return;
    }

    bool ok = write_buffer_to_file(payload_buf, payload_size, dst);
    const int write_err = ok ? 0 : errno;
    free(payload_buf);
    if (!ok) {
        LOGE("stage %s to %s failed: errno=%d (%s)", so_name, dst, write_err, strerror(write_err));
        return;
    }

    void* handle = open_payload_library(dst);
    if (!handle) {
        const char* err = dlerror();
        LOGE("dlopen %s failed: %s", dst, err ? err : "unknown");
        return;
    }

    if (g_role == TargetRole::OpenXrRuntime) {
        using HookInitFn = int (*)(const char*, uint16_t, uint16_t, int);
        auto init_fn = reinterpret_cast<HookInitFn>(dlsym(handle, "pib_hook_init"));
        if (!init_fn) {
            LOGE("dlsym pib_hook_init failed");
            return;
        }
        int rc = init_fn(g_token, g_udp_port, g_companion_port, g_suppress_hand);
        LOGI("pib_hook_init rc=%d udp=%u companion=%u suppress=%d",
             rc, (unsigned)g_udp_port, (unsigned)g_companion_port, g_suppress_hand);
    } else if (g_role == TargetRole::XrShell) {
        using XrShellInitFn = int (*)(const char*);
        auto init_fn = reinterpret_cast<XrShellInitFn>(dlsym(handle, "pib_xrshell_init"));
        if (!init_fn) {
            LOGE("dlsym pib_xrshell_init failed");
            return;
        }
        char asset_dir[512];
        snprintf(asset_dir, sizeof(asset_dir), "%s/xrshell_assets/", kSharedAssetRoot);
        int rc = init_fn(asset_dir);
        LOGI("pib_xrshell_init rc=%d assets=%s", rc, asset_dir);
    } else if (g_role == TargetRole::Settings) {
        using SettingsInitFn = int (*)(JavaVM*, const char*, const char*);
        auto init_fn = reinterpret_cast<SettingsInitFn>(dlsym(handle, "pib_settings_init"));
        if (!init_fn) {
            LOGE("dlsym pib_settings_init failed");
            return;
        }
        char dex_path[512];
        char icon_dir[512];
        snprintf(dex_path, sizeof(dex_path), "%s/pib_settings_ui.dex", kSharedAssetRoot);
        snprintf(icon_dir, sizeof(icon_dir), "%s/settings_icons", kSharedAssetRoot);
        int rc = init_fn(g_jvm, dex_path, icon_dir);
        LOGI("pib_settings_init rc=%d dex=%s icons=%s", rc, dex_path, icon_dir);
    } else if (g_role == TargetRole::VrShell) {
        using VrShellInitFn = int (*)(const char*);
        auto init_fn = reinterpret_cast<VrShellInitFn>(dlsym(handle, "pib_vrshell_init"));
        if (!init_fn) {
            LOGE("dlsym pib_vrshell_init failed");
            return;
        }
        char asset_dir[512];
        snprintf(asset_dir, sizeof(asset_dir), "%s/vrshell_assets", kSharedAssetRoot);
        int rc = init_fn(asset_dir);
        LOGI("pib_vrshell_init rc=%d assets=%s", rc, asset_dir);
    }
}

void* boot_loader_thread(void* ctx) {
    pthread_setname_np(pthread_self(), "pib-boot-load");
    // For XRShell, load immediately so Scene::make() hooks attach before the first frame initializes!
    if (g_role != TargetRole::XrShell) {
        char completed[PROP_VALUE_MAX] = {};
        while (__system_property_get("sys.boot_completed", completed) != 1 || completed[0] != '1') {
            sleep(1);
        }
    }
    LOGI("staging %s for %s", payload_so_name(g_role), role_proc_name(g_role));
    char* dir = static_cast<char*>(ctx);
    stage_and_start_payload(dir);
    free(dir);
    return nullptr;
}

} // namespace

class PicoIndexBridgeModule : public zygisk::ModuleBase {
public:
    void onLoad(zygisk::Api* api, JNIEnv* env) override {
        api_ = api;
        env_ = env;
    }

    void preServerSpecialize(zygisk::ServerSpecializeArgs*) override {
        if (api_) api_->setOption(zygisk::DLCLOSE_MODULE_LIBRARY);
    }

    void preAppSpecialize(zygisk::AppSpecializeArgs* args) override {
        reset_state();
        if (!api_) return;
        if (!env_ || !args || !args->nice_name) {
            api_->setOption(zygisk::DLCLOSE_MODULE_LIBRARY);
            return;
        }
        if (args->is_child_zygote && *args->is_child_zygote) {
            api_->setOption(zygisk::DLCLOSE_MODULE_LIBRARY);
            return;
        }
        const char* name = env_->GetStringUTFChars(args->nice_name, nullptr);
        if (name) {
            if (strcmp(name, kProcOpenXr) == 0) {
                g_role = TargetRole::OpenXrRuntime;
            } else if (strcmp(name, kProcXrShell) == 0) {
                g_role = TargetRole::XrShell;
            } else if (strcmp(name, kProcSettings) == 0) {
                g_role = TargetRole::Settings;
            } else if (strcmp(name, kProcVrShell) == 0) {
                g_role = TargetRole::VrShell;
            }
            env_->ReleaseStringUTFChars(args->nice_name, name);
        }
        if (g_role == TargetRole::None) {
            api_->setOption(zygisk::DLCLOSE_MODULE_LIBRARY);
            return;
        }

        int dir = api_->getModuleDir();
        if (dir < 0) {
            LOGE("getModuleDir failed");
            reset_state();
            api_->setOption(zygisk::DLCLOSE_MODULE_LIBRARY);
            return;
        }

        // Check kill-switch file inside module directory (fail closed on non-ENOENT lookup errors).
        struct stat st {};
        if (fstatat(dir, "killswitch", &st, AT_SYMLINK_NOFOLLOW) == 0) {
            LOGI("killswitch present; skipping injection for %s", role_proc_name(g_role));
            close(dir);
            reset_state();
            api_->setOption(zygisk::DLCLOSE_MODULE_LIBRARY);
            return;
        }
        if (errno != ENOENT) {
            LOGE("killswitch stat failed: errno=%d (%s); skipping injection for %s",
                 errno, strerror(errno), role_proc_name(g_role));
            close(dir);
            reset_state();
            api_->setOption(zygisk::DLCLOSE_MODULE_LIBRARY);
            return;
        }

        const char* rel = payload_rel_path(g_role);
        int pfd = openat(dir, rel, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
        if (pfd < 0) {
            LOGE("open %s failed: errno=%d (%s)", rel, errno, strerror(errno));
            close(dir);
            reset_state();
            api_->setOption(zygisk::DLCLOSE_MODULE_LIBRARY);
            return;
        }
        uint8_t* payload_buf = nullptr;
        size_t payload_size = 0;
        bool read_ok = read_fd_to_buffer(pfd, &payload_buf, &payload_size);
        const int read_err = read_ok ? 0 : errno;
        close(pfd);
        if (!read_ok) {
            LOGE("read %s failed: errno=%d (%s)", rel, read_err, strerror(read_err));
            close(dir);
            reset_state();
            api_->setOption(zygisk::DLCLOSE_MODULE_LIBRARY);
            return;
        }
        g_payload_buf = payload_buf;
        g_payload_size = payload_size;

        if (g_role == TargetRole::OpenXrRuntime) {
            char cand[sizeof(g_token)] = {};
            if (read_small_from_dir(dir, "config/token.txt", cand, sizeof(cand))) {
                trim_inplace(cand);
                if (is_valid_hex_token(cand)) {
                    memcpy(g_token, cand, 65);
                }
            }
            if (!g_token[0]) {
                int tfd = open("/data/adb/pico_index_bridge/token.txt",
                               O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
                if (tfd >= 0) {
                    cand[0] = '\0';
                    if (read_small_fd(tfd, cand, sizeof(cand))) {
                        trim_inplace(cand);
                        if (is_valid_hex_token(cand)) {
                            memcpy(g_token, cand, 65);
                        }
                    }
                    close(tfd);
                }
            }
            if (!g_token[0]) {
                LOGE("valid 64-hex auth token unavailable in module config or fallback");
            }
            char cfg_buf[1024] = {};
            if (read_small_from_dir(dir, "config/bridge.conf", cfg_buf, sizeof(cfg_buf))) {
                parse_config(cfg_buf);
            }
        }
        close(dir);
        LOGI("preAppSpecialize: armed target %s (%s, bytes=%zu)",
             role_proc_name(g_role), rel, g_payload_size);
    }

    void postAppSpecialize(const zygisk::AppSpecializeArgs* args) override {
        if (g_role == TargetRole::None || !g_payload_buf || g_payload_size == 0) {
            reset_state();
            if (api_) api_->setOption(zygisk::DLCLOSE_MODULE_LIBRARY);
            return;
        }

        if (env_) {
            env_->GetJavaVM(&g_jvm);
        }

        char stage_dir[1024] = {};
        bool supplied_dir_too_long = false;
        if (env_ && args && args->app_data_dir) {
            const char* data_dir = env_->GetStringUTFChars(args->app_data_dir, nullptr);
            if (data_dir && data_dir[0]) {
                int len = snprintf(stage_dir, sizeof(stage_dir), "%s/pib", data_dir);
                if (len < 0 || static_cast<size_t>(len) >= sizeof(stage_dir)) {
                    stage_dir[0] = '\0';
                    supplied_dir_too_long = true;
                }
            }
            if (data_dir) env_->ReleaseStringUTFChars(args->app_data_dir, data_dir);
        }
        if (supplied_dir_too_long) {
            LOGE("app_data_dir path too long for %s", role_proc_name(g_role));
            reset_state();
            if (api_) api_->setOption(zygisk::DLCLOSE_MODULE_LIBRARY);
            return;
        }
        if (!stage_dir[0]) {
            int len = snprintf(stage_dir, sizeof(stage_dir), "/data/user_de/0/%s/pib", role_proc_name(g_role));
            if (len < 0 || static_cast<size_t>(len) >= sizeof(stage_dir)) {
                LOGE("stage_dir path too long for %s", role_proc_name(g_role));
                reset_state();
                if (api_) api_->setOption(zygisk::DLCLOSE_MODULE_LIBRARY);
                return;
            }
        }

        char* dir_copy = strdup(stage_dir);
        int rc = ENOMEM;
        if (dir_copy) {
            pthread_t tid;
            pthread_attr_t attr;
            pthread_attr_init(&attr);
            pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
            rc = pthread_create(&tid, &attr, boot_loader_thread, dir_copy);
            pthread_attr_destroy(&attr);
            if (rc == 0) {
                // Worker thread executes code in this module; keep library mapped.
                return;
            }
            free(dir_copy);
        }
        LOGE("failed to start boot_loader_thread rc=%d", rc);
        reset_state();
        if (api_) api_->setOption(zygisk::DLCLOSE_MODULE_LIBRARY);
    }

private:
    zygisk::Api* api_ = nullptr;
    JNIEnv* env_ = nullptr;
};

REGISTER_ZYGISK_MODULE(PicoIndexBridgeModule)
