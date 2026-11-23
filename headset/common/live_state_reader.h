#pragma once
// Read-only mmap seqlock consumer for PibLiveState shared by libpib_xrshell.so and libpib_settings.so.

#include "../../protocol/pib_live_state.h"

#ifndef _WIN32
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <atomic>
#endif

namespace pib {

// Use a seqlock-validated snapshot and the reader's current CLOCK_BOOTTIME.
// Heartbeats update the main record, not the controller frame's RX timestamp.
inline bool ReadLiveHandInput(const PibLiveState& snap, uint64_t now_ms, unsigned hand,
                              PibLiveHandInput& out) {
    out = {0, 0, 0, 128, 128};
    if (hand >= 2 || snap.magic != PIB_LIVE_STATE_MAGIC || snap.version != PIB_LIVE_STATE_VERSION ||
        snap.input_ext_version != PIB_LIVE_INPUT_EXT_VERSION) return false;
    const unsigned bit = 1u << hand;
    const uint64_t rx = snap.input_rx_boottime_ms;
    if (!(snap.input_valid_mask & snap.active_mask & bit) || snap.phys_connected[hand] ||
        rx == 0 || now_ms < rx || now_ms - rx > PIB_LIVE_INPUT_MAX_AGE_MS) return false;
    out = snap.input[hand];
    return true;
}

#ifndef _WIN32
inline uint64_t LiveStateNowBoottimeMs() {
    struct timespec ts {};
    if (clock_gettime(CLOCK_BOOTTIME, &ts) != 0) return 0;
    return static_cast<uint64_t>(ts.tv_sec) * 1000ull + static_cast<uint64_t>(ts.tv_nsec) / 1000000ull;
}

class LiveStateReader {
public:
    ~LiveStateReader() { Close(); }

    void Close() {
        if (map_ && map_ != MAP_FAILED) {
            munmap(const_cast<PibLiveState*>(map_), 4096);
        }
        map_ = nullptr;
        inode_ = 0;
    }

    // Reads the latest fresh PibLiveState into `out`.
    // Returns true if the mmap is valid & fresh (within lease_ms + 500ms); otherwise zeros `out`.
    bool Read(uint64_t now_ms, PibLiveState* out) {
        if (!out) return false;
        memset(out, 0, sizeof(*out));

        if (!map_) {
            if (now_ms - last_open_try_ms_ < 500ull) return false;
            last_open_try_ms_ = now_ms;
            if (!TryOpen()) return false;
        } else if (now_ms - last_stat_check_ms_ >= 3000ull) {
            last_stat_check_ms_ = now_ms;
            struct stat st {};
            if (stat(PIB_LIVE_STATE_PATH, &st) == 0 && st.st_ino != inode_) {
                Close();
                if (!TryOpen()) return false;
            }
        }

        const auto* seq_ptr = reinterpret_cast<const std::atomic<uint32_t>*>(&map_->seq);
        PibLiveState snap {};
        bool ok = false;
        for (int attempt = 0; attempt < 8; ++attempt) {
            uint32_t s1 = seq_ptr->load(std::memory_order_acquire);
            if (s1 & 1u) continue;
            memcpy(&snap, const_cast<const PibLiveState*>(map_), sizeof(snap));
            std::atomic_thread_fence(std::memory_order_acquire);
            uint32_t s2 = seq_ptr->load(std::memory_order_acquire);
            if (s1 == s2) {
                ok = true;
                break;
            }
        }
        if (!ok) return false;
        if (snap.magic != PIB_LIVE_STATE_MAGIC || snap.version != PIB_LIVE_STATE_VERSION) return false;

        uint64_t max_age = static_cast<uint64_t>(snap.lease_ms ? snap.lease_ms : 2000u) + 500ull;
        if (snap.updated_boottime_ms == 0 || now_ms < snap.updated_boottime_ms) {
            // Allow minor clock jitter up to 50 ms
            if (snap.updated_boottime_ms > now_ms + 50ull) return false;
        } else if (now_ms - snap.updated_boottime_ms > max_age) {
            // Lease expired or openxr_runtime stopped updating -> revert cleanly to stock PICO 4
            return false;
        }

        *out = snap;
        return true;
    }

    bool ReadInput(uint64_t now_ms, unsigned hand, PibLiveHandInput& out) {
        PibLiveState snap{};
        Read(now_ms, &snap);
        return ReadLiveHandInput(snap, now_ms, hand, out);
    }

private:
    bool TryOpen() {
        int fd = open(PIB_LIVE_STATE_PATH, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        if (fd < 0) return false;
        struct stat st {};
        if (fstat(fd, &st) != 0 || st.st_size < static_cast<off_t>(sizeof(PibLiveState))) {
            close(fd);
            return false;
        }
        void* p = mmap(nullptr, 4096, PROT_READ, MAP_SHARED, fd, 0);
        close(fd);
        if (p == MAP_FAILED) return false;
        map_ = reinterpret_cast<const PibLiveState*>(p);
        inode_ = st.st_ino;
        last_stat_check_ms_ = LiveStateNowBoottimeMs();
        return true;
    }

    const PibLiveState* map_ = nullptr;
    ino_t inode_ = 0;
    uint64_t last_open_try_ms_ = 0;
    uint64_t last_stat_check_ms_ = 0;
};
#endif

} // namespace pib
