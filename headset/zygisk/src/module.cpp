// PicoIndexBridge - Thin multi-target Zygisk loader for PICO 4 Pro (OS 5.13.7, ARM64).
//
// Strictly matches ONLY:
//   1. com.pico.xr.openxr_runtime -> payload/libpib_hook.so     (tracking/input/SHM/live-state publisher)
//   2. com.picoxr.xrshell         -> payload/libpib_xrshell.so  (dynamic 3D Valve Index Knuckles mesh)
//   3. com.picovr.settings        -> payload/libpib_settings.so (dynamic Knuckles UI icons + exact battery)
//   4. com.pvr.vrshell            -> payload/libpib_vrshell.so (Unity desktop model)
//
// Reads the root-owned payload library and config from the Magisk module directory before
// specialization, stages it into the app's private directory, dlopens it (with bionic
// __loader_dlopen fallback), and calls its init entry point. Every other process unloads immediately.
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

TargetRole g_role = TargetRole::None;
int g_payload_fd = -1;
JavaVM* g_jvm = nullptr;
char g_token[96] = {};
uint16_t g_udp_port = kDefaultUdpPort;
uint16_t g_companion_port = kDefaultCompanionPort;
int g_suppress_hand = 1;

void close_fds() {
    if (g_payload_fd >= 0) {
        close(g_payload_fd);
        g_payload_fd = -1;
    }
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

bool read_small_from_dir(int dir_fd, const char* rel_path, char* out, size_t cap) {
    int fd = openat(dir_fd, rel_path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return false;
    ssize_t n = read(fd, out, cap - 1);
    close(fd);
    if (n <= 0) return false;
    out[n] = '\0';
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

bool copy_fd_to_file(int fd, const char* dst) {
    if (lseek(fd, 0, SEEK_SET) < 0) return false;
    char tmp[1280];
    int len = snprintf(tmp, sizeof(tmp), "%s.XXXXXX", dst);
    if (len < 0 || (size_t)len >= sizeof(tmp)) return false;
    int out = mkstemp(tmp);
    if (out < 0) return false;
    char buf[65536];
    bool ok = true;
    for (;;) {
        ssize_t n = read(fd, buf, sizeof(buf));
        if (n == 0) break;
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) { ok = false; break; }
        ssize_t off = 0;
        while (off < n) {
            ssize_t w = write(out, buf + off, (size_t)(n - off));
            if (w < 0 && errno == EINTR) continue;
            if (w <= 0) { ok = false; break; }
            off += w;
        }
        if (!ok) break;
    }
    if (fchmod(out, 0700) != 0) ok = false;
    if (close(out) != 0) ok = false;
    if (ok && rename(tmp, dst) != 0) ok = false;
    if (!ok) unlink(tmp);
    return ok;
}

void* open_payload_library(const char* path) {
    void* handle = dlopen(path, RTLD_NOW | RTLD_GLOBAL);
    if (handle) return handle;
    using LoaderDlopen = void* (*)(const char*, int, const void*);
    void* libdl = dlopen("libdl.so", RTLD_LAZY | RTLD_NOLOAD);
    void* liblog = dlopen("liblog.so", RTLD_LAZY | RTLD_NOLOAD);
    auto loader_dlopen = reinterpret_cast<LoaderDlopen>(
        dlsym(libdl ? libdl : RTLD_DEFAULT, "__loader_dlopen"));
    const void* caller = liblog ? dlsym(liblog, "__android_log_print") : nullptr;
    if (liblog) dlclose(liblog);
    if (libdl) dlclose(libdl);
    if (!loader_dlopen || !caller) return nullptr;
    return loader_dlopen(path, RTLD_NOW | RTLD_GLOBAL, caller);
}

void stage_and_start_payload(const char* stage_dir) {
    const char* so_name = payload_so_name(g_role);
    if (!so_name) {
        close_fds();
        return;
    }
    if (mkdir(stage_dir, 0700) != 0 && errno != EEXIST) {
        LOGE("mkdir %s failed: errno=%d (%s)", stage_dir, errno, strerror(errno));
        close_fds();
        return;
    }

    char dst[1200];
    snprintf(dst, sizeof(dst), "%s/%s", stage_dir, so_name);
    bool ok = copy_fd_to_file(g_payload_fd, dst);
    close_fds();
    if (!ok) {
        LOGE("stage %s to %s failed: errno=%d (%s)", so_name, dst, errno, strerror(errno));
        return;
    }

    void* handle = open_payload_library(dst);
    if (!handle) {
        LOGE("dlopen %s failed: %s", dst, dlerror());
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
        api_->setOption(zygisk::DLCLOSE_MODULE_LIBRARY);
    }

    void preAppSpecialize(zygisk::AppSpecializeArgs* args) override {
        g_role = TargetRole::None;
        close_fds();
        if (!args || !args->nice_name) {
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
            g_role = TargetRole::None;
            api_->setOption(zygisk::DLCLOSE_MODULE_LIBRARY);
            return;
        }

        // Check kill-switch file inside module directory.
        struct stat st {};
        if (fstatat(dir, "killswitch", &st, AT_SYMLINK_NOFOLLOW) == 0) {
            LOGI("killswitch present; skipping injection for %s", role_proc_name(g_role));
            close(dir);
            g_role = TargetRole::None;
            api_->setOption(zygisk::DLCLOSE_MODULE_LIBRARY);
            return;
        }

        const char* rel = payload_rel_path(g_role);
        int pfd = openat(dir, rel, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        if (pfd < 0) {
            LOGE("open %s failed: errno=%d", rel, errno);
            close(dir);
            g_role = TargetRole::None;
            api_->setOption(zygisk::DLCLOSE_MODULE_LIBRARY);
            return;
        }
        struct stat pst {};
        if (fstat(pfd, &pst) != 0 || !S_ISREG(pst.st_mode) || pst.st_size == 0) {
            LOGE("invalid %s", rel);
            close(pfd);
            close(dir);
            g_role = TargetRole::None;
            api_->setOption(zygisk::DLCLOSE_MODULE_LIBRARY);
            return;
        }
        if (args->fds_to_ignore && !api_->exemptFd(pfd)) {
            LOGE("exemptFd failed for %s", rel);
            close(pfd);
            close(dir);
            g_role = TargetRole::None;
            api_->setOption(zygisk::DLCLOSE_MODULE_LIBRARY);
            return;
        }
        g_payload_fd = pfd;

        if (g_role == TargetRole::OpenXrRuntime) {
            if (read_small_from_dir(dir, "config/token.txt", g_token, sizeof(g_token))) {
                trim_inplace(g_token);
            } else {
                int tfd = open("/data/adb/pico_index_bridge/token.txt", O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
                if (tfd >= 0) {
                    ssize_t n = read(tfd, g_token, sizeof(g_token) - 1);
                    close(tfd);
                    if (n > 0) {
                        g_token[n] = '\0';
                        trim_inplace(g_token);
                    }
                }
            }
            char cfg_buf[1024] = {};
            if (read_small_from_dir(dir, "config/bridge.conf", cfg_buf, sizeof(cfg_buf))) {
                parse_config(cfg_buf);
            }
        }
        close(dir);
        LOGI("preAppSpecialize: armed target %s (%s, fd=%d)", role_proc_name(g_role), rel, g_payload_fd);
    }

    void postAppSpecialize(const zygisk::AppSpecializeArgs* args) override {
        if (g_role == TargetRole::None || g_payload_fd < 0) {
            close_fds();
            api_->setOption(zygisk::DLCLOSE_MODULE_LIBRARY);
            return;
        }

        if (env_) {
            env_->GetJavaVM(&g_jvm);
        }

        char stage_dir[1024] = {};
        if (args && args->app_data_dir) {
            const char* data_dir = env_->GetStringUTFChars(args->app_data_dir, nullptr);
            if (data_dir && data_dir[0]) {
                snprintf(stage_dir, sizeof(stage_dir), "%s/pib", data_dir);
            }
            if (data_dir) env_->ReleaseStringUTFChars(args->app_data_dir, data_dir);
        }
        if (!stage_dir[0]) {
            snprintf(stage_dir, sizeof(stage_dir), "/data/user_de/0/%s/pib", role_proc_name(g_role));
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
                return;
            }
            free(dir_copy);
        }
        LOGE("failed to start boot_loader_thread rc=%d", rc);
        close_fds();
        api_->setOption(zygisk::DLCLOSE_MODULE_LIBRARY);
    }

private:
    zygisk::Api* api_ = nullptr;
    JNIEnv* env_ = nullptr;
};

REGISTER_ZYGISK_MODULE(PicoIndexBridgeModule)
