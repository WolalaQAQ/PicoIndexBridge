#include "android_ring.hpp"
#include "vendor_abi.h"

#include <android/fdsan.h>
#include <dlfcn.h>
#include <time.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace {

int checks = 0;
int failed = 0;
#define CHECK(expr) do { ++checks; if (!(expr)) { \
    ++failed; std::fprintf(stderr, "FAIL:%d %s\n", __LINE__, #expr); } } while (0)

int64_t Tick(uint64_t t) { return static_cast<int64_t>(t) * 1000000; }

void CheckPublisher() {
    constexpr uint64_t now = 1000;
    pib::PublicControllerRing public_ring;
    const bool open = public_ring.Open();
    CHECK(open);
    if (!open) { std::perror("ashmem public ring"); return; }
    CHECK(pib::IsStockType3Layout(public_ring.ring(), 0x8fe8));
    const int fd = public_ring.DuplicateForClient();
    CHECK(fd >= 0);
    if (fd < 0) return;
    char name[256]{};
    CHECK(ioctl(fd, _IOR(0x77, 2, char[256]), name) == 0 &&
          std::strncmp(name, pib::kPublicControllerAshmemName, sizeof(name)) == 0);
    auto* read_map = static_cast<const pib::Type3Ring*>(mmap(nullptr, 0x8fe8, PROT_READ, MAP_SHARED, fd, 0));
    CHECK(read_map != MAP_FAILED);
    void* write_map = mmap(nullptr, 0x8fe8, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(write_map == MAP_FAILED);
    if (write_map != MAP_FAILED) munmap(write_map, 0x8fe8);
    close(fd);
    if (read_map == MAP_FAILED) return;

    pib::PibLivePoseShm live{};
    live.magic = pib::kLivePoseMagic;
    live.version = pib::kLivePoseVersion;
    live.active_mask = 3;
    live.frame_rx_boottime_ms = live.sample_boottime_ms = now;
    live.lease_until_boottime_ms = now + 600;
    for (int h = 0; h < 2; ++h) {
        live.hands[h].position_m[0] = h + 1;
        live.hands[h].orientation_xyzw[3] = 1;
        live.hands[h].linear_velocity_m_s[0] = 20;
        live.hands[h].angular_velocity_rad_s[2] = 30;
        live.hands[h].tracking_valid = 1;
    }
    pib::DualRingPublisher publisher(public_ring.ring());
    const auto latest = [&]() -> const pib::ControllerPair& {
        const int i = __atomic_load_n(&read_map->header.write_index, __ATOMIC_ACQUIRE);
        if (i < 0 || i >= 50) std::abort();
        return read_map->slots[i];
    };

    CHECK(!publisher.Step(nullptr, 0, nullptr, now, Tick(now)));
    CHECK(read_map->header.write_index == -1);
    const bool first = publisher.Step(nullptr, 0, &live, now, Tick(now));
    CHECK(first && publisher.virtual_mask() == 3);
    if (!first) { munmap(const_cast<pib::Type3Ring*>(read_map), 0x8fe8); return; }
    CHECK(read_map->header.write_index == 0 && read_map->header.count == 1);
    CHECK(latest().hand[0].timestamp_ns == Tick(now) && latest().hand[1].timestamp_ns == Tick(now));
    CHECK(latest().hand[0].model_type == 1 && latest().hand[1].type == 1);
    CHECK(std::abs(std::hypot(latest().hand[0].lin_vel[0], latest().hand[0].lin_vel[1]) - 4000) < 1e-7);
    CHECK(std::abs(latest().hand[0].ang_vel[2] - 12) < 1e-7);
    CHECK(publisher.Step(nullptr, 0, &live, now + 79, Tick(now + 79)));
    CHECK(latest().hand[0].ang_vel[2] == 12);
    CHECK(publisher.Step(nullptr, 0, &live, now + 80, Tick(now + 80)));
    CHECK(latest().hand[0].lin_vel[0] == 0 && latest().hand[0].lin_vel[1] == 0 &&
          latest().hand[0].ang_vel[2] == 0);

    pib::ControllerPair raw{};
    for (auto& h : raw.hand) {
        h.type = 1;
        h.timestamp_ns = Tick(now + 81);
        h.model_type = 7.0; // deliberately not normalized on the native path
        h.tail140[22] = 71;
    }
    CHECK(publisher.Step(nullptr, 0, nullptr, now + 81, Tick(now + 81)));
    CHECK(latest().hand[0].type == 0 && latest().hand[1].type == 0);
    CHECK(publisher.Step(&raw, 1, nullptr, now + 82, Tick(now + 82)));
    CHECK(publisher.virtual_mask() == 0 && std::memcmp(&latest(), &raw, sizeof(raw)) == 0);
    CHECK(!publisher.Step(&raw, 1, nullptr, now + 82, Tick(now + 82)));
    live.active_mask = 1;
    CHECK(publisher.Step(&raw, 1, &live, now + 82, Tick(now + 82)));
    CHECK(publisher.virtual_mask() == 1 && latest().hand[0].model_type == 1);
    CHECK(std::memcmp(&latest().hand[1], &raw.hand[1], sizeof(raw.hand[1])) == 0);
    live.active_mask = 3;
    live.hands[1].tracking_valid = 0;
    CHECK(publisher.Step(&raw, 1, &live, now + 83, Tick(now + 83)));
    CHECK(publisher.virtual_mask() == 1 && latest().hand[1].model_type == 7);
    live.hands[1].tracking_valid = 1;
    CHECK(publisher.Step(&raw, 1, &live, now + 84, Tick(now + 84)));
    CHECK(publisher.virtual_mask() == 3);
    live.lease_until_boottime_ms = now + 84;
    for (auto& h : raw.hand) h.timestamp_ns = Tick(now + 85);
    CHECK(publisher.Step(&raw, 2, &live, now + 85, Tick(now + 85)));
    CHECK(latest().hand[0].type == 0 && latest().hand[1].type == 0);
    CHECK(publisher.Step(&raw, 3, nullptr, now + 86, Tick(now + 86)));
    CHECK(!publisher.virtual_mask() && std::memcmp(&latest(), &raw, sizeof(raw)) == 0);
    // Supplier fault: no fresh pose and no original frame; do not latch virtual.
    live.lease_until_boottime_ms = now + 90;
    CHECK(publisher.Step(nullptr, 0, &live, now + 86, Tick(now + 86)));
    CHECK(publisher.Step(nullptr, 0, &live, now + 91, Tick(now + 91)));
    CHECK(publisher.virtual_mask() == 0 && latest().hand[0].type == 0 && latest().hand[1].type == 0);
    CHECK(!publisher.Step(nullptr, 0, &live, now + 92, Tick(now + 92)));

    live.lease_until_boottime_ms = now + 1000;
    const int baseline = read_map->header.write_index;
    for (int n = 0; n < 121; ++n) {
        CHECK(publisher.Step(nullptr, 0, &live, now + 100 + n, Tick(now + 100 + n)));
        CHECK(read_map->header.write_index == (baseline + n + 1) % 50);
    }
    CHECK(read_map->header.count == 50);
    live.version++;
    CHECK(publisher.Step(nullptr, 0, &live, now + 222, Tick(now + 222)));
    CHECK(publisher.virtual_mask() == 0 && latest().hand[0].type == 0);

    pib::NativePublishProgress progress;
    pib::ControllerPair snapshot{};
    int32_t index = -1;
    CHECK(progress.Sample(*read_map, snapshot, index));
    const int32_t before_callback = index;
    progress.Begin();
    progress.Begin();
    CHECK(!progress.Sample(*read_map, snapshot, index));
    progress.End();
    CHECK(!progress.Sample(*read_map, snapshot, index));
    progress.End();
    CHECK(progress.Sample(*read_map, snapshot, index));
    CHECK(index == before_callback); // Completed callbacks did not commit a slot.
    CHECK(std::memcmp(&snapshot, &latest(), sizeof(snapshot)) == 0);
    munmap(const_cast<pib::Type3Ring*>(read_map), 0x8fe8);
    std::puts("ring: sealed client write, virtual-first, native/virtual/native, mixed, deadline, wrap");
}

void CheckNativeHandoff() {
    pib::Type3Ring ring{};
    pib::InitType3Ring(ring);
    pib::DualRingPublisher publisher(ring);
    const auto latest = [&]() -> const pib::ControllerPair& {
        return ring.slots[ring.header.write_index];
    };
    constexpr uint64_t now = 1000;
    pib::ControllerPair raw{};
    std::memset(&raw, 0xa5, sizeof(raw)); // Include OEM bytes outside the interpreted fields.
    for (auto& h : raw.hand) h.type = h.confidence = 1;
    raw.hand[0].timestamp_ns = Tick(now + 50);
    raw.hand[1].timestamp_ns = Tick(now - 150);
    CHECK(publisher.Step(&raw, 1, nullptr, now, Tick(now)));
    CHECK(std::memcmp(&latest(), &raw, sizeof(raw)) == 0);
    raw.hand[0].timestamp_ns = UINT64_C(1600000000000000000); // Different epoch.
    const int32_t previous = ring.header.write_index;
    CHECK(publisher.Step(&raw, 2, nullptr, now + 1, Tick(now + 1)));
    CHECK(ring.header.write_index == previous + 1 && std::memcmp(&latest(), &raw, sizeof(raw)) == 0);

    pib::PibLivePoseShm live{};
    live.magic = pib::kLivePoseMagic;
    live.version = pib::kLivePoseVersion;
    live.active_mask = 1;
    live.frame_rx_boottime_ms = live.sample_boottime_ms = now;
    live.lease_until_boottime_ms = now + 20;
    for (auto& hand : live.hands) {
        hand.orientation_xyzw[3] = 1;
        hand.tracking_valid = 1;
    }
    CHECK(publisher.Step(&raw, 2, &live, now + 2, Tick(now + 2)));
    CHECK(publisher.virtual_mask() == 1 && latest().hand[0].type == 1);
    CHECK(std::memcmp(&latest().hand[1], &raw.hand[1], sizeof(raw.hand[1])) == 0);

    // Left releases while right is acquired: do not replay the frozen left slot.
    live.active_mask = 2;
    CHECK(publisher.Step(&raw, 2, &live, now + 3, Tick(now + 3)));
    CHECK(publisher.virtual_mask() == 2 && latest().hand[0].type == 0 && latest().hand[1].type == 1);
    CHECK(publisher.Step(&raw, 2, nullptr, now + 4, Tick(now + 4)));
    CHECK(publisher.virtual_mask() == 0 && latest().hand[0].type == 0 && latest().hand[1].type == 0);
    CHECK(!publisher.Step(&raw, 2, nullptr, now + 5, Tick(now + 5)));

    // First new stock slot resumes both hands even if the clock runs backwards.
    raw.hand[0].timestamp_ns = 1;
    raw.hand[1].timestamp_ns = Tick(now + 55);
    CHECK(publisher.Step(&raw, 3, nullptr, now + 6, Tick(now + 6)));
    CHECK(std::memcmp(&latest(), &raw, sizeof(raw)) == 0);
    const int32_t resumed = ring.header.write_index;
    CHECK(publisher.Step(&raw, 4, nullptr, now + 7, Tick(now + 7)));
    CHECK(ring.header.write_index == resumed + 1 && std::memcmp(&latest(), &raw, sizeof(raw)) == 0);

    // When no native slot exists at release there is nothing to quarantine.
    live.active_mask = 3;
    CHECK(publisher.Step(nullptr, 0, &live, now + 8, Tick(now + 8)));
    CHECK(publisher.Step(nullptr, 0, nullptr, now + 21, Tick(now + 21)));
    CHECK(publisher.Step(&raw, 5, nullptr, now + 22, Tick(now + 22)));
    CHECK(std::memcmp(&latest(), &raw, sizeof(raw)) == 0);
    std::puts("ring: exact native bytes across clock domains, per-hand frozen-slot handoff");
}

int64_t BootMs() {
    timespec t{};
    clock_gettime(CLOCK_BOOTTIME, &t);
    return t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

void CheckStockThread(void* proxy, void (*callback)(void*), int (*get)(void*, int, void*)) {
    auto start = reinterpret_cast<bool (*)(void*, const char*)>(dlsym(proxy, "pib_tracking_test_start"));
    auto stop = reinterpret_cast<void (*)()>(dlsym(proxy, "pib_tracking_test_stop"));
    CHECK(start && stop);
    if (!start || !stop) return;

    char path[] = "/data/local/tmp/pib_proxy_test/mailbox.XXXXXX";
    const int file = mkstemp(path);
    CHECK(file >= 0);
    if (file < 0) return;
    pib::PibLivePoseShm frame{};
    frame.magic = pib::kLivePoseMagic;
    frame.version = pib::kLivePoseVersion;
    frame.active_mask = 3;
    frame.frame_rx_boottime_ms = frame.sample_boottime_ms = BootMs();
    frame.lease_until_boottime_ms = frame.sample_boottime_ms + 1500;
    for (auto& hand : frame.hands) {
        hand.tracking_valid = 1;
        hand.orientation_xyzw[3] = 1;
        hand.position_m[0] = 1;
    }
    const bool written = write(file, &frame, sizeof(frame)) == sizeof(frame);
    close(file);
    CHECK(written);
    if (!written) { unlink(path); return; }

    // Aligned, local opaque storage; no real service or Binder object is constructed.
    // The real callback only takes its confirmed +0xda0 disabled fast path.
    alignas(16) unsigned char manager[0xdb0]{};
    pib::Type3Ring native{};
    pib::InitType3Ring(native);
    struct { const pib::Type3Ring* map; uint32_t reserved; int32_t bytes; } ring{&native, 0, sizeof(native)};
    auto* ring_ptr = &ring;
    std::memcpy(manager + 0x930, &ring_ptr, sizeof(ring_ptr));
    callback(manager);
    const bool running = start(manager, path);
    CHECK(running);
    if (running) {
        struct { void* vtable; int fd; int bytes; } out{nullptr, -1, 0};
        CHECK(get(manager, 3, &out) == 0 && out.fd >= 0 && out.bytes == 0x8fe8);
        if (out.fd >= 0) {
            void* read_map = mmap(nullptr, sizeof(native), PROT_READ, MAP_SHARED, out.fd, 0);
            CHECK(read_map != MAP_FAILED);
            if (read_map != MAP_FAILED) {
                const auto& public_ring = *static_cast<const pib::Type3Ring*>(read_map);
                const auto count = [&] { return __atomic_load_n(&public_ring.header.count, __ATOMIC_ACQUIRE); };
                const uint32_t begin = count();
                const int64_t t0 = BootMs();
                usleep(250000);
                const uint32_t end = count();
                const int64_t elapsed = BootMs() - t0;
                const auto idx = __atomic_load_n(&public_ring.header.write_index, __ATOMIC_ACQUIRE);
                CHECK(end >= begin + 20 && end <= begin + 40);
                CHECK(idx >= 0 && idx < 50);
                if (idx >= 0 && idx < 50) {
                    CHECK(public_ring.slots[idx].hand[0].type == 1 && public_ring.slots[idx].hand[1].type == 1);
                }
                CHECK(native.header.write_index == -1 && native.header.count == 0);
                std::printf("stock timed publisher: %u slots in %lld ms, native count=%u\n",
                            end - begin, static_cast<long long>(elapsed), native.header.count);
                munmap(read_map, sizeof(native));
            }
            const uint64_t tag = android_fdsan_create_owner_tag(
                ANDROID_FDSAN_OWNER_TYPE_UNIQUE_FD, reinterpret_cast<uintptr_t>(&out.fd));
            CHECK(android_fdsan_close_with_tag(out.fd, tag) == 0);
        }
        stop();
    }
    unlink(path);
}

void CheckLibrary(bool stock, const char* callback_reloc, const char* get_reloc) {
    void* proxy = dlopen("libpvrtrackingservice.so", RTLD_NOW | RTLD_GLOBAL);
    CHECK(proxy != nullptr);
    if (!proxy) { std::fprintf(stderr, "dlopen proxy: %s\n", dlerror()); return; }
    void* origin = dlopen("libpvrtrackingservice_orig.so", RTLD_NOW | RTLD_NOLOAD);
    CHECK(origin && origin != proxy);
    if (!origin) { std::fprintf(stderr, "dlopen orig: %s\n", dlerror()); return; }
    const auto inspect = [&](const char* name, const char* offset) -> void* {
        void* original = dlsym(origin, name);
        void* shim = dlsym(proxy, name);
        Dl_info info{}, other{};
        CHECK(original && shim && original != shim);
        if (!original || !shim || !dladdr(original, &info) || !dladdr(shim, &other)) {
            CHECK(false);
            return nullptr;
        }
        std::printf("%s: original=%s proxy=%s\n", name, info.dli_fname, other.dli_fname);
        if (offset) {
            const uintptr_t addr = reinterpret_cast<uintptr_t>(info.dli_fbase) +
                std::strtoull(offset, nullptr, 16);
            void* bound = *reinterpret_cast<void* const*>(addr);
            CHECK(bound == shim);
            std::printf("JUMP_SLOT +%s: %s\n", offset, bound == shim ? "proxy" : "not proxy");
            return bound == shim ? bound : nullptr;
        }
        return shim;
    };
    inspect(PIB_STOCK_CTOR, nullptr);
    inspect(PIB_STOCK_INTERFACE, nullptr);
    auto callback = inspect(PIB_STOCK_CALLBACK, callback_reloc);
    auto getter = inspect(PIB_STOCK_GET_RING, get_reloc);
    if (stock) {
        if (callback && getter) CheckStockThread(proxy, reinterpret_cast<void (*)(void*)>(callback),
            reinterpret_cast<int (*)(void*, int, void*)>(getter));
        return;
    }

    // A deliberately tiny object and a different Build ID: offset-based
    // access or accidentally enabling the worker here would be a test bug.
    int value = 0;
    auto ctor = reinterpret_cast<void (*)(int*)>(dlsym(proxy, PIB_STOCK_CTOR));
    auto as_interface = reinterpret_cast<pib::SpAbiResult (*)(void*)>(dlsym(proxy, PIB_STOCK_INTERFACE));
    auto internal = reinterpret_cast<int (*)(int*)>(dlsym(origin, "pib_fixture_internal"));
    CHECK(ctor && as_interface && internal);
    if (!ctor || !as_interface || !internal) return;
    ctor(&value);
    CHECK(value == 31);
    CHECK(as_interface(&value).pointer == &value);
    CHECK(internal(&value) == 35 && value == 32);
    std::puts("fixture: ctor/asInterface sret, internal callback/getter, Build-ID mismatch pass-through");
}

} // namespace

int main(int argc, char** argv) {
    if (argc == 1) {
        CheckPublisher();
        CheckNativeHandoff();
    } else if (argc == 4 && (std::strcmp(argv[1], "stock") == 0 || std::strcmp(argv[1], "fixture") == 0))
        CheckLibrary(std::strcmp(argv[1], "stock") == 0, argv[2], argv[3]);
    else return 2;
    std::printf("%d/%d checks passed\n", checks - failed, checks);
    return failed != 0;
}
