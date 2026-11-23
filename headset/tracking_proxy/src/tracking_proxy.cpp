#include "android_ring.hpp"
#include "vendor_abi.h"

#include <android/fdsan.h>
#include <android/log.h>
#include <dlfcn.h>
#include <elf.h>
#include <link.h>
#include <pthread.h>
#include <time.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <new>

namespace {

constexpr char kStockDependency[] = "libpvrtrackingservice_orig.so";
constexpr char kLogTag[] = "pib-tracking";
constexpr uint8_t kStockBuildId[] = {
    0x07, 0xa1, 0xff, 0x0f, 0xb1, 0xa0, 0x52, 0x68,
    0x49, 0x9a, 0x31, 0x20, 0x0c, 0x84, 0xde, 0xea
};

template <typename Fn>
Fn Stock(const char* name) {
    // NEXT preserves normal ELF interposition. The named, already loaded
    // dependency also works when a loader assigns it a different local group.
    static void* const handle = dlopen(kStockDependency, RTLD_NOW | RTLD_NOLOAD);
    void* from_dependency = handle ? dlsym(handle, name) : nullptr;
    void* next = dlsym(RTLD_NEXT, name);
#ifdef PIB_TRACKING_ISOLATED_TEST
    std::fprintf(stderr, "resolve %s RTLD_NEXT=%s dependency=%s\n", name,
                 next && next == from_dependency ? "match" : "not-matched",
                 from_dependency ? "found" : "missing");
#endif
    if (!from_dependency) std::abort();
    return reinterpret_cast<Fn>(next == from_dependency ? next : from_dependency);
}

bool IsSupportedStock(void* symbol) {
    Dl_info lib{};
    if (!dladdr(symbol, &lib)) return false;
    struct Search { const void* base; bool matched; } search{lib.dli_fbase, false};
    dl_iterate_phdr([](dl_phdr_info* info, size_t, void* opaque) {
        auto& query = *static_cast<Search*>(opaque);
        if (reinterpret_cast<const void*>(info->dlpi_addr) != query.base) return 0;
        for (int i = 0; i < info->dlpi_phnum; ++i) {
            const auto& ph = info->dlpi_phdr[i];
            if (ph.p_type != PT_NOTE) continue;
            const auto* data = reinterpret_cast<const uint8_t*>(info->dlpi_addr + ph.p_vaddr);
            size_t remaining = ph.p_filesz;
            while (remaining >= sizeof(Elf64_Nhdr)) {
                Elf64_Nhdr h{};
                std::memcpy(&h, data, sizeof(h));
                const size_t name = (size_t(h.n_namesz) + 3) & ~size_t(3);
                const size_t desc = (size_t(h.n_descsz) + 3) & ~size_t(3);
                if (name + desc > remaining - sizeof(h)) break;
                data += sizeof(h);
                if (h.n_type == NT_GNU_BUILD_ID && h.n_namesz == 4 &&
                    std::memcmp(data, "GNU", 4) == 0) {
                    query.matched = h.n_descsz == sizeof(kStockBuildId) &&
                        std::memcmp(data + name, kStockBuildId, sizeof(kStockBuildId)) == 0;
                    return 1;
                }
                data += name + desc;
                remaining -= sizeof(h) + name + desc;
            }
        }
        return 1;
    }, &search);
    return search.matched;
}

struct StockRing {
    const pib::Type3Ring* map;
    uint32_t reserved;
    int32_t bytes;
};
static_assert(offsetof(StockRing, bytes) == 0xc);

struct ParcelFields {
    void* vtable;
    int fd;
    int bytes;
};
static_assert(offsetof(ParcelFields, fd) == 8 && offsetof(ParcelFields, bytes) == 0xc);

struct ServicePublisher {
    void* manager = nullptr;
    const pib::Type3Ring* native = nullptr;
    const char* mailbox = nullptr;
    pib::PublicControllerRing output;
    pthread_t worker{};
    std::atomic<bool> stop{false};
};

std::atomic<ServicePublisher*> g_publisher{nullptr};
pib::NativePublishProgress g_native_edges;

int64_t ClockNs(clockid_t clock) {
    timespec t{};
    clock_gettime(clock, &t);
    return t.tv_sec * 1000000000ll + t.tv_nsec;
}

int64_t QTimerNs() {
    uint64_t ticks, frequency;
    asm volatile("mrs %0, cntvct_el0" : "=r"(ticks));
    asm volatile("mrs %0, cntfrq_el0" : "=r"(frequency));
    return static_cast<int64_t>(ticks * (1e9 / static_cast<double>(frequency)));
}

void* PublishLoop(void* arg) {
    auto& state = *static_cast<ServicePublisher*>(arg);
    pib::DualRingPublisher publisher(state.output.ring());
    pib::LivePoseReader mailbox;
    pib::ControllerPair native{};
    uint64_t stamp = 0;
    int32_t native_index = -1;
    bool have_mailbox = false;
    int64_t next_open_ms = 0;
    int64_t start = ClockNs(CLOCK_MONOTONIC);
    for (int64_t tick = 0; !state.stop.load(std::memory_order_relaxed); ++tick) {
        const int64_t now_ms = ClockNs(CLOCK_BOOTTIME) / 1000000ll;
        if (!have_mailbox && now_ms >= next_open_ms) {
            have_mailbox = mailbox.Open(state.mailbox);
            if (have_mailbox) {
                __android_log_print(ANDROID_LOG_INFO, kLogTag, "mapped pose mailbox read-only: %s", state.mailbox);
            } else if (next_open_ms == 0) {
                __android_log_print(ANDROID_LOG_WARN, kLogTag, "pose mailbox not ready; keeping native poses");
            }
            next_open_ms = now_ms + 1000;
        }
        pib::ControllerPair current{};
        int32_t index;
        // An OEM callback can finish without committing a slot. Its generation
        // guards the snapshot but must not release a hand waiting on native data.
        if (g_native_edges.Sample(*state.native, current, index) &&
            (index != native_index || std::memcmp(&native, &current, sizeof(native)) != 0)) {
            std::memcpy(&native, &current, sizeof(native));
            native_index = index;
            ++stamp;
        }
        pib::PibLivePoseShm pose{};
        const uint32_t before_mask = publisher.virtual_mask();
        publisher.Step(native_index >= 0 ? &native : nullptr, stamp,
                       mailbox.Read(now_ms, &pose) ? &pose : nullptr, now_ms, QTimerNs());
        if (publisher.virtual_mask() != before_mask) {
            __android_log_print(ANDROID_LOG_INFO, kLogTag, "public ring virtual mask: %x -> %x",
                                before_mask, publisher.virtual_mask());
        }

        constexpr int64_t kHz = 120;
        int64_t deadline = start + (tick + 1) * 1000000000ll / kHz;
        const int64_t now = ClockNs(CLOCK_MONOTONIC);
        if (deadline < now) {
            // Don't emit catch-up bursts after scheduler stalls.
            start = now;
            tick = 0;
            deadline = start + 1000000000ll / kHz;
        }
        const timespec t{deadline / 1000000000ll, deadline % 1000000000ll};
        while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &t, nullptr) == EINTR) {}
    }
    return nullptr;
}

bool StartPublisher(void* manager, const char* mailbox) {
    if (!manager) return false;
    auto* native = *reinterpret_cast<const StockRing**>(static_cast<char*>(manager) + 0x930);
    if (!native || !native->map || !pib::IsStockType3Layout(*native->map, native->bytes)) return false;
    auto* state = new (std::nothrow) ServicePublisher;
    if (!state) return false;
    state->manager = manager;
    state->native = native->map;
    state->mailbox = mailbox;
    if (!state->output.Open() || pthread_create(&state->worker, nullptr, PublishLoop, state) != 0) {
        delete state;
        return false;
    }
    g_publisher.store(state, std::memory_order_release);
    __android_log_print(ANDROID_LOG_INFO, kLogTag, "tracking proxy initialized; public_ring ready (%zu B)",
                        sizeof(pib::Type3Ring));
    return true;
}

void StopPublisher(bool release) {
    auto* state = g_publisher.exchange(nullptr, std::memory_order_acq_rel);
    if (!state) return;
    state->stop.store(true, std::memory_order_relaxed);
    pthread_join(state->worker, nullptr);
    // Live Binder callers may still hold the pointer. Leave process-owned
    // mappings to the kernel at exit; the isolated probe has no other callers.
    if (release) delete state;
}

} // namespace

extern "C" PIB_TRACKING_EXPORT void pib_ctor(void*) asm(PIB_STOCK_CTOR);
extern "C" void pib_ctor(void* self) {
    static auto stock = Stock<void (*)(void*)>(PIB_STOCK_CTOR);
    static const bool supported = IsSupportedStock(reinterpret_cast<void*>(stock));
    stock(self);
    if (supported && !g_publisher.load(std::memory_order_acquire) &&
        StartPublisher(*reinterpret_cast<void**>(static_cast<char*>(self) + 0xa0), pib::kLivePosePath)) {
        // Registered after the stock constructor's singleton teardown.
        std::atexit([] { StopPublisher(false); });
    }
}

PIB_TRACKING_EXPORT pib::SpAbiResult pib_interface(const void*) asm(PIB_STOCK_INTERFACE);
pib::SpAbiResult pib_interface(const void* binder) {
    static auto stock = Stock<pib::SpAbiResult (*)(const void*)>(PIB_STOCK_INTERFACE);
    return stock(binder);
}

extern "C" PIB_TRACKING_EXPORT void pib_controller_available(void*) asm(PIB_STOCK_CALLBACK);
extern "C" void pib_controller_available(void* manager) {
    static auto stock = Stock<void (*)(void*)>(PIB_STOCK_CALLBACK);
    g_native_edges.Begin();
    stock(manager);
    g_native_edges.End();
}

extern "C" PIB_TRACKING_EXPORT int pib_get_ring(void*, int, void*) asm(PIB_STOCK_GET_RING);
extern "C" int pib_get_ring(void* manager, int type, void* out) {
    static auto stock = Stock<int (*)(void*, int, void*)>(PIB_STOCK_GET_RING);
    const auto* state = g_publisher.load(std::memory_order_acquire);
    if (!state || state->manager != manager || type != 3) return stock(manager, type, out);
    const int fd = state->output.DuplicateForClient();
    if (fd < 0) return -1; // never hand out the old shared ring after cutover
    auto& parcel = *static_cast<ParcelFields*>(out);
    const uint64_t tag = android_fdsan_create_owner_tag(
        ANDROID_FDSAN_OWNER_TYPE_UNIQUE_FD, reinterpret_cast<uintptr_t>(&parcel.fd));
    if (parcel.fd >= 0) android_fdsan_close_with_tag(parcel.fd, tag);
    android_fdsan_exchange_owner_tag(fd, 0, tag);
    parcel.fd = fd;
    parcel.bytes = sizeof(pib::Type3Ring);
    return 0;
}

#ifdef PIB_TRACKING_ISOLATED_TEST
extern "C" PIB_TRACKING_EXPORT bool pib_tracking_test_start(void* native, const char* file) {
    const auto stock = Stock<void (*)(void*)>(PIB_STOCK_CTOR);
    return IsSupportedStock(reinterpret_cast<void*>(stock)) && StartPublisher(native, file);
}

extern "C" PIB_TRACKING_EXPORT void pib_tracking_test_stop() {
    StopPublisher(true);
}
#endif
