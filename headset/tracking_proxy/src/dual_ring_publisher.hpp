#pragma once

#include "controller_shm.h"
#include "pib/live_pose.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace pib {

inline constexpr uint32_t kType3Capacity = 50;

struct ControllerPair {
    PibAlgoResult hand[2];
};

struct Type3Ring {
    PibControllerRingHeader header;
    ControllerPair slots[kType3Capacity];
};

static_assert(sizeof(ControllerPair) == 0x2e0);
static_assert(offsetof(Type3Ring, slots) == 0x28 && sizeof(Type3Ring) == 0x8fe8);

inline void InitType3Ring(Type3Ring& ring) {
    ring = {};
    ring.header = {1, sizeof(ControllerPair), kType3Capacity, -1, offsetof(Type3Ring, slots), 0, {}};
}

inline bool IsStockType3Layout(const Type3Ring& ring, size_t bytes) {
    const auto& h = ring.header;
    return bytes == sizeof(ring) && h.version == 1 && h.elem_size == sizeof(ControllerPair) &&
        h.capacity == kType3Capacity && h.data_offset == offsetof(Type3Ring, slots);
}

// Low word: callbacks in flight. High word: generation, advanced at every edge.
// The vendor writer uses plain stores; do not accept a snapshot that crosses
// one of its observed callback edges. Neither the callback nor its reader waits.
class NativePublishProgress {
public:
    void Begin() { state_.fetch_add(0x100000001ull, std::memory_order_acq_rel); }
    void End() { state_.fetch_add(0xffffffffull, std::memory_order_release); }

    bool Sample(const Type3Ring& ring, ControllerPair& pair, uint64_t& stamp) const {
        const uint64_t before = state_.load(std::memory_order_acquire);
        if (static_cast<uint32_t>(before)) return false;
        const int32_t i = __atomic_load_n(&ring.header.write_index, __ATOMIC_ACQUIRE);
        if (i < 0 || i >= static_cast<int32_t>(kType3Capacity)) return false;
        const auto* source = reinterpret_cast<const uint32_t*>(&ring.slots[i]);
        auto* dest = reinterpret_cast<unsigned char*>(&pair);
        for (size_t j = 0; j < sizeof(pair) / sizeof(uint32_t); ++j) {
            const uint32_t word = __atomic_load_n(source + j, __ATOMIC_RELAXED);
            std::memcpy(dest + j * sizeof(word), &word, sizeof(word));
        }
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (i != __atomic_load_n(&ring.header.write_index, __ATOMIC_RELAXED) ||
            before != state_.load(std::memory_order_acquire)) return false;
        stamp = before | static_cast<uint32_t>(i);
        return true;
    }

private:
    std::atomic<uint64_t> state_{0};
};

// Only the service's publisher thread calls Step. It assembles a whole pair
// before committing; native bytes do not go through the synthetic encoder.
class DualRingPublisher {
public:
    explicit DualRingPublisher(Type3Ring& ring) : ring_(ring) {}

    bool Step(const ControllerPair* native, uint64_t native_stamp, const PibLivePoseShm* pose,
              uint64_t now_ms, int64_t qtimer_ns) {
        const bool fresh = pose && pose->magic == kLivePoseMagic && pose->version == kLivePoseVersion &&
            !(pose->active_mask & ~3u) && pose->frame_rx_boottime_ms &&
            pose->frame_rx_boottime_ms <= pose->sample_boottime_ms &&
            pose->sample_boottime_ms <= now_ms && now_ms <= pose->lease_until_boottime_ms;
        const uint32_t wanted = fresh ? pose->active_mask : 0;
        uint32_t selected = 0;
        ControllerPair pair{};
        for (int h = 0; h < 2; ++h) {
            if (wanted & (1u << h)) {
                PibLivePoseShm sample = *pose;
                sample.pose_qtimer_ns = qtimer_ns;
                sample.sample_boottime_ms = now_ms;
                EncodeLivePoseControllerSample(h, sample, &pair.hand[h]);
                if (pair.hand[h].type) {
                    selected |= 1u << h;
                    continue;
                }
            }
            if (native) {
                const auto& raw = native->hand[h];
                // A sample from before a virtual hand relinquished ownership
                // must not move an active hand's prediction time backward.
                if (!raw.type || (raw.timestamp_ns > 0 && raw.timestamp_ns <= qtimer_ns &&
                    qtimer_ns - raw.timestamp_ns <= kNativeMaxAgeNs &&
                    raw.timestamp_ns >= last_valid_time_[h])) {
                    pair.hand[h] = raw;
                    continue;
                }
            }
            PibControllerHand offline{};
            EncodeControllerAlgoResult(h, offline, qtimer_ns, 0, &pair.hand[h]);
        }

        const uint32_t valid = (pair.hand[0].type ? 1u : 0u) | (pair.hand[1].type ? 2u : 0u);
        const bool new_native = native && (!had_native_ || native_stamp != last_native_stamp_);
        if (!selected && selected == last_selected_ && valid == last_valid_ && !new_native) return false;

        const int32_t next = (index_ + 1) % static_cast<int32_t>(kType3Capacity);
        std::memcpy(&ring_.slots[next], &pair, sizeof(pair));
        __atomic_store_n(&ring_.header.write_index, next, __ATOMIC_RELEASE);
        if (count_ < kType3Capacity) __atomic_store_n(&ring_.header.count, ++count_, __ATOMIC_RELEASE);
        index_ = next;
        last_selected_ = selected;
        last_valid_ = valid;
        if (native) {
            had_native_ = true;
            last_native_stamp_ = native_stamp;
        }
        for (int h = 0; h < 2; ++h) {
            if (pair.hand[h].type) last_valid_time_[h] = pair.hand[h].timestamp_ns;
        }
        return true;
    }

    uint32_t virtual_mask() const { return last_selected_; }

private:
    static constexpr int64_t kNativeMaxAgeNs = 100000000;
    Type3Ring& ring_;
    int32_t index_ = -1;
    uint32_t count_ = 0, last_selected_ = 0, last_valid_ = 0;
    int64_t last_valid_time_[2]{};
    uint64_t last_native_stamp_ = 0;
    bool had_native_ = false;
};

} // namespace pib
