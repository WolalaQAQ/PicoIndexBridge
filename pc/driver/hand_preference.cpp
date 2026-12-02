#include "hand_preference.hpp"
#include <windows.h>
#include <array>
#include <atomic>
#include <cstring>
#include <mutex>

namespace pib {
namespace {
bool Matches(const vr::PropertyRead_t& item, const char* text) {
    const auto bytes = std::strlen(text) + 1;
    return item.eError == vr::TrackedProp_Success && item.unTag == vr::k_unStringPropertyTag &&
        item.unRequiredBufferSize == bytes && bytes <= item.unBufferSize && !std::memcmp(item.pvBuffer, text, bytes);
}
int VirtualDesktopHand(vr::IVRProperties& p, vr::PropertyContainerHandle_t c) {
    int32_t device_class = 0;
    char system[32]{}, kind[32]{}, serial[16]{};
    vr::PropertyRead_t batch[]{
        {vr::Prop_DeviceClass_Int32, &device_class, sizeof(device_class)},
        {vr::Prop_ActualTrackingSystemName_String, system, sizeof(system)},
        {vr::Prop_ControllerType_String, kind, sizeof(kind)},
        {vr::Prop_SerialNumber_String, serial, sizeof(serial)}
    };
    if (p.ReadPropertyBatch(c, batch, 4) != vr::TrackedProp_Success || batch[0].eError ||
        batch[0].unTag != vr::k_unInt32PropertyTag || batch[0].unRequiredBufferSize != sizeof(device_class) ||
        device_class != vr::TrackedDeviceClass_Controller || !Matches(batch[1], "VirtualDesktop") ||
        !Matches(batch[2], "vd_hand_controller")) return 0;
    if (Matches(batch[3], "HANDL")) return 1;
    if (Matches(batch[3], "HANDR")) return 2;
    return 0;
}
constexpr auto priority = vr::Prop_ControllerHandSelectionPriority_Int32;
vr::ETrackedPropertyError ReadPriority(vr::IVRProperties& p, uint64_t c, int32_t& value) {
    vr::PropertyRead_t read{priority, &value, sizeof(value)};
    auto error = p.ReadPropertyBatch(c, &read, 1);
    if (error) return error;
    if (read.eError) return read.eError;
    return read.unTag == vr::k_unInt32PropertyTag && read.unRequiredBufferSize == sizeof(value)
        ? vr::TrackedProp_Success : vr::TrackedProp_WrongDataType;
}
bool WritePriority(vr::IVRProperties& p, uint64_t c, int32_t value, bool erase = false) {
    vr::PropertyWrite_t item{};
    item.prop = priority;
    item.writeType = erase ? vr::PropertyWrite_Erase : vr::PropertyWrite_Set;
    item.pvBuffer = &value;
    item.unBufferSize = sizeof(value);
    item.unTag = vr::k_unInt32PropertyTag;
    return p.WritePropertyBatch(c, &item, 1) == vr::TrackedProp_Success && item.eError == vr::TrackedProp_Success;
}
}
void HandPreference::Update(vr::IVRProperties& properties, bool enabled) {
    for (unsigned i = 0; i < vr::k_unMaxTrackedDeviceCount; ++i) {
        auto& saved = saved_[i];
        if (!enabled && !saved.container) continue;
        const auto c = properties.TrackedDeviceToPropertyContainer(i);
        if (!c) continue;
        const int side = VirtualDesktopHand(properties, c);
        if (!side) continue;
        if (saved.container != c || saved.side != side) saved = {};
        if (!enabled && !saved.container) continue;
        if (enabled && saved.container) continue;
        int32_t current = 0;
        const auto error = ReadPriority(properties, c, current);
        if (error != vr::TrackedProp_Success && error != vr::TrackedProp_UnknownProperty) continue;
        if (enabled) {
            if (current != 100 && WritePriority(properties, c, 100))
                saved = {c, side, current, error == vr::TrackedProp_UnknownProperty};
        } else {
            // Another driver may have changed the value after our write.
            if (current == 100 && !WritePriority(properties, c, saved.baseline, saved.absent)) continue;
            saved = {};
        }
    }
}

namespace {
enum class CleanEligibility : uint8_t { Unknown, Eligible, Ineligible };

// Positively identify only Valve's driver_oculus Touch controllers (known to skip
// TrackedDevicePoseUpdated when m_bConnected flips false), distinguishing
// not-yet-populated properties from a verified nonmatch.
CleanEligibility ClassifyStaleCleanCandidate(vr::IVRProperties& p, vr::PropertyContainerHandle_t c) {
    int32_t device_class = 0;
    char system[128]{}, kind[128]{};
    vr::PropertyRead_t batch[]{
        {vr::Prop_DeviceClass_Int32, &device_class, sizeof(device_class)},
        {vr::Prop_TrackingSystemName_String, system, sizeof(system)},
        {vr::Prop_ControllerType_String, kind, sizeof(kind)},
    };
    if (p.ReadPropertyBatch(c, batch, 3) != vr::TrackedProp_Success) return CleanEligibility::Unknown;
    if (batch[0].eError) return CleanEligibility::Unknown;
    if (batch[0].unTag != vr::k_unInt32PropertyTag || batch[0].unRequiredBufferSize != sizeof(device_class)) {
        return CleanEligibility::Ineligible;
    }
    if (device_class != vr::TrackedDeviceClass_Controller) return CleanEligibility::Ineligible;
    if (batch[1].eError == vr::TrackedProp_BufferTooSmall) return CleanEligibility::Ineligible;
    if (batch[1].eError) return CleanEligibility::Unknown;
    if (batch[1].unTag != vr::k_unStringPropertyTag) return CleanEligibility::Ineligible;
    if (!Matches(batch[1], "oculus")) return CleanEligibility::Ineligible;
    if (batch[2].eError == vr::TrackedProp_BufferTooSmall) return CleanEligibility::Ineligible;
    if (batch[2].eError) return CleanEligibility::Unknown;
    if (batch[2].unTag != vr::k_unStringPropertyTag) return CleanEligibility::Ineligible;
    return Matches(batch[2], "oculus_touch") ? CleanEligibility::Eligible : CleanEligibility::Ineligible;
}

static_assert(sizeof(void*) == 8);
constexpr uint64_t kPoseClosed = uint64_t{1} << 63;
std::atomic<uint64_t> pose_gate{kPoseClosed};
PoseObserver* active_pose_observer = nullptr;
bool pose_attempted = false;
struct PoseTable {
    void** slots = nullptr;
    std::atomic<void*> original{nullptr};
};
PoseTable pose_tables[3];
unsigned pose_table_count = 0;

struct PoseCallback {
    bool admitted = false;
    PoseCallback() {
        auto state = pose_gate.load(std::memory_order_acquire);
        while (!(state & kPoseClosed)) {
            if (pose_gate.compare_exchange_weak(state, state + 1, std::memory_order_acq_rel, std::memory_order_acquire)) {
                admitted = true;
                return;
            }
        }
    }
    ~PoseCallback() {
        if (admitted) pose_gate.fetch_sub(1, std::memory_order_release);
    }
};

template<unsigned N>
void PoseUpdatedWrapper(void* self, uint32_t device_index, const vr::DriverPose_t& pose, uint32_t pose_size) {
    const PoseCallback callback;
    const auto original = reinterpret_cast<StaleControllerCleaner::PoseUpdateFn>(
        pose_tables[N].original.load(std::memory_order_acquire));
    if (callback.admitted && device_index < vr::k_unMaxTrackedDeviceCount) {
        active_pose_observer->ForwardAndRecord(device_index, self, original, pose, pose_size);
        return;
    }
    original(self, device_index, pose, pose_size);
}

const std::array<void*, 3> pose_wrappers = {
    reinterpret_cast<void*>(&PoseUpdatedWrapper<0>),
    reinterpret_cast<void*>(&PoseUpdatedWrapper<1>),
    reinterpret_cast<void*>(&PoseUpdatedWrapper<2>),
};

bool PreparePoseTable(PoseTable& table, void** slots) {
    MEMORY_BASIC_INFORMATION image{};
    if (!VirtualQuery(slots, &image, sizeof(image)) || image.Type != MEM_IMAGE || image.State != MEM_COMMIT ||
        (image.Protect & PAGE_GUARD) || (image.Protect & PAGE_NOACCESS)) return false;
    const auto end = reinterpret_cast<uintptr_t>(image.BaseAddress) + image.RegionSize;
    if (end - reinterpret_cast<uintptr_t>(slots) < 2 * sizeof(void*)) return false;
    auto target = static_cast<void* volatile*>(slots)[1];
    MEMORY_BASIC_INFORMATION code{};
    // Require the target to reside in vrserver's own image (same AllocationBase as the vtable),
    // never chaining into an unpinned third-party driver DLL that could unload before shutdown.
    if (!VirtualQuery(target, &code, sizeof(code)) || code.AllocationBase != image.AllocationBase ||
        code.State != MEM_COMMIT || (code.Protect & PAGE_GUARD) ||
        !(code.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)))
        return false;
    table.slots = slots;
    table.original.store(target, std::memory_order_release);
    return true;
}

bool ExchangePoseSlot(unsigned index, bool install) {
    auto& t = pose_tables[index];
    if (!t.slots) return false;
    DWORD old = 0;
    if (!VirtualProtect(t.slots + 1, sizeof(void*), PAGE_READWRITE, &old)) return false;
    auto original = t.original.load(std::memory_order_acquire);
    auto expected = install ? original : pose_wrappers[index];
    auto desired = install ? pose_wrappers[index] : original;
    const bool success = InterlockedCompareExchangePointer(t.slots + 1, desired, expected) == expected;
    DWORD ignored = 0;
    return VirtualProtect(t.slots + 1, sizeof(void*), old, &ignored) && success;
}
} // namespace

bool PoseObserver::Start(vr::IVRDriverContext* context) {
    if (pose_attempted || !context) return false;
    pose_attempted = true;
    unsigned count = 0;
    for (const char* version : {"IVRServerDriverHost_006", "IVRServerDriverHost_005", "IVRServerDriverHost_004"}) {
        vr::EVRInitError error{};
        auto object = static_cast<void***>(context->GetGenericInterface(version, &error));
        if (!object || error) continue;
        bool duplicate = false;
        for (unsigned i = 0; i < count; ++i) duplicate |= pose_tables[i].slots == *object;
        if (duplicate) continue;
        if (!PreparePoseTable(pose_tables[count], *object)) continue;
        ++count;
    }
    HMODULE module = nullptr;
    if (!count || !GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_PIN | GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
                                      reinterpret_cast<LPCWSTR>(&pose_gate), &module)) return false;
    for (unsigned i = 0; i < count; ++i) {
        if (!ExchangePoseSlot(i, true)) {
            for (unsigned j = 0; j <= i; ++j) ExchangePoseSlot(j, false);
            return false;
        }
    }
    for (unsigned i = 0; i < count; ++i) {
        if (static_cast<void* volatile*>(pose_tables[i].slots)[1] != pose_wrappers[i]) {
            for (unsigned j = 0; j < count; ++j) ExchangePoseSlot(j, false);
            return false;
        }
    }
    pose_table_count = count;
    active_pose_observer = this;
    pose_gate.store(0, std::memory_order_release);
    return true;
}

void PoseObserver::Stop() {
    pose_gate.fetch_or(kPoseClosed, std::memory_order_acq_rel);
    while (pose_gate.load(std::memory_order_acquire) != kPoseClosed) Sleep(0);
    // Restore any vtable slots still pointing directly to PIB; if another driver chained on top,
    // CAS safely leaves the chain intact and our pinned wrapper passes straight through to vrserver.
    for (unsigned i = 0; i < pose_table_count; ++i) ExchangePoseSlot(i, false);
    active_pose_observer = nullptr;
    for (unsigned i = 0; i < vr::k_unMaxTrackedDeviceCount; ++i) {
        std::lock_guard guard(device_locks_[i]);
        const uint64_t next_gen = devices_[i].generation + 1;
        devices_[i] = {};
        devices_[i].generation = next_gen;
    }
}

void PoseObserver::ForwardAndRecord(uint32_t device_index, void* host, StaleControllerCleaner::PoseUpdateFn original,
                                    const vr::DriverPose_t& pose, uint32_t pose_size) {
    if (device_index >= vr::k_unMaxTrackedDeviceCount) {
        original(host, device_index, pose, pose_size);
        return;
    }
    std::lock_guard guard(device_locks_[device_index]);
    original(host, device_index, pose, pose_size);
    const DWORD error = GetLastError();
    auto& entry = devices_[device_index];
    const uint64_t next_gen = entry.generation + 1;
    // Only dereference pose after validating its size; if the driver itself reported
    // disconnect, clear the retained host entry immediately.
    if (pose_size == sizeof(vr::DriverPose_t) && !pose.deviceIsConnected) {
        entry = {};
        entry.generation = next_gen;
    } else {
        entry.host = host;
        entry.original = original;
        entry.pose_size = pose_size;
        entry.last_update_ms = GetTickCount64();
        entry.generation = next_gen;
    }
    SetLastError(error);
}

void PoseObserver::Record(uint32_t device_index, void* host, StaleControllerCleaner::PoseUpdateFn original,
                          uint32_t pose_size, uint64_t now_ms) {
    if (device_index >= vr::k_unMaxTrackedDeviceCount) return;
    std::lock_guard guard(device_locks_[device_index]);
    auto& entry = devices_[device_index];
    entry.host = host;
    entry.original = original;
    entry.pose_size = pose_size;
    entry.last_update_ms = now_ms;
    ++entry.generation;
}

bool PoseObserver::Lookup(uint32_t device_index, StaleControllerCleaner::ObservedPose& out) const {
    if (device_index >= vr::k_unMaxTrackedDeviceCount) return false;
    std::lock_guard guard(device_locks_[device_index]);
    const auto& entry = devices_[device_index];
    if (!entry.host || !entry.original) return false;
    out = entry;
    return true;
}

void PoseObserver::Invalidate(uint32_t device_index) {
    if (device_index >= vr::k_unMaxTrackedDeviceCount) return;
    std::lock_guard guard(device_locks_[device_index]);
    const uint64_t next_gen = devices_[device_index].generation + 1;
    devices_[device_index] = {};
    devices_[device_index].generation = next_gen;
}

bool PoseObserver::DisconnectIfStale(uint32_t device_index, void* own_host, uint64_t expected_generation,
                                     uint64_t now_ms, uint64_t min_stale_ms, const vr::DriverPose_t& pose) {
    if (device_index >= vr::k_unMaxTrackedDeviceCount) return false;
    std::lock_guard guard(device_locks_[device_index]);
    const auto& entry = devices_[device_index];
    if (!entry.host || !entry.original || entry.host == own_host ||
        entry.pose_size != sizeof(vr::DriverPose_t) || entry.generation != expected_generation ||
        now_ms < entry.last_update_ms || now_ms - entry.last_update_ms < min_stale_ms) {
        return false;
    }
    entry.original(entry.host, device_index, pose, entry.pose_size);
    return true;
}

void StaleControllerCleaner::Update(vr::IVRProperties& properties,
                                    const vr::TrackedDevicePose_t (&poses)[vr::k_unMaxTrackedDeviceCount],
                                    bool knuckles_connected, uint64_t knuckles_last_update_ms,
                                    uint64_t now_ms, void* own_host,
                                    LookupFn lookup, InvalidateFn invalidate,
                                    DisconnectIfStaleFn disconnect_if_stale, OnClearedFn on_cleared, void* ctx) {
    for (unsigned i = 0; i < vr::k_unMaxTrackedDeviceCount; ++i) {
        auto& slot = slots_[i];
        if (!poses[i].bDeviceIsConnected) {
            if (slot.was_connected && invalidate) invalidate(ctx, i);
            slot = {};
            continue;
        }
        slot.was_connected = true;
        const auto c = properties.TrackedDeviceToPropertyContainer(i);
        if (!c) continue;
        if (slot.container != c) {
            if (slot.container != 0 && invalidate) invalidate(ctx, i);
            slot.container = c;
            slot.eligibility = Eligibility::Unknown;
            slot.observed_generation = 0;
            slot.knuckles_advancing_since_ms = 0;
            slot.last_knuckles_update_ms = 0;
            slot.last_disconnect_ms = 0;
            slot.attempts = 0;
        }
        if (!knuckles_connected) {
            slot.observed_generation = 0;
            slot.knuckles_advancing_since_ms = 0;
            slot.last_knuckles_update_ms = 0;
            slot.last_disconnect_ms = 0;
            slot.attempts = 0;
            continue;
        }
        if (slot.eligibility == Eligibility::Unknown) {
            const auto cls = ClassifyStaleCleanCandidate(properties, c);
            slot.eligibility = cls == CleanEligibility::Eligible ? Eligibility::Eligible
                             : cls == CleanEligibility::Ineligible ? Eligibility::Ineligible
                             : Eligibility::Unknown;
        }
        if (slot.eligibility != Eligibility::Eligible) continue;
        ObservedPose obs{};
        if (!lookup || !lookup(ctx, i, obs)) continue;
        if (!obs.host || !obs.original || obs.host == own_host || obs.pose_size != sizeof(vr::DriverPose_t)) continue;
        if (slot.observed_generation != obs.generation) {
            slot.observed_generation = obs.generation;
            slot.knuckles_advancing_since_ms = 0;
            slot.last_knuckles_update_ms = 0;
            slot.last_disconnect_ms = 0;
            slot.attempts = 0;
        }
        // Track an unbroken interval of advancing Knuckles pose updates strictly after the
        // Oculus device's last update; any gap > kMaxKnucklesGapMs (e.g. a process-wide stall)
        // resets the interval so a single post-stall Knuckles frame cannot disconnect a live Touch controller.
        if (knuckles_last_update_ms > obs.last_update_ms) {
            if (slot.last_knuckles_update_ms == 0 ||
                knuckles_last_update_ms < slot.last_knuckles_update_ms ||
                knuckles_last_update_ms - slot.last_knuckles_update_ms > kMaxKnucklesGapMs) {
                slot.knuckles_advancing_since_ms = knuckles_last_update_ms;
                slot.last_knuckles_update_ms = knuckles_last_update_ms;
            } else if (knuckles_last_update_ms > slot.last_knuckles_update_ms) {
                slot.last_knuckles_update_ms = knuckles_last_update_ms;
            }
        }
        const bool stale_wall = now_ms >= obs.last_update_ms && now_ms - obs.last_update_ms >= kStalePoseMs;
        const bool knuckles_unbroken = slot.knuckles_advancing_since_ms != 0 &&
                                       slot.last_knuckles_update_ms >= slot.knuckles_advancing_since_ms &&
                                       slot.last_knuckles_update_ms - slot.knuckles_advancing_since_ms >= kStalePoseMs;
        if (!stale_wall || !knuckles_unbroken) continue;
        if (slot.attempts >= kMaxDisconnectAttempts) continue;
        if (slot.last_disconnect_ms != 0 && now_ms >= slot.last_disconnect_ms &&
            now_ms - slot.last_disconnect_ms < kRetryDisconnectMs) continue;
        vr::DriverPose_t disconnected{};
        disconnected.qWorldFromDriverRotation = {1.0, 0.0, 0.0, 0.0};
        disconnected.qDriverFromHeadRotation = {1.0, 0.0, 0.0, 0.0};
        disconnected.qRotation = {1.0, 0.0, 0.0, 0.0};
        disconnected.result = vr::TrackingResult_Uninitialized;
        disconnected.poseIsValid = false;
        disconnected.deviceIsConnected = false;
        if (disconnect_if_stale &&
            disconnect_if_stale(ctx, i, own_host, obs.generation, now_ms, kStalePoseMs, disconnected)) {
            slot.last_disconnect_ms = now_ms;
            ++slot.attempts;
            if (on_cleared) on_cleared(ctx, i);
        }
    }
}
}
