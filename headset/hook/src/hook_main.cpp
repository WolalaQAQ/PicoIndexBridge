// PicoIndexBridge - Layer 2 Hook Payload for com.pico.xr.openxr_runtime (PICO OS 5.13.7, ARM64).
//
// Safe boot behavior:
//   - pib_hook_init() returns immediately and spawns a detached background thread.
//   - Worker waits for sys.boot_completed=1 AND libpxrinputmanager.so to be mapped.
//   - Hooks exported input and optional focus notification functions via ShadowHook.
//   - Deliberate native input releases the virtual lease.
//   - Strict 2s lease expiry automatically disconnects virtual controllers if PC stops or Wi-Fi drops.
//   - Reads live HMD SLAM pose from libtrackingclient.pxr.so and streams to PC over authenticated UDP.
//   - Dispatches Home virtual keys via libvirtualinputclient.so (pvrVirtualInputSendkey).
//   - Requests temporary hand-tracking pause from loopback pib_companion (127.0.0.1:29756).

#include <android/log.h>
#include <arpa/inet.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/system_properties.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <mutex>

#include "shadowhook.h"
#include "xdl.h"
#include "pib_protocol.h"
#include "pib_live_state.h"
#include "pib/live_pose.h"
#include "pico_abi.h"
#include "controller_shm.h"
#include "focus_tracker.h"
#include "virtual_state.h"

#define TAG "pib-hook"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)

namespace {

uint64_t now_boottime_ns() {
    struct timespec ts {};
    if (clock_gettime(CLOCK_BOOTTIME, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

uint64_t now_boottime_ms() {
    return now_boottime_ns() / 1000000ull;
}

int64_t now_monotonic_ns() {
    struct timespec ts {};
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return int64_t(ts.tv_sec) * 1000000000ll + ts.tv_nsec;
}

// Match libtrackingclient.pxr.so TrackingUtils::getQtimerNs() (0x3f8dc) exactly:
// ARM64 CNTVCT_EL0 converted to nanoseconds using CNTFRQ_EL0.
int64_t now_qtimer_ns() {
#if defined(__aarch64__)
    static uint64_t s_cntfrq = 0;
    if (s_cntfrq == 0) {
        uint64_t frq = 0;
        asm volatile("mrs %0, cntfrq_el0" : "=r"(frq));
        s_cntfrq = frq ? frq : 19200000ull;
    }
    uint64_t vct = 0;
    asm volatile("mrs %0, cntvct_el0" : "=r"(vct));
    return static_cast<int64_t>((1000000000.0 / static_cast<double>(s_cntfrq)) * static_cast<double>(vct));
#else
    return static_cast<int64_t>(now_boottime_ns());
#endif
}

bool read_diff_home_key_prop() {
    char val[PROP_VALUE_MAX] = {};
    if (__system_property_get("persist.pico.diffhomekey", val) > 0) {
        return strcmp(val, "true") == 0 || strcmp(val, "1") == 0;
    }
    return false;
}

// Configuration & auth key
uint8_t g_key[32] = {};
char g_token_hex[96] = {};
bool g_key_valid = false;
uint16_t g_udp_port = PIB_DEFAULT_HEADSET_PORT;
uint16_t g_companion_port = PIB_COMPANION_PORT;
bool g_suppress_hand_enabled = true;

// Runtime status flags
std::atomic<uint32_t> g_status_flags{0};
std::atomic<bool> g_started{false};

// Virtual state protected by mutex
std::mutex g_state_mtx;
pib::VirtualControllerState g_state;
uint64_t g_phys_user_until_ms = 0; // guarded by g_state_mtx
constexpr uint64_t kPhysicalActivityHoldMs = 350;

unsigned physical_mask_locked() {
    return (g_state.phys_left() ? 1u : 0u) | (g_state.phys_right() ? 2u : 0u);
}

void wake_worker();

void observe_physical_input_locked(const pxrControllerInputData_& raw, uint64_t now_ms) {
    if (!pib::DetectPhysicalUserInput(raw, physical_mask_locked())) return;
    g_phys_user_until_ms = now_ms + kPhysicalActivityHoldMs;
    g_state.YieldToPhysical(now_ms);
    wake_worker();
}

// UDP socket & peer (PC daemon)
int g_udp_fd = -1;
std::mutex g_peer_mtx;
struct sockaddr_in g_pc_peer {};
bool g_pc_peer_known = false;
uint64_t g_pc_last_rx_ms = 0;
std::atomic<uint64_t> g_tx_seq{0};

// Companion loopback socket
int g_companion_fd = -1;
bool g_companion_suppressed = false;
uint64_t g_last_suppress_tx_ms = 0;

// Cross-process shared mmap live state for com.picoxr.xrshell & com.picovr.settings
PibLiveState* g_live_state_map = nullptr;
uint64_t g_last_live_publish_ms = 0;

void init_live_state_mmap() {
    if (g_live_state_map) return;
    mkdir("/data/user_de/0/com.pico.xr.openxr_runtime/pib", 0700);
    int fd = open(PIB_LIVE_STATE_PATH, O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0644);
    if (fd < 0) {
        LOGW("open live_state %s failed errno=%d", PIB_LIVE_STATE_PATH, errno);
        return;
    }
    if (ftruncate(fd, 4096) != 0) {
        LOGW("ftruncate live_state failed errno=%d", errno);
        close(fd);
        return;
    }
    void* p = mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (p == MAP_FAILED) {
        LOGW("mmap live_state failed errno=%d", errno);
        return;
    }
    g_live_state_map = reinterpret_cast<PibLiveState*>(p);
    LOGI("shared live_state mmap ready at %s", PIB_LIVE_STATE_PATH);
}

void publish_live_state(uint64_t now_ms) {
    if (!g_live_state_map) init_live_state_mmap();
    if (!g_live_state_map) return;

    PibLiveState snap{};
    {
        std::lock_guard<std::mutex> lk(g_state_mtx);
        snap = g_state.SnapshotLiveState(now_ms);
    }

    auto* seq_ptr = reinterpret_cast<std::atomic<uint32_t>*>(&g_live_state_map->seq);
    uint32_t s = seq_ptr->load(std::memory_order_relaxed);
    seq_ptr->store((s + 1u) | 1u, std::memory_order_release);
    std::atomic_thread_fence(std::memory_order_release);

    constexpr size_t seq_start = offsetof(PibLiveState, seq);
    constexpr size_t seq_end = offsetof(PibLiveState, active_mask);
    memcpy(g_live_state_map, &snap, seq_start);
    memcpy(reinterpret_cast<char*>(g_live_state_map) + seq_end,
           reinterpret_cast<const char*>(&snap) + seq_end, sizeof(snap) - seq_end);

    std::atomic_thread_fence(std::memory_order_release);
    seq_ptr->store(((s + 1u) | 1u) + 1u, std::memory_order_release);
    g_last_live_publish_ms = now_ms;
}

// Original function pointers from ShadowHook
FnGetPhyControllerConnectState                  g_orig_GetConnectState = nullptr;
FnGetPhyControllerInputData                     g_orig_GetInputData = nullptr;
FnGetPhyControllerTrackingData                  g_orig_GetTrackingData = nullptr;
FnGetPhyControllerTrackingDataGripPose          g_orig_GetGripPose = nullptr;
FnGetPhyControllerMainInputHandle               g_orig_GetMainHandle = nullptr;
FnGetActiveInputDeviceType                      g_orig_GetActiveInput = nullptr;
FnSetPhyControllerVibrate                       g_orig_SetVibrate = nullptr;
FnSetPhyControllerVibrateEvent                  g_orig_SetVibrateEvent = nullptr;
FnRegisterInputDeviceConnectCallback            g_orig_RegConnectCb = nullptr;
FnRegisterHandTrackingInputDeviceChangeCallback g_orig_RegActiveInputCb = nullptr;

// Registered callbacks in libpxrruntime_service.so
std::atomic<FnConnectCallback>     g_connect_cb{nullptr};
std::atomic<FnActiveInputCallback> g_active_input_cb{nullptr};
std::atomic<bool> g_reassert_active_input{false};

// Virtual input client (libvirtualinputclient.so)
std::mutex g_vinput_mtx;
FnPvrVirtualInputSendkey g_vinput_sendkey = nullptr;
void* g_vinput_client = nullptr;

// Tracking client (libtrackingclient.pxr.so) for HMD SLAM pose + controller SHM ring buffer + hand-tracking config
FnGetHeadTrackingData              g_get_head_pose = nullptr;
FnGetControllerTrackingDataBuffer  g_get_ctrl_buf = nullptr;
FnGetHandTrackingEnabled           g_get_hand_tracking_enabled = nullptr;
void* g_tracking_client = nullptr;
uint64_t g_last_ht_query_ms = 0;

// Worker wakeup fd for immediate focus-transition dispatch
std::atomic<int> g_wake_fd{-1};

void wake_worker() {
    const int fd = g_wake_fd.load(std::memory_order_acquire);
    if (fd >= 0) {
        const uint64_t one = 1;
        (void)write(fd, &one, sizeof(one));
    }
}

void refresh_hand_tracking_enabled(uint64_t now_ms, bool force = false) {
    if (!g_tracking_client || !g_get_hand_tracking_enabled) return;
    if (!force && g_last_ht_query_ms != 0 && now_ms - g_last_ht_query_ms < 500ull) return;
    g_last_ht_query_ms = now_ms;
    int enabled = 0;
    const bool ok = g_get_hand_tracking_enabled(g_tracking_client, &enabled) == 0;
    uint32_t prev = g_status_flags.load(std::memory_order_relaxed);
    uint32_t next;
    do {
        next = prev & ~(PIB_STATUS_HAND_TRACKING_KNOWN | PIB_STATUS_HAND_TRACKING_ENABLED);
        if (ok) {
            next |= PIB_STATUS_HAND_TRACKING_KNOWN;
            if (enabled != 0) next |= PIB_STATUS_HAND_TRACKING_ENABLED;
        }
    } while (!g_status_flags.compare_exchange_weak(prev, next, std::memory_order_relaxed));
}

// Shared-memory controller pose ring buffer (mControllerTrackingDataBuffer, type=3 ashmem),
// owned and written exclusively by worker_thread.
void*    g_ctrl_shm_base = nullptr;
size_t   g_ctrl_shm_size = 0;
uint64_t g_last_shm_attach_try_ms = 0;
bool g_tracking_service_publishes = false;
uint64_t g_last_pose_mailbox_try_ms = 0;
bool g_pose_mailbox_ready = false;
uint64_t g_last_frame_rx_ms = 0;
bool     g_shm_hand_published[2] = {false, false};
std::mutex g_pose_writer_mtx;
pib::LivePoseWriter g_live_pose_writer;
uint32_t g_last_pose_active_mask = 0;
uint32_t g_last_pose_phys_mask = 0;
uint64_t g_last_pose_publish_ms = 0;

// ---- Helpers ----

void send_haptic_to_pc(int hand, float amp, float freq_hz, int duration_ms) {
    if (g_udp_fd < 0 || !g_key_valid) return;
    struct sockaddr_in peer {};
    {
        std::lock_guard<std::mutex> lk(g_peer_mtx);
        if (!g_pc_peer_known) return;
        peer = g_pc_peer;
    }
    PibHapticPacket pkt {};
    pkt.hdr.magic = PIB_MAGIC;
    pkt.hdr.version = PIB_VERSION;
    pkt.hdr.type = PIB_MSG_HAPTIC;
    pkt.hdr.payload_len = (uint16_t)(sizeof(pkt) - sizeof(PibHeader));
    pkt.hdr.seq = ++g_tx_seq;
    pkt.hand = (uint8_t)(hand & 1);
    pkt.amplitude = amp < 0.0f ? 0.0f : (amp > 1.0f ? 1.0f : amp);
    pkt.frequency = freq_hz < 0.0f ? 0.0f : freq_hz;
    pkt.duration_ms = duration_ms < 0 ? 0u : (uint32_t)duration_ms;
    pib_sign_packet(&pkt, sizeof(pkt), g_key);
    (void)sendto(g_udp_fd, &pkt, sizeof(pkt), MSG_DONTWAIT,
                 reinterpret_cast<const struct sockaddr*>(&peer), sizeof(peer));
}

void send_companion_cmd(const char* cmd, uint32_t lease_ms) {
    if (g_companion_fd < 0 || !g_token_hex[0]) return;
    char msg[192];
    int len = (lease_ms > 0)
        ? snprintf(msg, sizeof(msg), "%s %s %u\n", cmd, g_token_hex, lease_ms)
        : snprintf(msg, sizeof(msg), "%s %s\n", cmd, g_token_hex);
    if (len <= 0 || len >= (int)sizeof(msg)) return;
    struct sockaddr_in dst {};
    dst.sin_family = AF_INET;
    dst.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    dst.sin_port = htons(g_companion_port);
    (void)sendto(g_companion_fd, msg, (size_t)len, MSG_DONTWAIT,
                 reinterpret_cast<const struct sockaddr*>(&dst), sizeof(dst));
}

void dispatch_transitions(const pib::StateTransitions& tr) {
    FnConnectCallback ccb = g_connect_cb.load(std::memory_order_acquire);
    if (ccb) {
        for (int h = 0; h < 2; ++h) {
            if (tr.connect_changed[h]) {
                pxrConnectStatus st {};
                st.controller_id = h;
                st.status = tr.connect_state[h];
                LOGI("dispatch connect_cb hand=%d status=%d", h, st.status);
                ccb(&st);
            }
        }
    }

    bool announce_controller = tr.active_input_changed;
    if (g_reassert_active_input.exchange(false)) {
        std::lock_guard<std::mutex> lk(g_state_mtx);
        announce_controller |= g_state.IsAnyVirtualActive(now_boottime_ms());
    }
    if (announce_controller) {
        FnActiveInputCallback acb = g_active_input_cb.load(std::memory_order_acquire);
        if (acb) {
            pxrActiveInputDeviceType t = PXR_ACTIVE_INPUT_CONTROLLER;
            LOGI("dispatch active_input_cb type=%d", (int)t);
            acb(&t);
        } else {
            g_reassert_active_input.store(true);
        }
    } else if (tr.active_input_restore) {
        pxrActiveInputDeviceType orig_type = PXR_ACTIVE_INPUT_CONTROLLER;
        if (g_orig_GetActiveInput && g_orig_GetActiveInput(&orig_type) == 0 &&
            orig_type != PXR_ACTIVE_INPUT_CONTROLLER) {
            FnActiveInputCallback acb = g_active_input_cb.load(std::memory_order_acquire);
            if (acb) {
                LOGI("restore active_input_cb type=%d", (int)orig_type);
                acb(&orig_type);
            }
        }
    }

    if (tr.key_event_count > 0) {
        std::lock_guard<std::mutex> lk(g_vinput_mtx);
        if (g_vinput_sendkey && g_vinput_client) {
            for (int i = 0; i < tr.key_event_count; ++i) {
                LOGI("pvrVirtualInputSendkey code=0x%x down=%d",
                     tr.key_events[i].keycode, tr.key_events[i].is_down);
                g_vinput_sendkey(g_vinput_client, tr.key_events[i].keycode, tr.key_events[i].is_down);
            }
        }
    }
}

// ---- Hook Proxies ----

int proxy_GetPhyControllerConnectState(int controller_id) {
    int phys = g_orig_GetConnectState ? g_orig_GetConnectState(controller_id) : 0;
    if (controller_id == 0 || controller_id == 1) {
        uint64_t now = now_boottime_ms();
        std::lock_guard<std::mutex> lk(g_state_mtx);
        bool pl = (controller_id == 0) ? (phys == 1) : g_state.phys_left();
        bool pr = (controller_id == 1) ? (phys == 1) : g_state.phys_right();
        g_state.UpdatePhysicalState(pl, pr);
        if (g_state.IsVirtualHandActive(controller_id, now)) return 1;
        if (g_state.PrefersVirtual(now)) return 0;
    }
    return phys;
}

int proxy_GetPhyControllerInputData(pxrControllerInputData_* out) {
    int rc = g_orig_GetInputData ? g_orig_GetInputData(out) : -1;
    if (out) {
        uint64_t now = now_boottime_ms();
        std::lock_guard<std::mutex> lk(g_state_mtx);
        if (rc == 0) observe_physical_input_locked(*out, now);
        g_state.MergeInputData(out, now);
    }
    return rc;
}

int proxy_GetPhyControllerTrackingData(int hand, int64_t predict_ns, pxrTracking_* out, float* head_sensor) {
    if (out && (hand == 0 || hand == 1)) {
        const uint64_t now_ms = now_boottime_ms();
        std::lock_guard<std::mutex> lk(g_state_mtx);
        // Keep the packet's MONOTONIC receipt timestamp; never retime the pose to predict_ns.
        if (g_state.FillTrackingData(hand, out, now_ms)) {
            return 0;
        }
        if (g_state.IsVirtualHandActive(hand, now_ms)) {
            std::memset(out, 0, sizeof(*out));
            out->local.qw = 1.0f;
            out->global.qw = 1.0f;
            return 0; // Active virtual hand is untracked (status=0); never leak hidden physical pose.
        }
    }
    return g_orig_GetTrackingData ? g_orig_GetTrackingData(hand, predict_ns, out, head_sensor) : -1;
}

int proxy_GetPhyControllerTrackingDataGripPose(int hand, pxrPosef_* in_raw, pxrPosef_* out_grip) {
    if (out_grip && (hand == 0 || hand == 1)) {
        const uint64_t now_ms = now_boottime_ms();
        std::lock_guard<std::mutex> lk(g_state_mtx);
        if (g_state.FillExplicitGripPose(hand, out_grip, now_ms)) {
            return 0;
        }
        if (g_state.IsVirtualHandActive(hand, now_ms) && !g_state.IsVirtualHandTracked(hand, now_ms)) {
            return 5; // Active virtual hand is untracked; never leak hidden physical grip pose.
        }
    }
    return g_orig_GetGripPose ? g_orig_GetGripPose(hand, in_raw, out_grip) : 5;
}

int proxy_GetPhyControllerMainInputHandle(int* out_hand) {
    int rc = g_orig_GetMainHandle ? g_orig_GetMainHandle(out_hand) : 0;
    if (out_hand) {
        uint64_t now = now_boottime_ms();
        std::lock_guard<std::mutex> lk(g_state_mtx);
        if (g_state.PrefersVirtual(now) || physical_mask_locked() == 0) {
            int pref = g_state.PreferredMainHand(now);
            if (pref >= 0) {
                *out_hand = pref;
                return 0;
            }
        }
    }
    return rc;
}

int proxy_GetActiveInputDeviceType(pxrActiveInputDeviceType* out_type) {
    if (out_type) {
        uint64_t now = now_boottime_ms();
        std::lock_guard<std::mutex> lk(g_state_mtx);
        if (g_state.IsAnyVirtualActive(now)) {
            *out_type = PXR_ACTIVE_INPUT_CONTROLLER;
            return 0;
        }
    }
    return g_orig_GetActiveInput ? g_orig_GetActiveInput(out_type) : -1;
}

int proxy_SetPhyControllerVibrate(int hand, float strength, int duration_ms) {
    if (hand == 0 || hand == 1) {
        uint64_t now = now_boottime_ms();
        bool virt = false;
        {
            std::lock_guard<std::mutex> lk(g_state_mtx);
            virt = g_state.IsVirtualHandActive(hand, now);
        }
        if (virt) {
            send_haptic_to_pc(hand, strength, 0.0f, duration_ms);
            return 0;
        }
    }
    return g_orig_SetVibrate ? g_orig_SetVibrate(hand, strength, duration_ms) : 0;
}

int proxy_SetPhyControllerVibrateEvent(int hand, float strength, int duration_ms, int frequency) {
    if (hand == 0 || hand == 1) {
        uint64_t now = now_boottime_ms();
        bool virt = false;
        {
            std::lock_guard<std::mutex> lk(g_state_mtx);
            virt = g_state.IsVirtualHandActive(hand, now);
        }
        if (virt) {
            send_haptic_to_pc(hand, strength, (float)frequency, duration_ms);
            return 0;
        }
    }
    return g_orig_SetVibrateEvent ? g_orig_SetVibrateEvent(hand, strength, duration_ms, frequency) : 0;
}

void trampoline_connect_cb(const pxrConnectStatus* status) {
    if (!status) return;
    FnConnectCallback real_cb = g_connect_cb.load(std::memory_order_acquire);
    if (!real_cb) return;

    const int hand = status->controller_id;
    if (hand == 0 || hand == 1) {
        const uint64_t now = now_boottime_ms();
        bool hide_edge = false;
        {
            std::lock_guard<std::mutex> lk(g_state_mtx);
            const bool was_virtual = g_state.IsVirtualHandActive(hand, now);
            bool pl = (hand == 0) ? (status->status == 1) : g_state.phys_left();
            bool pr = (hand == 1) ? (status->status == 1) : g_state.phys_right();
            g_state.UpdatePhysicalState(pl, pr);
            hide_edge = g_state.PrefersVirtual(now) || g_state.IsVirtualHandActive(hand, now) ||
                        (was_virtual && status->status == 1);
        }
        if (hide_edge) return;
    }
    real_cb(status);
}

void trampoline_active_input_cb(const pxrActiveInputDeviceType* type) {
    if (!type) return;
    FnActiveInputCallback real_cb = g_active_input_cb.load(std::memory_order_acquire);
    if (!real_cb) return;

    const uint64_t now = now_boottime_ms();
    bool virt_any = false;
    {
        std::lock_guard<std::mutex> lk(g_state_mtx);
        virt_any = g_state.IsAnyVirtualActive(now);
    }
    if (virt_any && *type != PXR_ACTIVE_INPUT_CONTROLLER) {
        LOGI("suppressed system active_input_cb type=%d -> forced CONTROLLER(1)", (int)*type);
        pxrActiveInputDeviceType forced = PXR_ACTIVE_INPUT_CONTROLLER;
        real_cb(&forced);
        return;
    }
    real_cb(type);
}

int proxy_RegisterInputDeviceConnectCallback(FnConnectCallback cb) {
    if (cb && cb != trampoline_connect_cb) {
        g_connect_cb.store(cb, std::memory_order_release);
        g_status_flags.fetch_or(PIB_STATUS_CONNECT_CB_FOUND);
        LOGI("captured connect_cb=%p (installed trampoline)", reinterpret_cast<void*>(cb));
        return g_orig_RegConnectCb ? g_orig_RegConnectCb(trampoline_connect_cb) : 0;
    }
    if (!cb) {
        g_connect_cb.store(nullptr, std::memory_order_release);
    }
    return g_orig_RegConnectCb ? g_orig_RegConnectCb(cb) : 0;
}

int proxy_RegisterHandTrackingInputDeviceChangeCallback(FnActiveInputCallback cb) {
    if (cb && cb != trampoline_active_input_cb) {
        g_active_input_cb.store(cb, std::memory_order_release);
        g_status_flags.fetch_or(PIB_STATUS_ACTIVE_CB_FOUND);
        LOGI("captured active_input_cb=%p (installed trampoline)", reinterpret_cast<void*>(cb));
        return g_orig_RegActiveInputCb ? g_orig_RegActiveInputCb(trampoline_active_input_cb) : 0;
    }
    if (!cb) {
        g_active_input_cb.store(nullptr, std::memory_order_release);
    }
    return g_orig_RegActiveInputCb ? g_orig_RegActiveInputCb(cb) : 0;
}

// ---- Runtime Recovery & Initialization ----

void* xdl_find_sym(void* handle, const char* sym) {
    if (!handle || !sym) return nullptr;
    void* addr = xdl_sym(handle, sym, nullptr);
    if (!addr) addr = xdl_dsym(handle, sym, nullptr);
    return addr;
}

bool is_valid_runtime_fn_ptr(const void* fn) {
    if (!fn) return false;
    xdl_info_t xinfo {};
    void* cache = nullptr;
    bool ok = false;
    if (xdl_addr(const_cast<void*>(fn), &xinfo, &cache) != 0 && xinfo.dli_fname) {
        ok = strstr(xinfo.dli_fname, "libpxrruntime") != nullptr ||
             strstr(xinfo.dli_fname, "pxr") != nullptr ||
             strstr(xinfo.dli_fname, "XRRuntime") != nullptr;
    }
    xdl_addr_clean(&cache);
    return ok;
}

void recover_existing_callbacks(void* im_handle) {
    using GetInstFn = void* (*)();
    auto get_inst = reinterpret_cast<GetInstFn>(xdl_find_sym(im_handle, "_ZN18InputDeviceManager11GetInstanceEv"));
    if (!get_inst) {
        LOGW("InputDeviceManager::GetInstance not found");
        return;
    }
    void* idm = get_inst();
    if (!idm) return;

    auto* base = reinterpret_cast<uint8_t*>(idm);
    void* phy = nullptr;
    void* vhand = nullptr;
    memcpy(&phy, base + PXR_IDM_OFF_PHY_CONTROLLER, sizeof(phy));
    memcpy(&vhand, base + PXR_IDM_OFF_VIRTUAL_HAND, sizeof(vhand));

    if (phy) {
        auto* slot = reinterpret_cast<std::atomic<void*>*>(reinterpret_cast<uint8_t*>(phy) + PXR_PHY_OFF_CONNECT_CB);
        void* cb = slot->load(std::memory_order_acquire);
        if (cb != reinterpret_cast<void*>(trampoline_connect_cb) && is_valid_runtime_fn_ptr(cb)) {
            g_connect_cb.store(reinterpret_cast<FnConnectCallback>(cb), std::memory_order_release);
            slot->store(reinterpret_cast<void*>(trampoline_connect_cb), std::memory_order_release);
            g_status_flags.fetch_or(PIB_STATUS_CONNECT_CB_FOUND);
            LOGI("recovered existing connect_cb=%p (installed trampoline in-place)", cb);
        }
    }
    if (vhand) {
        auto* slot = reinterpret_cast<std::atomic<void*>*>(reinterpret_cast<uint8_t*>(vhand) + PXR_VHAND_OFF_ACTIVE_CB);
        void* cb = slot->load(std::memory_order_acquire);
        if (cb != reinterpret_cast<void*>(trampoline_active_input_cb) && is_valid_runtime_fn_ptr(cb)) {
            g_active_input_cb.store(reinterpret_cast<FnActiveInputCallback>(cb), std::memory_order_release);
            slot->store(reinterpret_cast<void*>(trampoline_active_input_cb), std::memory_order_release);
            g_status_flags.fetch_or(PIB_STATUS_ACTIVE_CB_FOUND);
            LOGI("recovered existing active_input_cb=%p (installed trampoline in-place)", cb);
        }
    }
}

void init_virtual_input() {
    FnPvrVirtualInputCreate create_fn = nullptr;
    FnPvrVirtualInputSendkey send_fn = nullptr;
    void* xlib = xdl_open("libvirtualinputclient.so", XDL_DEFAULT);
    if (xlib) {
        create_fn = reinterpret_cast<FnPvrVirtualInputCreate>(xdl_find_sym(xlib, "pvrVirtualInputCreate"));
        send_fn = reinterpret_cast<FnPvrVirtualInputSendkey>(xdl_find_sym(xlib, "pvrVirtualInputSendkey"));
        xdl_close(xlib);
    } else {
        void* lib = dlopen("libvirtualinputclient.so", RTLD_LAZY);
        if (lib) {
            create_fn = reinterpret_cast<FnPvrVirtualInputCreate>(dlsym(lib, "pvrVirtualInputCreate"));
            send_fn = reinterpret_cast<FnPvrVirtualInputSendkey>(dlsym(lib, "pvrVirtualInputSendkey"));
        } else {
            LOGW("open libvirtualinputclient.so failed: %s", dlerror());
        }
    }
    if (create_fn && send_fn) {
        void* client = create_fn();
        if (client) {
            std::lock_guard<std::mutex> lk(g_vinput_mtx);
            g_vinput_client = client;
            g_vinput_sendkey = send_fn;
            g_status_flags.fetch_or(PIB_STATUS_VIRTUAL_INPUT_OK);
            LOGI("libvirtualinputclient ready (client=%p)", client);
        }
    }
}

bool try_attach_controller_shm(uint64_t now_ms) {
    if (g_tracking_service_publishes) return false;
    if (g_ctrl_shm_base) return true;
    if (!g_tracking_client || !g_get_ctrl_buf) return false;
    if (g_last_shm_attach_try_ms != 0 && now_ms - g_last_shm_attach_try_ms < 1000ull) {
        return false;
    }
    g_last_shm_attach_try_ms = now_ms;

    int fd = -1;
    int size = 0;
    int rc = g_get_ctrl_buf(g_tracking_client, &fd, &size);
    if (rc != 0 || fd < 0 || size < (int)sizeof(PibControllerRingHeader)) {
        if (fd >= 0) close(fd);
        LOGW("GetControllerTrackingDataBuffer failed rc=%d fd=%d size=%d", rc, fd, size);
        return false;
    }

    char name[256]{};
    if (ioctl(fd, _IOR(0x77, 2, char[256]), name) == 0 &&
        std::strncmp(name, pib::kPublicControllerAshmemName, sizeof(name)) == 0) {
        close(fd);
        g_tracking_service_publishes = true;
        g_status_flags.fetch_or(PIB_STATUS_CTRL_SHM_OK);
        LOGI("tracking service owns type=3; PIB Runtime writer disabled");
        return false;
    }

    void* map = mmap(nullptr, (size_t)size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    int saved_errno = errno;
    close(fd);
    if (map == MAP_FAILED) {
        LOGE("mmap controller SHM (size=%d) RW failed errno=%d", size, saved_errno);
        return false;
    }
    if (!pib::ValidateControllerRingHeader(map, (size_t)size)) {
        const auto* h = reinterpret_cast<const PibControllerRingHeader*>(map);
        LOGE("controller SHM header invalid ver=%u elem=%u cap=%u off=%u size=%d",
             h->version, h->elem_size, h->capacity, h->data_offset, size);
        munmap(map, (size_t)size);
        return false;
    }

    g_ctrl_shm_base = map;
    g_ctrl_shm_size = (size_t)size;
    g_status_flags.fetch_or(PIB_STATUS_CTRL_SHM_OK);
    const auto* h = reinterpret_cast<const PibControllerRingHeader*>(map);
    LOGI("attached controller SHM ring @ %p (size=%d, ver=%u, elem=%u, cap=%u, widx=%d)",
         map, size, h->version, h->elem_size, h->capacity, h->write_index);
    return true;
}

void publish_controller_poses(uint64_t now_ms) {
    // The getter and connection callback can update the cached mask on different
    // threads. Require both the fresh vendor query and the cached mask to be empty.
    const bool ring_ready = g_ctrl_shm_base || try_attach_controller_shm(now_ms);
    const int left = g_orig_GetConnectState(0);
    const int right = g_orig_GetConnectState(1);
    const unsigned queried_phys = (left == 1 ? 1u : 0u) | (right == 1 ? 2u : 0u);
    std::lock_guard<std::mutex> lk(g_state_mtx);
    PibControllerHand snap[2] {};
    bool virt_active[2] = {false, false};
    g_state.SnapshotVirtualHands(snap, virt_active, now_ms);

    const int64_t qtimer_ns = now_qtimer_ns();
    pib::PibLivePoseShm pose {};
    pose.phys_mask = physical_mask_locked() | queried_phys;
    for (int h = 0; h < 2; ++h) {
        if (!virt_active[h]) continue;
        pose.active_mask |= 1u << h;
        auto& dst = pose.hands[h];
        const auto& src = snap[h];
        std::copy_n(src.pose_q, 4, dst.orientation_xyzw);
        std::copy_n(src.pose_p, 3, dst.position_m);
        std::copy_n(src.lin_vel, 3, dst.linear_velocity_m_s);
        std::copy_n(src.ang_vel, 3, dst.angular_velocity_rad_s);
        dst.tracking_valid = src.tracking_valid;
    }
    if (pose.active_mask) {
        pose.lease_until_boottime_ms = g_state.lease_deadline_ms();
        pose.frame_rx_boottime_ms = g_last_frame_rx_ms;
        pose.sample_boottime_ms = now_ms;
        pose.pose_qtimer_ns = qtimer_ns;
    }
    if (g_tracking_service_publishes) {
        std::lock_guard<std::mutex> plk(g_pose_writer_mtx);
        if (!g_pose_mailbox_ready && (!g_last_pose_mailbox_try_ms ||
                now_ms - g_last_pose_mailbox_try_ms >= 1000)) {
            const bool first = g_last_pose_mailbox_try_ms == 0;
            g_last_pose_mailbox_try_ms = now_ms;
            g_pose_mailbox_ready = g_live_pose_writer.Open();
            if (g_pose_mailbox_ready) LOGI("pose mailbox write map ready: %s", pib::kLivePosePath);
            else if (first) LOGW("pose mailbox unavailable; leaving type=3 to tracking service");
        }
        if (g_pose_mailbox_ready) g_live_pose_writer.Publish(pose);
    }
    g_last_pose_active_mask = pose.active_mask;
    g_last_pose_phys_mask = physical_mask_locked();
    g_last_pose_publish_ms = now_ms;

    if (g_tracking_service_publishes || pose.phys_mask || left != 0 || right != 0) {
        // This is a dual-hand ring. Not even an offline cleanup slot is ours
        // to write when stock is connected or its connection state is unknown.
        g_shm_hand_published[0] = g_shm_hand_published[1] = false;
        return;
    }
    if (!ring_ready) return;

    const uint64_t frame_age_ms = now_ms - g_last_frame_rx_ms;
    bool write_hand[2] = {false, false};
    PibAlgoResult encoded[2] {};
    for (int h = 0; h < 2; ++h) {
        if (virt_active[h]) {
            write_hand[h] = true;
            pib::EncodeControllerAlgoResult(h, snap[h], qtimer_ns, frame_age_ms, &encoded[h]);
        } else if (g_shm_hand_published[h]) {
            // Virtual hand just deactivated -> write one clean offline slot so tracking stops immediately.
            write_hand[h] = true;
            PibControllerHand offline {};
            pib::EncodeControllerAlgoResult(h, offline, qtimer_ns, frame_age_ms, &encoded[h]);
        }
    }

    if (!write_hand[0] && !write_hand[1]) return;

    if (pib::PublishControllerRingSlot(g_ctrl_shm_base, g_ctrl_shm_size, write_hand, encoded)) {
        for (int h = 0; h < 2; ++h) {
            if (write_hand[h]) g_shm_hand_published[h] = virt_active[h];
        }
    }
}

void init_tracking_client() {
    FnTrackingCreateClient create_fn = nullptr;
    FnGetHeadTrackingData head_fn = nullptr;
    FnGetControllerTrackingDataBuffer ctrl_buf_fn = nullptr;
    FnGetHandTrackingEnabled ht_enabled_fn = nullptr;
    void* xlib = xdl_open("libtrackingclient.pxr.so", XDL_DEFAULT);
    if (xlib) {
        create_fn = reinterpret_cast<FnTrackingCreateClient>(xdl_find_sym(xlib, "CreateClient"));
        head_fn = reinterpret_cast<FnGetHeadTrackingData>(xdl_find_sym(xlib, "GetHeadTrackingData"));
        if (!head_fn) {
            head_fn = reinterpret_cast<FnGetHeadTrackingData>(
                xdl_find_sym(xlib, "_ZN3pvr14TrackingClient19getHeadTrackingDataElP7six_dofi"));
        }
        ctrl_buf_fn = reinterpret_cast<FnGetControllerTrackingDataBuffer>(
            xdl_find_sym(xlib, "GetControllerTrackingDataBuffer"));
        ht_enabled_fn = reinterpret_cast<FnGetHandTrackingEnabled>(
            xdl_find_sym(xlib, "GetHandTrackingEnabled"));
        xdl_close(xlib);
    } else {
        void* lib = dlopen("libtrackingclient.pxr.so", RTLD_LAZY);
        if (lib) {
            create_fn = reinterpret_cast<FnTrackingCreateClient>(dlsym(lib, "CreateClient"));
            head_fn = reinterpret_cast<FnGetHeadTrackingData>(dlsym(lib, "GetHeadTrackingData"));
            if (!head_fn) {
                head_fn = reinterpret_cast<FnGetHeadTrackingData>(
                    dlsym(lib, "_ZN3pvr14TrackingClient19getHeadTrackingDataElP7six_dofi"));
            }
            ctrl_buf_fn = reinterpret_cast<FnGetControllerTrackingDataBuffer>(
                dlsym(lib, "GetControllerTrackingDataBuffer"));
            ht_enabled_fn = reinterpret_cast<FnGetHandTrackingEnabled>(
                dlsym(lib, "GetHandTrackingEnabled"));
        } else {
            LOGW("open libtrackingclient.pxr.so failed: %s", dlerror());
        }
    }
    if (create_fn && head_fn) {
        void* client = create_fn();
        if (client) {
            g_tracking_client = client;
            g_get_head_pose = head_fn;
            g_get_ctrl_buf = ctrl_buf_fn;
            g_get_hand_tracking_enabled = ht_enabled_fn;
            g_status_flags.fetch_or(PIB_STATUS_TRACKING_OK);
            const uint64_t now_ms = now_boottime_ms();
            refresh_hand_tracking_enabled(now_ms, true);
            LOGI("libtrackingclient ready (client=%p, GetHeadTrackingData=%p, GetControllerTrackingDataBuffer=%p, GetHandTrackingEnabled=%p, status=0x%x)",
                 client, reinterpret_cast<void*>(head_fn), reinterpret_cast<void*>(ctrl_buf_fn),
                 reinterpret_cast<void*>(ht_enabled_fn), g_status_flags.load(std::memory_order_relaxed));
            try_attach_controller_shm(now_ms);
        }
    }
}

bool read_hmd_pose(float out_q[4], float out_p[3]) {
    if (!g_tracking_client || !g_get_head_pose) return false;
    PibSixDof sd {};
    int rc = g_get_head_pose(g_tracking_client, 0, &sd, 0);
    // PICO OS 5.13.7 sets PoseErrorType bit 0x200 even during valid 6DoF (type=1, confidence=1, reloc=1);
    // official TrackingManager::Head::getTrackingConfidence() only gates on rc == 0 && confidence != 0.
    if (rc != 0 || sd.confidence == 0) return false;
    double norm2 = sd.rw * sd.rw + sd.rx * sd.rx + sd.ry * sd.ry + sd.rz * sd.rz;
    if (!std::isfinite(norm2) || norm2 < 0.5 || norm2 > 1.5) return false;
    double inv = 1.0 / std::sqrt(norm2);
    out_q[0] = (float)(sd.rx * inv);
    out_q[1] = (float)(sd.ry * inv);
    out_q[2] = (float)(sd.rz * inv);
    out_q[3] = (float)(sd.rw * inv);
    // PibSixDof position is ALREADY in meters (+Y up, PICO recenter space).
    out_p[0] = (float)sd.x;
    out_p[1] = (float)sd.y;
    out_p[2] = (float)sd.z;
    return std::isfinite(out_p[0]) && std::isfinite(out_p[1]) && std::isfinite(out_p[2]);
}

bool install_hook(void* im_handle, const char* sym, void* proxy, void** orig_out) {
    void* addr = xdl_find_sym(im_handle, sym);
    if (!addr) {
        LOGW("xdl_sym(%s) missing", sym);
        return false;
    }
    void* stub = shadowhook_hook_func_addr(addr, proxy, orig_out);
    if (!stub) {
        LOGE("shadowhook_hook_func_addr(%s) failed errno=%d (%s)",
             sym, shadowhook_get_errno(), shadowhook_to_errmsg(shadowhook_get_errno()));
        return false;
    }
    LOGI("hooked %s @ %p (orig=%p)", sym, addr, *orig_out);
    return true;
}

pib::SystemFocusTracker g_focus_tracker;
std::mutex g_focus_mutex;
using SendMessageFn = void (*)(const char*, int, const char*, int, const char*);
SendMessageFn g_orig_send_message = nullptr;

// 5.13.7: runtime +0x69a80 passes the focus owner in x2 and its state in w3.
void proxy_send_message(const char* action, int code, const char* value1, int state, const char* value3) {
    bool focus_changed = false;
    bool entering_system_ui = false;
    {
        // Canonical lock order: g_focus_mutex -> g_state_mtx -> g_pose_writer_mtx.
        std::lock_guard<std::mutex> lock(g_focus_mutex);
        const bool was_system_ui = g_focus_tracker.system_ui_focused();
        if (g_focus_tracker.ObserveAppStateChange(action, value1, state)) {
            focus_changed = true;
            const bool focus_known = g_focus_tracker.focus_known();
            const bool system_ui = g_focus_tracker.system_ui_focused();
            entering_system_ui = !was_system_ui && system_ui;
            const bool leaving_system_ui = was_system_ui && !system_ui;
            LOGI("XR focus: owner=%s system_ui=%d", focus_known ?
                 g_focus_tracker.focused_pkg() : "(unknown)", system_ui ? 1 : 0);

            std::lock_guard<std::mutex> lk(g_state_mtx);
            g_state.SetFocusState(focus_known, system_ui);
            if (leaving_system_ui && !g_state.IsAnyVirtualActive(now_boottime_ms())) {
                std::lock_guard<std::mutex> plk(g_pose_writer_mtx);
                if (g_pose_mailbox_ready) {
                    pib::PibLivePoseShm empty{};
                    g_live_pose_writer.Publish(empty);
                }
            }
        }
    }
    if (focus_changed) {
        if (entering_system_ui) g_reassert_active_input.store(true);
        wake_worker();
    }
    g_orig_send_message(action, code, value1, state, value3);
}

void send_hmd_pose_to_pc(const struct sockaddr_in& peer, uint64_t now_ms) {
    if (g_udp_fd < 0 || !g_key_valid) return;
    PibHmdPosePacket pkt {};
    pkt.hdr.magic = PIB_MAGIC;
    pkt.hdr.version = PIB_VERSION;
    pkt.hdr.type = PIB_MSG_HMD_POSE;
    pkt.hdr.payload_len = (uint16_t)(sizeof(pkt) - sizeof(PibHeader));
    pkt.hdr.seq = ++g_tx_seq;
    pkt.headset_time_ns = now_boottime_ns();

    float q[4] = {0, 0, 0, 1};
    float p[3] = {0, 0, 0};
    bool valid = read_hmd_pose(q, p);
    pkt.hmd_valid = valid ? 1 : 0;
    memcpy(pkt.hmd_q, q, sizeof(q));
    memcpy(pkt.hmd_p, p, sizeof(p));

    bool pl = g_orig_GetConnectState ? (g_orig_GetConnectState(0) == 1) : false;
    bool pr = g_orig_GetConnectState ? (g_orig_GetConnectState(1) == 1) : false;
    pkt.status_flags = g_status_flags.load(std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lock(g_focus_mutex);
        pkt.status_flags |= g_focus_tracker.StatusFlags();
    }
    bool poll_physical;
    {
        std::lock_guard<std::mutex> lk(g_state_mtx);
        g_state.UpdatePhysicalState(pl, pr);
        poll_physical = (pl || pr) && g_state.IsAnyVirtualActive(now_ms);
    }
    // The foreground client may stop polling the physical getter while virtual
    // controllers are selected. Sample the stock cache without merging inputs.
    pxrControllerInputData_ raw{};
    const bool sampled = poll_physical && g_orig_GetInputData && g_orig_GetInputData(&raw) == 0;
    {
        std::lock_guard<std::mutex> lk(g_state_mtx);
        if (sampled) observe_physical_input_locked(raw, now_ms);
        pkt.phys_left_connected = pl ? 1 : 0;
        pkt.phys_right_connected = pr ? 1 : 0;
        pkt.virtual_active = g_state.IsAnyVirtualActive(now_ms) ? 1 : 0;
        if ((pl || pr) && now_ms < g_phys_user_until_ms) {
            pkt.status_flags |= PIB_STATUS_PHYS_USER_ACTIVE;
        }
    }
    pib_sign_packet(&pkt, sizeof(pkt), g_key);
    (void)sendto(g_udp_fd, &pkt, sizeof(pkt), MSG_DONTWAIT,
                 reinterpret_cast<const struct sockaddr*>(&peer), sizeof(peer));
}

void* worker_thread(void*) {
    pthread_setname_np(pthread_self(), "pib-worker");

    // Boot Gate: wait for sys.boot_completed=1 before touching any runtime symbols.
    char prop[PROP_VALUE_MAX] = {};
    while (__system_property_get("sys.boot_completed", prop) != 1 || prop[0] != '1') {
        usleep(500 * 1000);
    }
    LOGI("sys.boot_completed=1; waiting for libpxrinputmanager.so");

    // Wait for libpxrinputmanager.so (loaded from XRRuntime.apk in app classloader namespace) via xDL.
    void* im = nullptr;
    for (int tries = 0; tries < 240 && !im; ++tries) {
        im = xdl_open("libpxrinputmanager.so", XDL_DEFAULT);
        if (!im) usleep(250 * 1000);
    }
    if (!im) {
        LOGE("libpxrinputmanager.so never loaded; aborting hook init");
        return nullptr;
    }

    int sh_rc = shadowhook_init(SHADOWHOOK_MODE_UNIQUE, false);
    if (sh_rc != 0) {
        LOGE("shadowhook_init failed rc=%d errno=%d", sh_rc, shadowhook_get_init_errno());
        xdl_close(im);
        return nullptr;
    }

    bool ok = true;
    ok &= install_hook(im, "GetPhyControllerConnectState",
                       reinterpret_cast<void*>(proxy_GetPhyControllerConnectState),
                       reinterpret_cast<void**>(&g_orig_GetConnectState));
    ok &= install_hook(im, "GetPhyControllerInputData",
                       reinterpret_cast<void*>(proxy_GetPhyControllerInputData),
                       reinterpret_cast<void**>(&g_orig_GetInputData));
    ok &= install_hook(im, "GetPhyControllerTrackingData",
                       reinterpret_cast<void*>(proxy_GetPhyControllerTrackingData),
                       reinterpret_cast<void**>(&g_orig_GetTrackingData));
    install_hook(im, "GetPhyControllerTrackingDataGripPose",
                 reinterpret_cast<void*>(proxy_GetPhyControllerTrackingDataGripPose),
                 reinterpret_cast<void**>(&g_orig_GetGripPose));
    install_hook(im, "GetPhyControllerMainInputHandle",
                 reinterpret_cast<void*>(proxy_GetPhyControllerMainInputHandle),
                 reinterpret_cast<void**>(&g_orig_GetMainHandle));
    install_hook(im, "GetActiveInputDeviceType",
                 reinterpret_cast<void*>(proxy_GetActiveInputDeviceType),
                 reinterpret_cast<void**>(&g_orig_GetActiveInput));
    install_hook(im, "SetPhyControllerVibrate",
                 reinterpret_cast<void*>(proxy_SetPhyControllerVibrate),
                 reinterpret_cast<void**>(&g_orig_SetVibrate));
    install_hook(im, "SetPhyControllerVibrateEvent",
                 reinterpret_cast<void*>(proxy_SetPhyControllerVibrateEvent),
                 reinterpret_cast<void**>(&g_orig_SetVibrateEvent));
    install_hook(im, "RegisterInputDeviceConnectCallback",
                 reinterpret_cast<void*>(proxy_RegisterInputDeviceConnectCallback),
                 reinterpret_cast<void**>(&g_orig_RegConnectCb));
    install_hook(im, "RegisterHandTrackingInputDeviceChangeCallback",
                 reinterpret_cast<void*>(proxy_RegisterHandTrackingInputDeviceChangeCallback),
                 reinterpret_cast<void**>(&g_orig_RegActiveInputCb));

    if (!ok) {
        LOGE("core hooks failed; remaining passive");
        xdl_close(im);
        return nullptr;
    }
    g_status_flags.fetch_or(PIB_STATUS_HOOK_READY | PIB_STATUS_CAP_HOME_KEY);
    void* notification = xdl_open("libpxrnotification.pxr.so", XDL_DEFAULT);
    if (!notification || !install_hook(notification, "sendMessage", reinterpret_cast<void*>(proxy_send_message),
                                       reinterpret_cast<void**>(&g_orig_send_message))) {
        LOGW("XR focus notifications unavailable; continuing with manual shortcuts");
    }
    if (notification) xdl_close(notification);

    recover_existing_callbacks(im);
    xdl_close(im);
    init_virtual_input();
    init_tracking_client();
    publish_live_state(now_boottime_ms());
    // Open UDP sockets
    g_udp_fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (g_udp_fd < 0) {
        LOGE("socket UDP failed errno=%d", errno);
        return nullptr;
    }
    int one = 1;
    setsockopt(g_udp_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in bind_addr {};
    bind_addr.sin_family = AF_INET;
    bind_addr.sin_addr.s_addr = htonl(INADDR_ANY);
    bind_addr.sin_port = htons(g_udp_port);
    if (bind(g_udp_fd, reinterpret_cast<const struct sockaddr*>(&bind_addr), sizeof(bind_addr)) != 0) {
        LOGE("bind UDP :%u failed errno=%d", (unsigned)g_udp_port, errno);
        close(g_udp_fd);
        g_udp_fd = -1;
        return nullptr;
    }

    g_companion_fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    g_wake_fd.store(eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC), std::memory_order_release);
    LOGI("PicoIndexBridge hook ready on UDP :%u (status=0x%x)",
         (unsigned)g_udp_port, g_status_flags.load());

    bool diff_home = read_diff_home_key_prop();
    constexpr uint64_t kHmdPeriodNs = 1'000'000'000 / 90;
    uint64_t next_hmd_tx_ns = 0;

    for (;;) {
        uint64_t now = now_boottime_ms();
        bool peer_recent = false;
        struct sockaddr_in peer_copy {};
        {
            std::lock_guard<std::mutex> lk(g_peer_mtx);
            if (g_pc_peer_known && now - g_pc_last_rx_ms < 5000ull) {
                peer_recent = true;
                peer_copy = g_pc_peer;
            }
        }

        struct pollfd pfds[2] {};
        pfds[0].fd = g_udp_fd;
        pfds[0].events = POLLIN;
        nfds_t nfds = 1;
        const int wake_fd = g_wake_fd.load(std::memory_order_relaxed);
        if (wake_fd >= 0) {
            pfds[1].fd = wake_fd;
            pfds[1].events = POLLIN;
            nfds = 2;
        }
        uint64_t wait_ns = peer_recent ? 10'000'000 : 50'000'000;
        if (peer_recent) {
            const uint64_t before_poll = now_boottime_ns();
            wait_ns = std::min(wait_ns, next_hmd_tx_ns - std::min(before_poll, next_hmd_tx_ns));
        }
        const timespec timeout{0, static_cast<long>(wait_ns)};
        int rc = ppoll(pfds, nfds, &timeout, nullptr);
        now = now_boottime_ms();

        if (rc > 0 && nfds == 2 && (pfds[1].revents & POLLIN)) {
            uint64_t drained = 0;
            while (read(wake_fd, &drained, sizeof(drained)) > 0) {}
        }

        bool got_ctrl_frame = false;
        if (rc > 0 && (pfds[0].revents & POLLIN)) {
            uint8_t buf[1024];
            for (int burst = 0; burst < 16; ++burst) {
                struct sockaddr_in sender {};
                socklen_t slen = sizeof(sender);
                ssize_t n = recvfrom(g_udp_fd, buf, sizeof(buf), 0,
                                     reinterpret_cast<struct sockaddr*>(&sender), &slen);
                if (n <= 0) break;
                if (!g_key_valid || !pib_verify_packet(buf, (size_t)n, g_key)) continue;

                PibHeader hdr {};
                memcpy(&hdr, buf, sizeof(hdr));
                {
                    std::lock_guard<std::mutex> lk(g_peer_mtx);
                    g_pc_peer = sender;
                    g_pc_peer_known = true;
                    g_pc_last_rx_ms = now;
                    peer_copy = sender;
                    peer_recent = true;
                }

                if (hdr.type == PIB_MSG_DISCOVER && (size_t)n == sizeof(PibDiscoverPacket)) {
                    refresh_hand_tracking_enabled(now, true);
                    next_hmd_tx_ns = now_boottime_ns() + kHmdPeriodNs;
                    send_hmd_pose_to_pc(sender, now);
                } else if (hdr.type == PIB_MSG_CONTROLLER_FRAME && (size_t)n == sizeof(PibControllerFramePacket)) {
                    const uint64_t recv_boot_ms = now_boottime_ms();
                    const int64_t recv_mono_ns = now_monotonic_ns();
                    PibControllerFramePacket frame {};
                    memcpy(&frame, buf, sizeof(frame));
                    bool pl = g_orig_GetConnectState ? (g_orig_GetConnectState(0) == 1) : false;
                    bool pr = g_orig_GetConnectState ? (g_orig_GetConnectState(1) == 1) : false;
                    pib::StateTransitions tr {};
                    {
                        std::lock_guard<std::mutex> lk(g_state_mtx);
                        g_state.UpdatePhysicalState(pl, pr);
                        if ((pl || pr) && recv_boot_ms < g_phys_user_until_ms) {
                            frame.flags &= ~(PIB_FLAG_ACTIVE | PIB_FLAG_HOME_KEY | PIB_FLAG_SUPPRESS_HAND);
                        }
                        tr = g_state.ApplyFrame(frame, recv_boot_ms, recv_mono_ns, diff_home);
                    }
                    dispatch_transitions(tr);
                    if (tr.frame_applied) {
                        g_last_frame_rx_ms = recv_boot_ms;
                        got_ctrl_frame = true;
                    }
                }
            }
        }

        now = now_boottime_ms();
        // Enforce 2s lease expiry fail-safe even when no packets arrive
        pib::StateTransitions tick_tr {};
        bool want_suppress = false;
        unsigned active_mask = 0;
        unsigned phys_mask = 0;
        {
            std::lock_guard<std::mutex> lk(g_state_mtx);
            tick_tr = g_state.Tick(now, diff_home);
            want_suppress = g_suppress_hand_enabled && g_state.ShouldSuppressHandTracking(now);
            active_mask = (g_state.IsVirtualHandActive(0, now) ? 1u : 0u) |
                          (g_state.IsVirtualHandActive(1, now) ? 2u : 0u);
            phys_mask = physical_mask_locked();
        }
        dispatch_transitions(tick_tr);

        const bool route_changed = active_mask != g_last_pose_active_mask ||
                                   phys_mask != g_last_pose_phys_mask;
        const bool refresh_held = active_mask &&
            now - g_last_frame_rx_ms >= pib::kControllerShmMotionMaxAgeMs &&
            now - g_last_pose_publish_ms >= 20ull;
        if ((got_ctrl_frame && active_mask) || route_changed || refresh_held) {
            publish_controller_poses(now);
        }
        if (got_ctrl_frame || route_changed || now - g_last_live_publish_ms >= 200ull) {
            publish_live_state(now);
        }

        // Manage hand-tracking suppression lease with loopback root companion
        if (want_suppress) {
            if (!g_companion_suppressed || now - g_last_suppress_tx_ms >= 500ull) {
                send_companion_cmd("SUPPRESS", PIB_DEFAULT_LEASE_MS);
                g_companion_suppressed = true;
                g_last_suppress_tx_ms = now;
                g_status_flags.fetch_or(PIB_STATUS_COMPANION_SUPPRESS);
            }
        } else if (g_companion_suppressed) {
            send_companion_cmd("RESTORE", 0);
            g_companion_suppressed = false;
            g_status_flags.fetch_and(~PIB_STATUS_COMPANION_SUPPRESS);
        }

        // Keep HMD feedback at ~90 Hz independently of controller packet arrivals.
        if (peer_recent) refresh_hand_tracking_enabled(now);
        const uint64_t hmd_now_ns = now_boottime_ns();
        if (peer_recent && hmd_now_ns >= next_hmd_tx_ns) {
            if (next_hmd_tx_ns == 0) next_hmd_tx_ns = hmd_now_ns;
            next_hmd_tx_ns += ((hmd_now_ns - next_hmd_tx_ns) / kHmdPeriodNs + 1) * kHmdPeriodNs;
            send_hmd_pose_to_pc(peer_copy, hmd_now_ns / 1'000'000);
        } else if (!peer_recent) {
            next_hmd_tx_ns = 0;
        }
    }
    return nullptr;
}

} // namespace

extern "C" __attribute__((visibility("default")))
int pib_hook_init(const char* token_hex, uint16_t udp_port, uint16_t companion_port, int suppress_hand) {
    if (g_started.exchange(true)) return 0;
    if (udp_port >= 1024) g_udp_port = udp_port;
    if (companion_port >= 1024) g_companion_port = companion_port;
    g_suppress_hand_enabled = (suppress_hand != 0);

    if (token_hex && pib_parse_hex_key(token_hex, g_key)) {
        snprintf(g_token_hex, sizeof(g_token_hex), "%s", token_hex);
        g_key_valid = true;
    } else {
        LOGE("invalid or missing 64-hex auth token; UDP packets will be rejected");
        g_key_valid = false;
    }

    pthread_t tid;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    int rc = pthread_create(&tid, &attr, worker_thread, nullptr);
    pthread_attr_destroy(&attr);
    return rc == 0 ? 0 : -1;
}
