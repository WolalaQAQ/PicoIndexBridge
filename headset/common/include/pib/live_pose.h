#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

#if defined(__linux__)
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace pib {

inline constexpr char kLivePosePath[] =
    "/data/user_de/0/com.pico.xr.openxr_runtime/pib/live_poses.bin";
inline constexpr uint32_t kLivePoseMagic = 0x4F504250u; // "PBPO", little endian
inline constexpr uint32_t kLivePoseVersion = 1;

// Canonical PIB aim pose in PICO's right-handed global frame (the controller
// anchor, not the pre-lever type=3 sample). No native local recenter or
// query-time prediction has been applied. This is not an algo_result_t.
struct alignas(64) PibLivePoseHand {
    double orientation_xyzw[4];
    double position_m[3];
    double linear_velocity_m_s[3];
    double angular_velocity_rad_s[3]; // global-frame vector
    uint32_t tracking_valid;
    uint32_t reserved[5];
};

struct alignas(64) PibLivePoseShm {
    uint32_t seq;
    uint32_t magic;
    uint32_t version;
    uint32_t active_mask;             // effective virtual owners: bit 0 left, bit 1 right
    uint64_t lease_until_boottime_ms; // no extension on a local heartbeat
    int64_t pose_qtimer_ns;           // source sample time in the ARM QTimer domain
    uint64_t frame_rx_boottime_ms;    // last accepted PC frame, for motion age
    uint32_t phys_mask;               // raw vendor connection mask, not exposed ownership
    uint32_t reserved0;
    uint64_t sample_boottime_ms;       // time at which the writer would encode a type=3 slot
    uint64_t reserved1;
    PibLivePoseHand hands[2];
};

static_assert(sizeof(double) == 8);
static_assert(sizeof(PibLivePoseHand) == 128 && alignof(PibLivePoseHand) == 64);
static_assert(offsetof(PibLivePoseHand, orientation_xyzw) == 0);
static_assert(offsetof(PibLivePoseHand, position_m) == 32);
static_assert(offsetof(PibLivePoseHand, linear_velocity_m_s) == 56);
static_assert(offsetof(PibLivePoseHand, angular_velocity_rad_s) == 80);
static_assert(offsetof(PibLivePoseHand, tracking_valid) == 104);
static_assert(sizeof(PibLivePoseShm) == 320 && alignof(PibLivePoseShm) == 64);
static_assert(offsetof(PibLivePoseShm, seq) == 0 && offsetof(PibLivePoseShm, magic) == 4);
static_assert(offsetof(PibLivePoseShm, version) == 8 && offsetof(PibLivePoseShm, active_mask) == 12);
static_assert(offsetof(PibLivePoseShm, lease_until_boottime_ms) == 16);
static_assert(offsetof(PibLivePoseShm, pose_qtimer_ns) == 24);
static_assert(offsetof(PibLivePoseShm, frame_rx_boottime_ms) == 32);
static_assert(offsetof(PibLivePoseShm, phys_mask) == 40);
static_assert(offsetof(PibLivePoseShm, sample_boottime_ms) == 48);
static_assert(offsetof(PibLivePoseShm, hands) == 64);

#if defined(__linux__)
static_assert(__atomic_always_lock_free(sizeof(uint32_t), nullptr));

// One runtime writer. Keep the inode across writer restarts: existing readers
// keep mapping it, and Open publishes an inactive record before the first frame.
class LivePoseWriter {
public:
    LivePoseWriter() = default;
    ~LivePoseWriter() { Close(); }
    LivePoseWriter(const LivePoseWriter&) = delete;
    LivePoseWriter& operator=(const LivePoseWriter&) = delete;

    bool Open() {
        if (words_) return true;
        const int fd = open(kLivePosePath, O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (fd < 0) return false;
        struct stat st {};
        const bool ready = fstat(fd, &st) == 0 && S_ISREG(st.st_mode) &&
            st.st_uid == 1000 && st.st_gid == 1000 &&
            (st.st_size == sizeof(PibLivePoseShm) ||
             (st.st_size == 0 && ftruncate(fd, sizeof(PibLivePoseShm)) == 0)) &&
            fchmod(fd, 0600) == 0;
        void* map = ready ? mmap(nullptr, sizeof(PibLivePoseShm), PROT_READ | PROT_WRITE,
                                 MAP_SHARED, fd, 0) : MAP_FAILED;
        close(fd);
        if (map == MAP_FAILED) return false;
        words_ = static_cast<uint32_t*>(map);
        Publish({});
        return true;
    }

    void Close() {
        if (words_) munmap(words_, sizeof(PibLivePoseShm));
        words_ = nullptr;
    }

    // seq, magic and version are owned by this writer. Publish({}) releases
    // all hands. An active but untracked hand is distinct from an unowned hand.
    bool Publish(const PibLivePoseShm& snapshot) {
        if (!words_) return false;
        PibLivePoseShm frame = snapshot;
        frame.magic = kLivePoseMagic;
        frame.version = kLivePoseVersion;
        const uint32_t odd = (__atomic_load_n(words_, __ATOMIC_RELAXED) + 1u) | 1u;
        __atomic_store_n(words_, odd, __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_RELEASE);
        const auto* src = reinterpret_cast<const unsigned char*>(&frame);
        // Atomic payload words also permit an in-process reader without a
        // C++ data race on a memcpy from an in-progress frame.
        for (size_t i = 1; i < sizeof(frame) / sizeof(uint32_t); ++i) {
            uint32_t word;
            std::memcpy(&word, src + i * sizeof(word), sizeof(word));
            __atomic_store_n(words_ + i, word, __ATOMIC_RELAXED);
        }
        __atomic_store_n(words_, odd + 1u, __ATOMIC_RELEASE);
        return true;
    }

private:
    uint32_t* words_ = nullptr;
};

class LivePoseReader {
public:
    LivePoseReader() = default;
    ~LivePoseReader() { Close(); }
    LivePoseReader(const LivePoseReader&) = delete;
    LivePoseReader& operator=(const LivePoseReader&) = delete;

    // Call on setup (or retry from a worker). Read never opens a file.
    bool Open() {
        if (words_) return true;
        const int fd = open(kLivePosePath, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        if (fd < 0) return false;
        struct stat st {};
        const bool ready = fstat(fd, &st) == 0 && S_ISREG(st.st_mode) &&
            st.st_size == sizeof(PibLivePoseShm);
        void* map = ready ? mmap(nullptr, sizeof(PibLivePoseShm), PROT_READ, MAP_SHARED, fd, 0)
                          : MAP_FAILED;
        close(fd);
        if (map == MAP_FAILED) return false;
        words_ = static_cast<const uint32_t*>(map);
        return true;
    }

    void Close() {
        if (words_) munmap(const_cast<uint32_t*>(words_), sizeof(PibLivePoseShm));
        words_ = nullptr;
    }

    bool Read(uint64_t now_boottime_ms, PibLivePoseShm* out) const {
        if (!out) return false;
        *out = {};
        if (!words_) return false;
        for (int attempt = 0; attempt < 4; ++attempt) {
            const uint32_t seq = __atomic_load_n(words_, __ATOMIC_ACQUIRE);
            if (seq & 1u) continue;
            PibLivePoseShm frame;
            frame.seq = seq;
            auto* dest = reinterpret_cast<unsigned char*>(&frame);
            for (size_t i = 1; i < sizeof(frame) / sizeof(uint32_t); ++i) {
                const uint32_t word = __atomic_load_n(words_ + i, __ATOMIC_RELAXED);
                std::memcpy(dest + i * sizeof(word), &word, sizeof(word));
            }
            __atomic_thread_fence(__ATOMIC_ACQUIRE);
            if (seq != __atomic_load_n(words_, __ATOMIC_RELAXED)) continue;
            if (frame.magic != kLivePoseMagic || frame.version != kLivePoseVersion ||
                ((frame.active_mask | frame.phys_mask) & ~3u)) return false;
            if (frame.active_mask && (frame.frame_rx_boottime_ms == 0 ||
                frame.frame_rx_boottime_ms > frame.sample_boottime_ms ||
                frame.sample_boottime_ms > now_boottime_ms ||
                now_boottime_ms > frame.lease_until_boottime_ms)) return false;
            *out = frame;
            return true;
        }
        return false;
    }

private:
    const uint32_t* words_ = nullptr;
};
#endif

} // namespace pib
