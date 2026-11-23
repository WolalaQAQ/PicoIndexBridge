// PicoIndexBridge - Dynamic Controller Status, Battery & Icon Hook for com.picovr.settings.
//
// Responsibilities:
//   1. ShadowHook the 4 JNI entry points in libcontroller_service.so (loaded lazily by settings):
//        - nativeGetControllerStatus       -> marks active virtual Knuckles online
//        - nativeGetControllerKeyData      -> supplies battery_volume (1..5) + charging_flag
//        - nativeGetControllerBondingState -> marks virtual Knuckles paired (state=1)
//        - nativeSetConnectionCallback     -> captures callback to push live connect/disconnect
//   2. Loads tiny in-memory DEX helper (org.pib.SettingsUiHelper) via InMemoryDexClassLoader and
//      exposes nativeReadLiveState(int[8]) so QuickSettingsActivity & ControllerCV3Fragment1
//      dynamically swap icons to Valve Index Knuckles and display exact 0..100% battery + charging,
//      automatically reverting to stock PICO 4 visuals the moment Knuckles disconnect.

#include <android/log.h>
#include <fcntl.h>
#include <jni.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/system_properties.h>
#include <unistd.h>

#include <atomic>
#include <mutex>
#include <vector>

#include "shadowhook.h"
#include "xdl.h"
#include "live_state_reader.h"

#define TAG "pib-settings"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)

namespace {

constexpr const char* kDefaultDexPath  = "/data/user_de/0/com.pico.xr.openxr_runtime/pib/assets/pib_settings_ui.dex";
constexpr const char* kDefaultIconDir  = "/data/user_de/0/com.pico.xr.openxr_runtime/pib/assets/settings_icons";

JavaVM* g_jvm = nullptr;
char g_dex_path[512] = {};
char g_icon_dir[512] = {};
std::atomic<bool> g_started{false};

std::mutex g_reader_mtx;
pib::LiveStateReader g_live_reader;

std::mutex g_cb_mtx;
jobject g_conn_cb_global = nullptr;
jobject* g_sym_conn_cb_slot = nullptr;
jclass g_spi_connect_cls = nullptr;

// Keep DEX bytes alive for the lifetime of InMemoryDexClassLoader's DirectByteBuffer.
std::vector<uint8_t> g_dex_bytes;

// JNI original function pointers in libcontroller_service.so
using FnNativeGetStatus  = jint (*)(JNIEnv*, jobject, jobject, jobject);
using FnNativeGetKeyData = jint (*)(JNIEnv*, jobject, jint, jobject);
using FnNativeGetBond    = jint (*)(JNIEnv*, jobject, jint, jobject);
using FnNativeSetConnCb  = jint (*)(JNIEnv*, jobject, jobject);

FnNativeGetStatus  g_orig_getStatus  = nullptr;
FnNativeGetKeyData g_orig_getKeyData = nullptr;
FnNativeGetBond    g_orig_getBond    = nullptr;
FnNativeSetConnCb  g_orig_setConnCb  = nullptr;

bool read_live(PibLiveState* out) {
    std::lock_guard<std::mutex> lk(g_reader_mtx);
    return g_live_reader.Read(pib::LiveStateNowBoottimeMs(), out);
}

bool is_hand_virtual(const PibLiveState& st, bool fresh, int hand_idx) {
    if (!fresh || hand_idx < 0 || hand_idx > 1) return false;
    return (st.active_mask & (1u << hand_idx)) != 0u;
}

void clear_exc(JNIEnv* env) {
    if (env->ExceptionCheck()) env->ExceptionClear();
}

void set_int_field(JNIEnv* env, jobject obj, const char* name, jint val) {
    if (!obj) return;
    jclass cls = env->GetObjectClass(obj);
    if (!cls) { clear_exc(env); return; }
    jfieldID fid = env->GetFieldID(cls, name, "I");
    if (fid) env->SetIntField(obj, fid, val);
    clear_exc(env);
    env->DeleteLocalRef(cls);
}

void set_str_field(JNIEnv* env, jobject obj, const char* name, const char* val) {
    if (!obj || !val) return;
    jclass cls = env->GetObjectClass(obj);
    if (!cls) { clear_exc(env); return; }
    jfieldID fid = env->GetFieldID(cls, name, "Ljava/lang/String;");
    if (fid) {
        jstring s = env->NewStringUTF(val);
        if (s) {
            env->SetObjectField(obj, fid, s);
            env->DeleteLocalRef(s);
        }
    }
    clear_exc(env);
    env->DeleteLocalRef(cls);
}

void fill_virtual_status(JNIEnv* env, jobject status_obj, int hand_idx) {
    if (!status_obj) return;
    set_int_field(env, status_obj, "online", 1);
    jclass cls = env->GetObjectClass(status_obj);
    if (!cls) { clear_exc(env); return; }
    jfieldID fid = env->GetFieldID(cls, "info", "Lcom/bytedance/pico/hwapi/controller/cmodel/SPI_EVENT_CONNECT_T;");
    if (fid) {
        jobject info = env->GetObjectField(status_obj, fid);
        if (info) {
            set_int_field(env, info, "controller", hand_idx == 0 ? 1 : 2);
            set_str_field(env, info, "software_ver", "Index");
            set_str_field(env, info, "hardware_ver", "Knuckles");
            set_str_field(env, info, "sn", hand_idx == 0 ? "VINDEX-L01" : "VINDEX-R01");
            env->DeleteLocalRef(info);
        }
    }
    clear_exc(env);
    env->DeleteLocalRef(cls);
}

// ---- ShadowHook Proxies for libcontroller_service.so ----

jint proxy_nativeGetControllerStatus(JNIEnv* env, jobject thiz, jobject left_obj, jobject right_obj) {
    jint ret = g_orig_getStatus ? g_orig_getStatus(env, thiz, left_obj, right_obj) : -1;
    PibLiveState st {};
    bool fresh = read_live(&st);
    bool any_overridden = false;
    if (is_hand_virtual(st, fresh, 0) && left_obj) {
        fill_virtual_status(env, left_obj, 0);
        any_overridden = true;
    }
    if (is_hand_virtual(st, fresh, 1) && right_obj) {
        fill_virtual_status(env, right_obj, 1);
        any_overridden = true;
    }
    return any_overridden ? 0 : ret;
}

jint proxy_nativeGetControllerKeyData(JNIEnv* env, jobject thiz, jint hand, jobject data_obj) {
    jint ret = g_orig_getKeyData ? g_orig_getKeyData(env, thiz, hand, data_obj) : -1;
    int hand_idx = (hand == 1) ? 0 : (hand == 2) ? 1 : -1;
    PibLiveState st {};
    bool fresh = read_live(&st);
    if (hand_idx >= 0 && is_hand_virtual(st, fresh, hand_idx) && data_obj) {
        int lvl = static_cast<int>(st.battery_level[hand_idx]);
        if (lvl < 1) lvl = 1;
        if (lvl > 5) lvl = 5;
        set_int_field(env, data_obj, "hand", hand);
        set_int_field(env, data_obj, "battery_volume", lvl);
        set_int_field(env, data_obj, "charging_flag", st.charging[hand_idx] ? 1 : 0);
        return 0;
    }
    return ret;
}

jint proxy_nativeGetControllerBondingState(JNIEnv* env, jobject thiz, jint hand, jobject bond_obj) {
    jint ret = g_orig_getBond ? g_orig_getBond(env, thiz, hand, bond_obj) : -1;
    int hand_idx = (hand == 1) ? 0 : (hand == 2) ? 1 : -1;
    PibLiveState st {};
    bool fresh = read_live(&st);
    if (hand_idx >= 0 && is_hand_virtual(st, fresh, hand_idx) && bond_obj) {
        set_int_field(env, bond_obj, "type", hand);
        set_int_field(env, bond_obj, "state", 1); // 1 = paired/bound
        return 0;
    }
    return ret;
}

jint proxy_nativeSetConnectionCallback(JNIEnv* env, jobject thiz, jobject cb_obj) {
    jint ret = g_orig_setConnCb ? g_orig_setConnCb(env, thiz, cb_obj) : -1;
    std::lock_guard<std::mutex> lk(g_cb_mtx);
    if (g_conn_cb_global) {
        env->DeleteGlobalRef(g_conn_cb_global);
        g_conn_cb_global = nullptr;
    }
    if (cb_obj) {
        g_conn_cb_global = env->NewGlobalRef(cb_obj);
        LOGI("captured CONTROLLER_CONNECTION_CALLBACK_T global ref");
    }
    return ret;
}

// ---- JNI bridge exposed to org.pib.SettingsUiHelper ----
// out[0] = left_virtual_active  (0/1)
// out[1] = right_virtual_active (0/1)
// out[2] = left_battery_pct     (0..100)
// out[3] = right_battery_pct    (0..100)
// out[4] = left_charging        (0/1)
// out[5] = right_charging       (0/1)
// out[6] = left_phys_connected  (0/1)
// out[7] = right_phys_connected (0/1)
jboolean jni_nativeReadLiveState(JNIEnv* env, jclass /*cls*/, jintArray out_arr) {
    if (!out_arr || env->GetArrayLength(out_arr) < 8) return JNI_FALSE;
    PibLiveState st {};
    bool fresh = read_live(&st);
    jint vals[8] = {
        is_hand_virtual(st, fresh, 0) ? 1 : 0,
        is_hand_virtual(st, fresh, 1) ? 1 : 0,
        fresh ? static_cast<jint>(st.battery_pct[0]) : 0,
        fresh ? static_cast<jint>(st.battery_pct[1]) : 0,
        fresh ? static_cast<jint>(st.charging[0]) : 0,
        fresh ? static_cast<jint>(st.charging[1]) : 0,
        fresh ? static_cast<jint>(st.phys_connected[0]) : 0,
        fresh ? static_cast<jint>(st.phys_connected[1]) : 0,
    };
    env->SetIntArrayRegion(out_arr, 0, 8, vals);
    return fresh ? JNI_TRUE : JNI_FALSE;
}

void* xdl_find(void* h, const char* sym) {
    if (!h || !sym) return nullptr;
    void* p = xdl_sym(h, sym, nullptr);
    if (!p) p = xdl_dsym(h, sym, nullptr);
    return p;
}

bool install_hook(void* h, const char* sym, void* proxy, void** orig_out) {
    void* addr = xdl_find(h, sym);
    if (!addr) {
        LOGW("symbol missing: %s", sym);
        return false;
    }
    void* stub = shadowhook_hook_func_addr(addr, proxy, orig_out);
    if (!stub) {
        LOGE("hook %s failed errno=%d", sym, shadowhook_get_errno());
        return false;
    }
    LOGI("hooked %s @ %p", sym, addr);
    return true;
}

bool try_hook_controller_service(bool* sh_inited) {
    void* h = xdl_open("libcontroller_service.so", XDL_DEFAULT);
    if (!h) return false;
    if (!*sh_inited) {
        if (shadowhook_init(SHADOWHOOK_MODE_UNIQUE, false) != 0) {
            LOGE("shadowhook_init failed errno=%d", shadowhook_get_errno());
            xdl_close(h);
            return false;
        }
        *sh_inited = true;
    }
    bool ok = true;
    ok &= install_hook(h,
        "Java_com_bytedance_pico_hwapi_controller_ControllerServiceInterface_nativeGetControllerStatus",
        reinterpret_cast<void*>(proxy_nativeGetControllerStatus),
        reinterpret_cast<void**>(&g_orig_getStatus));
    ok &= install_hook(h,
        "Java_com_bytedance_pico_hwapi_controller_ControllerServiceInterface_nativeGetControllerKeyData",
        reinterpret_cast<void*>(proxy_nativeGetControllerKeyData),
        reinterpret_cast<void**>(&g_orig_getKeyData));
    ok &= install_hook(h,
        "Java_com_bytedance_pico_hwapi_controller_ControllerServiceInterface_nativeGetControllerBondingState",
        reinterpret_cast<void*>(proxy_nativeGetControllerBondingState),
        reinterpret_cast<void**>(&g_orig_getBond));
    install_hook(h,
        "Java_com_bytedance_pico_hwapi_controller_ControllerServiceInterface_nativeSetConnectionCallback",
        reinterpret_cast<void*>(proxy_nativeSetConnectionCallback),
        reinterpret_cast<void**>(&g_orig_setConnCb));
    g_sym_conn_cb_slot = reinterpret_cast<jobject*>(
        xdl_find(h, "_ZN13hwapi_wrapper25controller_service_client22jobjConnectionCallbackE"));
    xdl_close(h);
    LOGI("libcontroller_service.so hooks ready (ok=%d, cb_slot=%p)", ok ? 1 : 0, g_sym_conn_cb_slot);
    return ok;
}

bool install_java_ui_helper(JNIEnv* env) {
    if (!env) return false;
    // Read DEX bytes into persistent memory for InMemoryDexClassLoader
    int fd = open(g_dex_path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) {
        LOGW("dex helper missing at %s (errno=%d); skipping UI icon override", g_dex_path, errno);
        return false;
    }
    struct stat st {};
    if (fstat(fd, &st) != 0 || st.st_size <= 0 || st.st_size > 2 * 1024 * 1024) {
        close(fd);
        return false;
    }
    g_dex_bytes.resize(static_cast<size_t>(st.st_size));
    size_t got = 0;
    while (got < g_dex_bytes.size()) {
        ssize_t n = read(fd, g_dex_bytes.data() + got, g_dex_bytes.size() - got);
        if (n <= 0) break;
        got += static_cast<size_t>(n);
    }
    close(fd);
    if (got != g_dex_bytes.size()) return false;

    // Wait up to 15s for ActivityThread.currentApplication()
    jclass at_cls = env->FindClass("android/app/ActivityThread");
    if (!at_cls) { clear_exc(env); return false; }
    jmethodID cur_app_mid = env->GetStaticMethodID(at_cls, "currentApplication", "()Landroid/app/Application;");
    if (!cur_app_mid) { clear_exc(env); env->DeleteLocalRef(at_cls); return false; }

    jobject app = nullptr;
    for (int i = 0; i < 150; ++i) {
        app = env->CallStaticObjectMethod(at_cls, cur_app_mid);
        clear_exc(env);
        if (app) break;
        usleep(100 * 1000);
    }
    env->DeleteLocalRef(at_cls);
    if (!app) {
        LOGW("currentApplication() still null; skipping UI icon helper");
        return false;
    }

    jclass obj_cls = env->GetObjectClass(app);
    jmethodID get_cl_mid = env->GetMethodID(obj_cls, "getClassLoader", "()Ljava/lang/ClassLoader;");
    jobject app_cl = env->CallObjectMethod(app, get_cl_mid);
    env->DeleteLocalRef(obj_cls);
    clear_exc(env);
    if (!app_cl) {
        env->DeleteLocalRef(app);
        return false;
    }

    jclass cl_cls = env->FindClass("java/lang/ClassLoader");
    jmethodID load_mid = env->GetMethodID(cl_cls, "loadClass", "(Ljava/lang/String;)Ljava/lang/Class;");

    // Cache app-classloader SPI_EVENT_CONNECT_T globally so worker_thread (BootClassLoader) can instantiate it!
    {
        jstring spi_name = env->NewStringUTF("com.bytedance.pico.hwapi.controller.cmodel.SPI_EVENT_CONNECT_T");
        auto spi_cls = static_cast<jclass>(env->CallObjectMethod(app_cl, load_mid, spi_name));
        clear_exc(env);
        env->DeleteLocalRef(spi_name);
        if (spi_cls) {
            std::lock_guard<std::mutex> lk(g_cb_mtx);
            g_spi_connect_cls = static_cast<jclass>(env->NewGlobalRef(spi_cls));
            env->DeleteLocalRef(spi_cls);
        }
    }

    jobject bb = env->NewDirectByteBuffer(g_dex_bytes.data(), static_cast<jlong>(g_dex_bytes.size()));
    jclass im_cls = env->FindClass("dalvik/system/InMemoryDexClassLoader");
    jmethodID im_ctor = im_cls ? env->GetMethodID(im_cls, "<init>", "(Ljava/nio/ByteBuffer;Ljava/lang/ClassLoader;)V") : nullptr;
    jobject dex_cl = (bb && im_ctor) ? env->NewObject(im_cls, im_ctor, bb, app_cl) : nullptr;
    clear_exc(env);
    if (bb) env->DeleteLocalRef(bb);
    if (im_cls) env->DeleteLocalRef(im_cls);
    env->DeleteLocalRef(app_cl);
    if (!dex_cl) {
        LOGE("InMemoryDexClassLoader creation failed");
        env->DeleteLocalRef(cl_cls);
        env->DeleteLocalRef(app);
        return false;
    }

    jstring helper_name = env->NewStringUTF("org.pib.SettingsUiHelper");
    auto helper_cls = static_cast<jclass>(env->CallObjectMethod(dex_cl, load_mid, helper_name));
    clear_exc(env);
    env->DeleteLocalRef(helper_name);
    env->DeleteLocalRef(cl_cls);
    env->DeleteLocalRef(dex_cl);
    if (!helper_cls) {
        LOGE("loadClass(org.pib.SettingsUiHelper) failed");
        env->DeleteLocalRef(app);
        return false;
    }

    JNINativeMethod nm {
        "nativeReadLiveState",
        "([I)Z",
        reinterpret_cast<void*>(jni_nativeReadLiveState),
    };
    if (env->RegisterNatives(helper_cls, &nm, 1) != 0) {
        clear_exc(env);
        LOGE("RegisterNatives(SettingsUiHelper) failed");
        env->DeleteLocalRef(helper_cls);
        env->DeleteLocalRef(app);
        return false;
    }

    jmethodID install_mid = env->GetStaticMethodID(helper_cls, "install", "(Landroid/app/Application;Ljava/lang/String;)V");
    if (install_mid) {
        jstring dir_j = env->NewStringUTF(g_icon_dir);
        env->CallStaticVoidMethod(helper_cls, install_mid, app, dir_j);
        clear_exc(env);
        env->DeleteLocalRef(dir_j);
        LOGI("org.pib.SettingsUiHelper installed (icons=%s)", g_icon_dir);
    }

    env->DeleteLocalRef(helper_cls);
    env->DeleteLocalRef(app);
    return true;
}

void push_connection_callback(JNIEnv* env, int hand_idx, bool connected) {
    jobject cb = nullptr;
    jclass ev_cls = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_cb_mtx);
        if (g_conn_cb_global) {
            cb = env->NewLocalRef(g_conn_cb_global);
        } else if (g_sym_conn_cb_slot && *g_sym_conn_cb_slot) {
            cb = env->NewLocalRef(*g_sym_conn_cb_slot);
        }
        if (g_spi_connect_cls) {
            ev_cls = static_cast<jclass>(env->NewLocalRef(g_spi_connect_cls));
        }
    }
    if (!cb) {
        if (ev_cls) env->DeleteLocalRef(ev_cls);
        return;
    }

    jclass cb_cls = env->GetObjectClass(cb);
    if (cb_cls) {
        if (connected) {
            jmethodID ev_ctor = ev_cls ? env->GetMethodID(ev_cls, "<init>", "()V") : nullptr;
            jobject ev = ev_ctor ? env->NewObject(ev_cls, ev_ctor) : nullptr;
            if (ev) {
                set_int_field(env, ev, "controller", hand_idx == 0 ? 1 : 2);
                set_str_field(env, ev, "software_ver", "Index");
                set_str_field(env, ev, "hardware_ver", "Knuckles");
                set_str_field(env, ev, "sn", hand_idx == 0 ? "VINDEX-L01" : "VINDEX-R01");
                jmethodID mid = env->GetMethodID(cb_cls, "onConnect",
                    "(Lcom/bytedance/pico/hwapi/controller/cmodel/SPI_EVENT_CONNECT_T;)V");
                if (mid) env->CallVoidMethod(cb, mid, ev);
                env->DeleteLocalRef(ev);
            }
        } else {
            jmethodID mid = env->GetMethodID(cb_cls, "onDisconnect", "(I)V");
            if (mid) env->CallVoidMethod(cb, mid, hand_idx == 0 ? 1 : 2);
        }
        clear_exc(env);
        env->DeleteLocalRef(cb_cls);
    }
    if (ev_cls) env->DeleteLocalRef(ev_cls);
    env->DeleteLocalRef(cb);
}

void* worker_thread(void*) {
    pthread_setname_np(pthread_self(), "pib-settings");

    char prop[PROP_VALUE_MAX] = {};
    while (__system_property_get("sys.boot_completed", prop) != 1 || prop[0] != '1') {
        usleep(500 * 1000);
    }

    JNIEnv* env = nullptr;
    bool attached = false;
    if (g_jvm && g_jvm->AttachCurrentThread(&env, nullptr) == JNI_OK) {
        attached = true;
        install_java_ui_helper(env);
    } else {
        LOGW("AttachCurrentThread failed; UI helper disabled, native hooks still active");
    }

    bool sh_inited = false;
    bool cs_hooked = false;
    bool prev_virt[2] = {false, false};
    bool prev_phys[2] = {false, false};

    for (;;) {
        if (!cs_hooked) {
            cs_hooked = try_hook_controller_service(&sh_inited);
        }

        PibLiveState st {};
        bool fresh = read_live(&st);
        bool cur_virt[2] = {
            is_hand_virtual(st, fresh, 0),
            is_hand_virtual(st, fresh, 1),
        };
        if (env && cs_hooked) {
            for (int h = 0; h < 2; ++h) {
                const bool phys = fresh && st.phys_connected[h];
                if (cur_virt[h] != prev_virt[h]) {
                    // A switch between two online sources is not a physical
                    // plug/unplug. The Java helper polls ownership for the icon.
                    if (!(cur_virt[h] ? prev_phys[h] : phys)) {
                        push_connection_callback(env, h, cur_virt[h]);
                    }
                    LOGI("virtual Knuckles hand=%d active=%d (bat=%u%% chg=%u)",
                         h, cur_virt[h], (unsigned)st.battery_pct[h], (unsigned)st.charging[h]);
                    prev_virt[h] = cur_virt[h];
                }
                prev_phys[h] = phys;
            }
        }
        usleep(cs_hooked ? (250 * 1000) : (100 * 1000));
    }

    if (attached && g_jvm) g_jvm->DetachCurrentThread();
    return nullptr;
}

} // namespace

extern "C" __attribute__((visibility("default")))
int pib_settings_init(JavaVM* jvm, const char* dex_path, const char* icon_dir) {
    if (g_started.exchange(true)) return 0;
    g_jvm = jvm;
    snprintf(g_dex_path, sizeof(g_dex_path), "%s", (dex_path && dex_path[0]) ? dex_path : kDefaultDexPath);
    snprintf(g_icon_dir, sizeof(g_icon_dir), "%s", (icon_dir && icon_dir[0]) ? icon_dir : kDefaultIconDir);

    pthread_t tid;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    int rc = pthread_create(&tid, &attr, worker_thread, nullptr);
    pthread_attr_destroy(&attr);
    return rc == 0 ? 0 : -1;
}
