#pragma once

#include <android/log.h>
#include <elf.h>
#include <pthread.h>

#include <algorithm>
#include <atomic>
#include <vector>

#include "live_pose.h"
#include "../../live_state_reader.h"
#include "../../../hook/src/controller_shm.h"
#include "shadowhook.h"
#include "xdl.h"

namespace pib::tracking_client_hook {

inline constexpr char kGetter[] =
    "_ZN3pvr14TrackingClient18GetControllerData1ElP13algo_result_tS2_S2_S2_";
inline constexpr char kAlgorithm[] = "alg_get_controller_data_with_head_with_large_space";
inline constexpr uint8_t kClientBuild[] = {
    0x65, 0x47, 0x62, 0x0b, 0xae, 0x7e, 0x1f, 0x9b, 0x74, 0x7a, 0xf7, 0xd9, 0xcf, 0x7b, 0xcf, 0x11,
};
inline constexpr uint8_t kAlgorithmBuild[] = {
    0xf5, 0x23, 0xc0, 0x3a, 0x6f, 0x22, 0xce, 0xe0, 0xdc, 0x9e,
    0xb5, 0xf7, 0x4b, 0x54, 0x1d, 0xf3, 0xcc, 0x5c, 0xcc, 0x2d,
};

inline LivePoseReader reader;
inline const char* log_tag = nullptr;
inline thread_local bool in_get_controller_data1 = false;
inline std::atomic_flag reported_private_pose = ATOMIC_FLAG_INIT;

inline int GetControllerData1(void* self, int64_t predict_ns,
                              PibAlgoResult* global_left, PibAlgoResult* global_right,
                              PibAlgoResult* local_left, PibAlgoResult* local_right) {
    SHADOWHOOK_STACK_SCOPE();
    const bool outer = in_get_controller_data1;
    in_get_controller_data1 = true;
    const int rc = SHADOWHOOK_CALL_PREV(GetControllerData1, self, predict_ns,
                                       global_left, global_right, local_left, local_right);
    in_get_controller_data1 = outer;
    return rc;
}

// AAPCS64 passes the large by-value inputs as pointers to writable caller
// copies: 0x170 head/left/right, then 0x70 reset and 0x70 origin. The last
// three arguments (local right, reset mode, origin) are on the stack.
// TrackingClient uses this branch at 0x38bb8 -> 0x390f8 on the build above.
inline int ProcessLargeSpace(PibAlgoResult* head, PibAlgoResult* left, PibAlgoResult* right,
                             PibSixDof* reset, int64_t predict_qtimer_ns,
                             PibAlgoResult* global_left, PibAlgoResult* global_right,
                             PibAlgoResult* local_left, PibAlgoResult* local_right,
                             int reset_mode, PibSixDof* origin) {
    SHADOWHOOK_STACK_SCOPE();
    const auto native = reinterpret_cast<decltype(&ProcessLargeSpace)>(
        shadowhook_get_prev_func(reinterpret_cast<void*>(ProcessLargeSpace)));
    if (!in_get_controller_data1) {
        return native(head, left, right, reset, predict_qtimer_ns,
                      global_left, global_right, local_left, local_right, reset_mode, origin);
    }

    // The stock 3DoF path mutates its input copies. Save them before calling it.
    alignas(16) PibAlgoResult head_copy = *head;
    alignas(16) PibAlgoResult pair[2] = {*left, *right};
    alignas(16) PibSixDof reset_copy = *reset;
    alignas(16) PibSixDof origin_copy = *origin;
    const int rc = native(head, left, right, reset, predict_qtimer_ns,
                          global_left, global_right, local_left, local_right, reset_mode, origin);
    PibLivePoseShm pose{};
    if (rc != 0 || !reader.Read(LiveStateNowBoottimeMs(), &pose) ||
        !pose.phys_mask || !pose.active_mask) return rc;

    for (int h = 0; h < 2; ++h) {
        if (pose.active_mask & (1u << h)) {
            const uint8_t pose_type = pair[h].pose_type;
            EncodeLivePoseControllerSample(h, pose, &pair[h]);
            pair[h].pose_type = pose_type;
        }
        // Match the dual-hand ring writer: select the 6DoF branch even if
        // the other hand lacks a valid sample. Its computed output isn't used.
        pair[h].is_6dof_hw = 1;
        if (pair[h].model_type == 0.0) pair[h].model_type = 1.0;
    }
    PibAlgoResult virtual_out[4]{};
    if (native(&head_copy, &pair[0], &pair[1], &reset_copy, predict_qtimer_ns,
               &virtual_out[0], &virtual_out[1], &virtual_out[2], &virtual_out[3],
               reset_mode, &origin_copy) != 0) return rc;

    // Use the original query's reset, units and prediction. The caller still
    // performs both layers of local sign conversion and the QTimer conversion.
    if (pose.active_mask & 1u) {
        *global_left = virtual_out[0];
        *local_left = virtual_out[2];
    }
    if (pose.active_mask & 2u) {
        *global_right = virtual_out[1];
        *local_right = virtual_out[3];
    }
    if (!reported_private_pose.test_and_set(std::memory_order_relaxed)) {
        __android_log_print(ANDROID_LOG_INFO, log_tag, "using native prediction on private poses mask=0x%x",
                            pose.active_mask);
    }
    return rc;
}

inline bool HasBuildId(const dl_phdr_info& lib, const uint8_t* id, size_t size) {
    for (size_t i = 0; i < lib.dlpi_phnum; ++i) {
        const auto& ph = lib.dlpi_phdr[i];
        if (ph.p_type != PT_NOTE) continue;
        const auto* p = reinterpret_cast<const uint8_t*>(lib.dlpi_addr + ph.p_vaddr);
        size_t left = ph.p_filesz;
        while (left >= sizeof(ElfW(Nhdr))) {
            ElfW(Nhdr) note;
            std::memcpy(&note, p, sizeof(note));
            p += sizeof(note);
            left -= sizeof(note);
            const size_t name_size = (size_t(note.n_namesz) + 3) & ~size_t(3);
            const size_t desc_size = (size_t(note.n_descsz) + 3) & ~size_t(3);
            if (name_size + desc_size > left) break;
            if (note.n_type == NT_GNU_BUILD_ID && note.n_namesz == 4 && note.n_descsz == size &&
                std::memcmp(p, "GNU", 4) == 0 &&
                std::memcmp(p + name_size, id, size) == 0) return true;
            p += name_size + desc_size;
            left -= name_size + desc_size;
        }
    }
    return false;
}

struct HookTarget {
    bool getter;
    void* address;
};

inline int FindTargets(dl_phdr_info* lib, size_t, void* user) {
    auto& targets = *static_cast<std::vector<HookTarget>*>(user);
    if (!lib->dlpi_name) return 0;
    const char* base = strrchr(lib->dlpi_name, '/');
    base = base ? base + 1 : lib->dlpi_name;
    const bool getter = strcmp(base, "libtrackingclient.pxr.so") == 0;
    if (!getter && strcmp(base, "libpico_controller_tracking.client.so") != 0) return 0;
    if (!HasBuildId(*lib, getter ? kClientBuild : kAlgorithmBuild,
                    getter ? sizeof(kClientBuild) : sizeof(kAlgorithmBuild))) return 0;
    auto* handle = xdl_open2(lib);
    if (!handle) return 0;
    size_t size = 0;
    void* addr = xdl_sym(handle, getter ? kGetter : kAlgorithm, &size);
    xdl_close(handle);
    if (addr && size == (getter ? 0x124u : 0x13f8u)) targets.push_back({getter, addr});
    return 0;
}

inline void* Worker(void* arg) {
    log_tag = static_cast<const char*>(arg);
    pthread_setname_np(pthread_self(), "pib-pose-reader");
    while (!reader.Open()) usleep(250'000);
    __android_log_print(ANDROID_LOG_INFO, log_tag, "mapped %s read-only", kLivePosePath);
    if (shadowhook_init(SHADOWHOOK_MODE_UNIQUE, false) != 0) return nullptr;

    // XRShell has more than one namespace copy of trackingclient. Bind by
    // actual load address, not the first SONAME match. Later loads are safe
    // without the ShadowHook linker monitor or ELF-gap islands.
    std::vector<HookTarget> targets;
    std::vector<void*> attempted;
    bool have_algorithm = false;
    for (;;) {
        targets.clear();
        xdl_iterate_phdr(FindTargets, &targets, XDL_DEFAULT);
        for (bool getter : {false, true}) {
            for (const auto& t : targets) {
                if (t.getter != getter || (getter && !have_algorithm)) continue;
                if (std::find(attempted.begin(), attempted.end(), t.address) != attempted.end()) continue;
                attempted.push_back(t.address);
                const char* symbol = getter ? kGetter : kAlgorithm;
                void* proxy = getter ? reinterpret_cast<void*>(GetControllerData1)
                                     : reinterpret_cast<void*>(ProcessLargeSpace);
                if (shadowhook_hook_sym_addr_2(t.address, proxy, nullptr, SHADOWHOOK_HOOK_WITH_SHARED_MODE)) {
                    if (!getter) have_algorithm = true;
                    __android_log_print(ANDROID_LOG_INFO, log_tag, "hooked %s @ %p", symbol, t.address);
                } else {
                    __android_log_print(ANDROID_LOG_ERROR, log_tag, "hook %s @ %p failed: %d",
                                        symbol, t.address, shadowhook_get_errno());
                }
            }
        }
        sleep(1);
    }
}

inline void Start(const char* tag) {
    pthread_t worker;
    if (pthread_create(&worker, nullptr, Worker, const_cast<char*>(tag)) == 0) pthread_detach(worker);
}

} // namespace pib::tracking_client_hook
