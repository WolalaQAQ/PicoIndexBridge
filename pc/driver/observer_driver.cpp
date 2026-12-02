#include "hand_preference.hpp"
#include "input_capture.hpp"
#include <windows.h>
#include <chrono>
#include <cstdio>
#include <cstring>

namespace {
class Observer final : public vr::IServerTrackedDeviceProvider {
    struct Device {
        bool connected = false;
        vr::PropertyContainerHandle_t container = 0;
        char serial[64]{};
        int32_t role = 0;
    };
    Device devices_[vr::k_unMaxTrackedDeviceCount]{};
    vr::IVRProperties* properties_ = nullptr;
    vr::IVRServerDriverHost* host_ = nullptr;
    vr::IVRDriverLog* log_ = nullptr;
    HANDLE mapping_ = nullptr;
    PibSteamVrInputSnapshot* shared_ = nullptr;
    pib::InputCapture capture_;
    pib::HandPreference preference_;
    pib::PoseObserver pose_observer_;
    pib::StaleControllerCleaner stale_cleaner_;
    std::chrono::steady_clock::time_point next_frame_{};
    uint64_t next_refresh_ = 0;
    bool any_previous_ = false;
    bool pose_hooked_ = false;

    Device Identify(unsigned index) const {
        Device d;
        d.connected = true;
        vr::CVRPropertyHelpers p(properties_);
        d.container = p.TrackedDeviceToPropertyContainer(index);
        if (!d.container || p.GetInt32Property(d.container, vr::Prop_DeviceClass_Int32) != vr::TrackedDeviceClass_Controller ||
            p.GetStringProperty(d.container, vr::Prop_TrackingSystemName_String) != "lighthouse" ||
            p.GetStringProperty(d.container, vr::Prop_ControllerType_String) != "knuckles") return d;
        const auto serial = p.GetStringProperty(d.container, vr::Prop_SerialNumber_String);
        if (serial.size() >= sizeof(d.serial)) return d;
        std::memcpy(d.serial, serial.c_str(), serial.size() + 1);
        d.role = p.GetInt32Property(d.container, vr::Prop_ControllerRoleHint_Int32);
        return d;
    }
public:
    vr::EVRInitError Init(vr::IVRDriverContext* context) override {
        properties_ = static_cast<vr::IVRProperties*>(context->GetGenericInterface(vr::IVRProperties_Version));
        host_ = static_cast<vr::IVRServerDriverHost*>(context->GetGenericInterface(vr::IVRServerDriverHost_Version));
        log_ = static_cast<vr::IVRDriverLog*>(context->GetGenericInterface(vr::IVRDriverLog_Version));
        if (!properties_ || !host_ || !log_) return vr::VRInitError_Init_InterfaceNotFound;
        mapping_ = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                      sizeof(*shared_), PIB_SVR_INPUT_SECTION);
        if (!mapping_) return vr::VRInitError_Driver_Failed;
        shared_ = static_cast<PibSteamVrInputSnapshot*>(MapViewOfFile(mapping_, FILE_MAP_WRITE, 0, 0, sizeof(*shared_)));
        if (!shared_ || !capture_.Start(context)) {
            log_->Log("PIB observer: shared memory or driver input unavailable");
            Cleanup();
            return vr::VRInitError_Driver_Failed;
        }
        pose_hooked_ = pose_observer_.Start(context);
        log_->Log(pose_hooked_
            ? "PIB observer: capturing controller components (stale controller cleanup active)"
            : "PIB observer: capturing controller components (pose hook unavailable)");
        return vr::VRInitError_None;
    }
    void RunFrame() override {
        const auto frame_time = std::chrono::steady_clock::now();
        if (frame_time < next_frame_) return;
        next_frame_ = frame_time + std::chrono::milliseconds(4);
        const auto now = GetTickCount64();
        const bool refresh = now >= next_refresh_;
        if (refresh) next_refresh_ = now + 1000;
        vr::TrackedDevicePose_t poses[vr::k_unMaxTrackedDeviceCount]{};
        host_->GetRawTrackedDevicePoses(0, poses, vr::k_unMaxTrackedDeviceCount);
        PibSteamVrInputSnapshot snap{};
        snap.magic = PIB_SVR_INPUT_MAGIC;
        snap.version = PIB_SVR_INPUT_VERSION;
        snap.vrserver_pid = GetCurrentProcessId();
        snap.heartbeat_ms = now;
        for (unsigned i = 0; i < vr::k_unMaxTrackedDeviceCount; ++i) {
            auto& device = devices_[i];
            if (!poses[i].bDeviceIsConnected) {
                if (device.connected && device.serial[0]) capture_.ClearContainerState(device.container);
                device.connected = false;
                continue;
            }
            if (!device.connected || refresh) device = Identify(i);
            if (!device.serial[0] || snap.controller_count == PIB_SVR_MAX_CONTROLLERS) continue;
            auto& out = snap.controllers[snap.controller_count++];
            capture_.ReadContainerState(device.container, out);
            std::memcpy(out.serial, device.serial, sizeof(out.serial));
            out.connected = 1;
            out.tracked_device_index = i;
            out.role_hint = device.role;
        }
        pib::WriteSteamVrSnapshot(*shared_, snap);
        const bool any = snap.controller_count != 0;
        if (refresh || any != any_previous_) preference_.Update(*properties_, any);
        if (pose_hooked_) {
            uint64_t knuckles_last_update_ms = 0;
            for (unsigned i = 0; i < snap.controller_count; ++i) {
                pib::StaleControllerCleaner::ObservedPose kobs{};
                if (pose_observer_.Lookup(snap.controllers[i].tracked_device_index, kobs) &&
                    kobs.last_update_ms > knuckles_last_update_ms) {
                    knuckles_last_update_ms = kobs.last_update_ms;
                }
            }
            stale_cleaner_.Update(*properties_, poses, any, knuckles_last_update_ms, now, host_,
                [](void* ctx, uint32_t dev, pib::StaleControllerCleaner::ObservedPose& out) {
                    return static_cast<Observer*>(ctx)->pose_observer_.Lookup(dev, out);
                },
                [](void* ctx, uint32_t dev) {
                    static_cast<Observer*>(ctx)->pose_observer_.Invalidate(dev);
                },
                [](void* ctx, uint32_t dev, void* own_host, uint64_t expected_gen, uint64_t now_ms,
                   uint64_t min_stale_ms, const vr::DriverPose_t& pose) {
                    return static_cast<Observer*>(ctx)->pose_observer_.DisconnectIfStale(
                        dev, own_host, expected_gen, now_ms, min_stale_ms, pose);
                },
                [](void* ctx, uint32_t dev) {
                    auto* self = static_cast<Observer*>(ctx);
                    if (self->log_) {
                        char msg[96];
                        std::snprintf(msg, sizeof(msg), "PIB observer: cleared stale oculus_touch controller device=%u", dev);
                        self->log_->Log(msg);
                    }
                }, this);
        }
        any_previous_ = any;
    }
    void Cleanup() override {
        if (shared_) pib::WriteSteamVrSnapshot(*shared_, {});
        if (properties_) preference_.Update(*properties_, false);
        pose_observer_.Stop();
        pose_hooked_ = false;
        capture_.Stop();
        if (shared_) UnmapViewOfFile(shared_);
        if (mapping_) CloseHandle(mapping_);
        shared_ = nullptr;
        mapping_ = nullptr;
    }
    const char* const* GetInterfaceVersions() override { return vr::k_InterfaceVersions; }
    bool ShouldBlockStandbyMode() override { return false; }
    void EnterStandby() override {}
    void LeaveStandby() override {}
};
}
extern "C" __declspec(dllexport) void* HmdDriverFactory(const char* name, int* error) {
    if (name && !std::strcmp(name, vr::IServerTrackedDeviceProvider_Version)) {
        static Observer driver;
        if (error) *error = vr::VRInitError_None;
        return &driver;
    }
    if (error) *error = vr::VRInitError_Init_InterfaceNotFound;
    return nullptr;
}
