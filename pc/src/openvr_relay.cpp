#include "pib/openvr_relay.hpp"
#include <algorithm>
#include <cmath>
#include <cstring>
#ifdef PIB_WITH_OPENVR
#include <windows.h>
#include <openvr_capi.h>
#include <nlohmann/json.hpp>
#include <filesystem>
#include <fstream>
#endif

namespace pib {
bool ApplySteamVrObserverInput(const PibSteamVrInputSnapshot& snap, uint64_t now, LighthouseControllerSample& s) {
    if (snap.magic != PIB_SVR_INPUT_MAGIC || snap.version != PIB_SVR_INPUT_VERSION ||
        !snap.heartbeat_ms || now < snap.heartbeat_ms || now - snap.heartbeat_ms > 2000 ||
        snap.controller_count > PIB_SVR_MAX_CONTROLLERS || s.serial.empty()) return false;
    for (unsigned i = 0; i < snap.controller_count; ++i) {
        const auto& c = snap.controllers[i];
        if (!c.connected || s.serial.size() >= sizeof(c.serial) || c.serial[s.serial.size()] ||
            std::memcmp(s.serial.data(), c.serial, s.serial.size())) continue;
        if (!c.bool_known && !c.scalar_known) return false;
        const auto pressed = [&](unsigned bit) { return (c.bool_values & c.bool_known & (1u << bit)) != 0; };
        const auto scalar = [&](unsigned index) { return c.scalar_known & (1u << index) ? c.scalars[index] : 0.f; };
        s.a_click = pressed(PIB_SVR_A_CLICK);
        s.a_touch = pressed(PIB_SVR_A_TOUCH);
        s.b_click = pressed(PIB_SVR_B_CLICK);
        s.b_touch = pressed(PIB_SVR_B_TOUCH);
        s.system_click = pressed(PIB_SVR_SYSTEM_CLICK);
        s.system_touch = pressed(PIB_SVR_SYSTEM_TOUCH);
        s.trigger_click = pressed(PIB_SVR_TRIGGER_CLICK);
        s.trigger_touch = pressed(PIB_SVR_TRIGGER_TOUCH);
        s.thumbstick_click = pressed(PIB_SVR_THUMBSTICK_CLICK);
        s.thumbstick_touch = pressed(PIB_SVR_THUMBSTICK_TOUCH);
        s.trackpad_touch = pressed(PIB_SVR_TRACKPAD_TOUCH);
        s.trackpad_touch_known = (c.bool_known & (1u << PIB_SVR_TRACKPAD_TOUCH)) != 0;
        s.trackpad_click = pressed(PIB_SVR_TRACKPAD_CLICK);
        s.grip_touch = pressed(PIB_SVR_GRIP_TOUCH);
        s.trigger = scalar(PIB_SVR_TRIGGER);
        s.trackpad_force = scalar(PIB_SVR_TRACKPAD_FORCE);
        s.pad_x = scalar(PIB_SVR_TRACKPAD_X);
        s.pad_y = scalar(PIB_SVR_TRACKPAD_Y);
        s.stick_x = scalar(PIB_SVR_THUMBSTICK_X);
        s.stick_y = scalar(PIB_SVR_THUMBSTICK_Y);
        s.grip_value = scalar(PIB_SVR_GRIP_VALUE);
        s.grip_force = scalar(PIB_SVR_GRIP_FORCE);
        for (unsigned j = 0; j < s.finger_curl.size(); ++j) s.finger_curl[j] = scalar(PIB_SVR_FINGER_INDEX + j);
        s.input_known = true;
        return true;
    }
    return false;
}

bool SteamVrHmdFreshness::PushReference(FollowSlamAligner& aligner, uint64_t now_ms,
                                        const std::optional<OpenVrHmdSample>& hmd, const Pose3& slam,
                                        bool slam_valid, bool system_ui) {
    if (hmd && hmd->tracking_valid && slam_valid) {
        const bool fresh = CanPair(now_ms, hmd->world_from_head, slam, system_ui);
        if (fresh || !aligner.IsLocked()) {
            aligner.PushTrackerPose({hmd->pose_host_sec, hmd->world_from_head, hmd->ang_vel.norm()});
            return true;
        }
    }
    aligner.ClearTrackerHistory(); // A missing pair coasts without changing the locked transform.
    return false;
}

bool SteamVrHmdFreshness::CanPair(uint64_t now_ms, const Pose3& standing, const Pose3& slam, bool system_ui) {
    if (!last_standing_ || (standing.p - last_standing_->p).norm() >= 1e-6 ||
        Quat::AngleRad(standing.q, last_standing_->q) >= 1e-6) {
        last_standing_ = standing;
        slam_at_change_ = slam;
        last_change_ms_ = now_ms;
        frozen_ = false;
        return true;
    }
    const bool slam_moved = (slam.p - slam_at_change_.p).norm() > 0.002 ||
                            Quat::AngleRad(slam.q, slam_at_change_.q) > 0.00872664626; // 0.5 degrees
    if (slam_moved && now_ms - last_change_ms_ >= 100) frozen_ = true;
    // Don't fit a divergent pair during the confirmation window. Once confirmed,
    // even returning to the original SLAM pose cannot thaw a stalled stream.
    return !system_ui && !slam_moved && !frozen_;
}

Pose3 Pose3FromOpenVrMatrix34(const float m[3][4]) {
    Quat q;
    const double trace = m[0][0] + m[1][1] + m[2][2];
    if (trace > 0) {
        const double s = 2 * std::sqrt(1 + trace);
        q = {s / 4, (m[2][1]-m[1][2])/s, (m[0][2]-m[2][0])/s, (m[1][0]-m[0][1])/s};
    } else {
        // Start with the largest diagonal component; stable even at 180 degrees.
        int i = m[1][1] > m[0][0] ? 1 : 0;
        if (m[2][2] > m[i][i]) i = 2;
        const int j = (i+1)%3, k = (i+2)%3;
        const double s = 2 * std::sqrt(1.0 + m[i][i] - m[j][j] - m[k][k]);
        double xyz[3];
        xyz[i] = s/4;
        xyz[j] = (m[i][j]+m[j][i])/s;
        xyz[k] = (m[i][k]+m[k][i])/s;
        q = {(m[k][j]-m[j][k])/s, xyz[0], xyz[1], xyz[2]};
    }
    return {q.normalized(), {m[0][3], m[1][3], m[2][3]}};
}

#ifdef PIB_WITH_OPENVR
namespace {
namespace fs = std::filesystem;
using json = nlohmann::json;
constexpr char kSet[] = "/actions/pib";
constexpr const char* kHands[] = {"/user/hand/left", "/user/hand/right"};
struct Binding { const char *name, *type, *source, *mode, *slot; };
constexpr Binding kBindings[] = {
    {"a_click","boolean","a","button","click"}, {"a_touch","boolean","a","button","touch"},
    {"b_click","boolean","b","button","click"}, {"b_touch","boolean","b","button","touch"},
    {"trigger_click","boolean","trigger","trigger","click"}, {"trigger_touch","boolean","trigger","trigger","touch"},
    {"trigger","vector1","trigger","trigger","pull"},
    {"thumbstick_click","boolean","thumbstick","joystick","click"},
    {"thumbstick_touch","boolean","thumbstick","joystick","touch"},
    {"thumbstick","vector2","thumbstick","joystick","position"},
    {"trackpad_touch","boolean","trackpad","trackpad","touch"},
    {"trackpad","vector2","trackpad","trackpad","position"},
    {"trackpad_force","vector1","trackpad","force_sensor","force"},
    {"grip_touch","boolean","grip","trigger","touch"}, {"grip_value","vector1","grip","trigger","pull"},
    {"grip_force","vector1","grip","force_sensor","force"},
    {"finger_index","vector1","finger/index","trigger","pull"},
    {"finger_middle","vector1","finger/middle","trigger","pull"},
    {"finger_ring","vector1","finger/ring","trigger","pull"},
    {"finger_pinky","vector1","finger/pinky","trigger","pull"},
};

HMODULE LoadRuntime(const fs::path& local) {
    std::ifstream file(local / "openvr/openvrpaths.vrpath");
    const auto paths = json::parse(file, nullptr, false);
    if (paths.contains("runtime") && paths["runtime"].is_array() && !paths["runtime"].empty() &&
        paths["runtime"][0].is_string()) {
        const auto& runtime = paths["runtime"][0].get_ref<const std::string&>();
        const fs::path dll = fs::path(std::u8string(runtime.begin(), runtime.end())) / "bin/win64/openvr_api.dll";
        if (dll.is_absolute()) {
            if (auto lib = LoadLibraryW(dll.c_str())) return lib;
        }
    }
    wchar_t exe[32768];
    const auto len = GetModuleFileNameW(nullptr, exe, static_cast<DWORD>(std::size(exe)));
    if (len && len < std::size(exe)) {
        auto dll = fs::path(exe).parent_path() / "openvr_api.dll";
        if (auto lib = LoadLibraryW(dll.c_str())) return lib;
    }
    return LoadLibraryW(L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\SteamVR\\bin\\win64\\openvr_api.dll");
}

std::string WriteManifest(const fs::path& dir) {
    json manifest = {{"action_sets", {{{"name", kSet}, {"usage", "leftright"}}}},
                     {"default_bindings", {{{"controller_type","knuckles"}, {"binding_url","binding_knuckles.json"}}}}};
    json binding = {{"controller_type","knuckles"}, {"name","PicoIndexBridge Index controls"},
                    {"description","PicoIndexBridge Index controls"}};
    auto& set = binding["bindings"][kSet];
    const std::string prefix = std::string(kSet) + "/in/";
    for (auto& b : kBindings)
        manifest["actions"].push_back({{"name", prefix + b.name}, {"type", b.type}});
    const auto haptic = std::string(kSet) + "/out/haptic";
    manifest["actions"].push_back({{"name", haptic}, {"type", "vibration"}});
    for (std::string hand : kHands) {
        std::map<std::pair<std::string,std::string>, json> sources;
        for (auto& b : kBindings)
            sources[{hand + "/input/" + b.source, b.mode}][b.slot] = {{"output", prefix + b.name}};
        for (auto& [key, inputs] : sources)
            set["sources"].push_back({{"path",key.first}, {"mode",key.second}, {"inputs",inputs}});
        set["haptics"].push_back({{"path",hand + "/output/haptic"}, {"output",haptic}});
    }
    fs::create_directories(dir);
    auto write = [&](const char* name, const json& body) {
        std::ofstream file;
        file.exceptions(std::ios::badbit | std::ios::failbit);
        file.open(dir / name);
        file << body.dump(2);
        file.close();
    };
    write("binding_knuckles.json", binding);
    write("actions.json", manifest);
    auto utf8 = (dir / "actions.json").u8string();
    return {utf8.begin(), utf8.end()};
}

std::string Property(VR_IVRSystem_FnTable* sys, uint32_t index, ETrackedDeviceProperty key) {
    char value[1024]{};
    ETrackedPropertyError error{};
    sys->GetStringTrackedDeviceProperty(index, key, value, sizeof(value), &error);
    return error == ETrackedPropertyError_TrackedProp_Success ? value : "";
}
Vec3 Vector(const HmdVector3_t& v) { return {v.v[0],v.v[1],v.v[2]}; }
}

struct OpenVrRelay::Runtime {
    HMODULE lib = nullptr;
    void (*shutdown)() = nullptr;
    bool initialized = false;
    VR_IVRSystem_FnTable* sys = nullptr;
    VR_IVRInput_FnTable* input = nullptr;
    VRActiveActionSet_t set{};
    VRInputValueHandle_t hands[2]{};
    TrackedDeviceIndex_t selected[2]{k_unTrackedDeviceIndexInvalid,k_unTrackedDeviceIndexInvalid};
    VRActionHandle_t haptic{};
    std::map<std::string,VRActionHandle_t,std::less<>> actions;
    std::map<std::string,ControllerPowerActivity> activity;
    const PibSteamVrInputSnapshot* shared = nullptr;
    PibSteamVrInputSnapshot last_observation{};
    uint64_t next_map_attempt = 0;
    bool observer_active = false;
    ~Runtime() {
        if (shared) UnmapViewOfFile(shared);
        if (initialized) shutdown();
        if (lib) FreeLibrary(lib);
    }

    const PibSteamVrInputSnapshot& ReadObserver(uint64_t now) {
        if (!shared && now >= next_map_attempt) {
            next_map_attempt = now + 1000;
            if (auto mapping = OpenFileMappingW(FILE_MAP_READ, FALSE, PIB_SVR_INPUT_SECTION)) {
                shared = static_cast<const PibSteamVrInputSnapshot*>(MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, sizeof(last_observation)));
                CloseHandle(mapping); // The view keeps the mapping alive.
            }
        }
        // A busy writer is not a button release. Retain the last coherent
        // sample across contention; its heartbeat still expires after 2 s.
        PibSteamVrInputSnapshot snap;
        if (shared && ReadSteamVrSnapshot(*shared, snap)) last_observation = snap;
        return last_observation;
    }

    void ReadInputs(LighthouseControllerSample& s, int hand) {
        // A mixed-driver installation can assign /user/hand to a different controller.
        // Never attach that controller's actions to a lighthouse pose.
        std::map<VRInputValueHandle_t,bool> origins;
        auto matches = [&](VRInputValueHandle_t origin) {
            auto [it, inserted] = origins.try_emplace(origin, false);
            if (inserted) {
                InputOriginInfo_t info{};
                it->second = input->GetOriginTrackedDeviceInfo(origin, &info, sizeof(info)) == 0 &&
                             info.trackedDeviceIndex == selected[hand];
            }
            s.input_known |= it->second;
            return it->second;
        };
        auto digital = [&](const char* name, bool* known = nullptr) {
            InputDigitalActionData_t data{};
            const bool active = input->GetDigitalActionData(actions.find(name)->second, &data, sizeof(data), hands[hand]) == 0 &&
                                data.bActive && matches(data.activeOrigin);
            if (known) *known = active;
            return active && data.bState;
        };
        auto analog = [&](const char* name) {
            InputAnalogActionData_t data{};
            if (input->GetAnalogActionData(actions.find(name)->second, &data, sizeof(data), hands[hand]) == 0 &&
                data.bActive && matches(data.activeOrigin)) return data;
            return InputAnalogActionData_t{};
        };
        s.a_click = digital("a_click"); s.a_touch = digital("a_touch");
        s.b_click = digital("b_click"); s.b_touch = digital("b_touch");
        s.trigger_click = digital("trigger_click"); s.trigger_touch = digital("trigger_touch");
        s.thumbstick_click = digital("thumbstick_click"); s.thumbstick_touch = digital("thumbstick_touch");
        s.trackpad_touch = digital("trackpad_touch", &s.trackpad_touch_known);
        s.grip_touch = digital("grip_touch");
        s.trigger = analog("trigger").x;
        s.grip_value = analog("grip_value").x; s.grip_force = analog("grip_force").x;
        s.trackpad_force = analog("trackpad_force").x;
        s.finger_curl = {analog("finger_index").x, analog("finger_middle").x,
                         analog("finger_ring").x, analog("finger_pinky").x};
        auto stick = analog("thumbstick"), pad = analog("trackpad");
        s.stick_x = stick.x; s.stick_y = stick.y;
        s.pad_x = pad.x; s.pad_y = pad.y;
    }
};

bool OpenVrRelay::Start(std::string* err) {
    if (IsRunning()) return true;
    auto fail = [&](std::string message) { if (err) *err = std::move(message); return false; };
    auto r = std::make_unique<Runtime>();
    const wchar_t* local = _wgetenv(L"LOCALAPPDATA");
    if (!local) return fail("LOCALAPPDATA is unavailable");
    r->lib = LoadRuntime(local);
    if (!r->lib) return fail("openvr_api.dll not found");
    auto init = reinterpret_cast<uint32_t(*)(EVRInitError*,EVRApplicationType,const char*)>(
        GetProcAddress(r->lib,"VR_InitInternal2"));
    auto get = reinterpret_cast<void*(*)(const char*, EVRInitError*)>(GetProcAddress(r->lib,"VR_GetGenericInterface"));
    auto describe = reinterpret_cast<const char*(*)(EVRInitError)>(GetProcAddress(r->lib,"VR_GetVRInitErrorAsEnglishDescription"));
    r->shutdown = reinterpret_cast<void(*)()>(GetProcAddress(r->lib,"VR_ShutdownInternal"));
    if (!init || !r->shutdown || !get || !describe) return fail("incomplete OpenVR exports");
    EVRInitError e{};
    init(&e, EVRApplicationType_VRApplication_Background, nullptr);
    if (e) return fail(describe(e));
    r->initialized = true;
    const std::string fn = "FnTable:";
    r->sys = static_cast<VR_IVRSystem_FnTable*>(get((fn + IVRSystem_Version).c_str(), &e));
    if (!r->sys || e) return fail(describe(e));
    r->input = static_cast<VR_IVRInput_FnTable*>(get((fn + IVRInput_Version).c_str(), &e));
    if (!r->input || e) return fail(describe(e));
    try {
        auto path = WriteManifest(fs::path(local) / "PicoIndexBridge/openvr");
        if (auto error = r->input->SetActionManifestPath(path.data()))
            return fail("SetActionManifestPath: " + std::to_string(error));
    } catch (const std::exception& ex) { return fail(ex.what()); }
    std::string set = kSet, haptic = set + "/out/haptic";
    if (r->input->GetActionSetHandle(set.data(), &r->set.ulActionSet) ||
        r->input->GetActionHandle(haptic.data(), &r->haptic)) return fail("missing PIB action set/haptic");
    r->set.nPriority = 0;
    for (int i = 0; i < 2; ++i) {
        std::string hand = kHands[i];
        if (r->input->GetInputSourceHandle(hand.data(), &r->hands[i])) return fail(hand);
    }
    for (auto& b : kBindings) {
        auto path = set + "/in/" + b.name;
        if (r->input->GetActionHandle(path.data(), &r->actions[b.name])) return fail(path);
    }
    runtime_ = std::move(r);
    return true;
}

LighthouseFrame OpenVrRelay::Poll(double now_sec) {
    LighthouseFrame f;
    if (!runtime_) return f;
    auto& r = *runtime_;
    VREvent_t event{};
    while (r.sys->PollNextEvent(&event, sizeof(event))) {
        if (event.eventType == EVREventType_VREvent_Quit) {
            r.sys->AcknowledgeQuit_Exiting();
            Stop();
            return {};
        }
    }
    const bool have_actions = r.input->UpdateActionState(&r.set, sizeof(r.set), 1) == 0;
    const auto& snap = r.ReadObserver(GetTickCount64());
    const auto observer_tick = GetTickCount64();
    r.observer_active = false;
    TrackedDevicePose_t poses[k_unMaxTrackedDeviceCount]{};
    r.sys->GetDeviceToAbsoluteTrackingPose(ETrackingUniverseOrigin_TrackingUniverseStanding, 0, poses,
                                          k_unMaxTrackedDeviceCount);
    f.host_time_sec = now_sec;
    const auto& hmd = poses[k_unTrackedDeviceIndex_Hmd];
    const bool hmd_valid = hmd.bDeviceIsConnected && hmd.bPoseIsValid &&
                           hmd.eTrackingResult == ETrackingResult_TrackingResult_Running_OK;
    f.steamvr_hmd = OpenVrHmdSample{hmd.bDeviceIsConnected, hmd_valid, now_sec,
        hmd_valid ? Pose3FromOpenVrMatrix34(hmd.mDeviceToAbsoluteTracking.m) : Pose3{}, Vector(hmd.vAngularVelocity)};
    std::fill(std::begin(r.selected), std::end(r.selected), k_unTrackedDeviceIndexInvalid);
    for (uint32_t i = 0; i < k_unMaxTrackedDeviceCount; ++i) {
        const auto& p = poses[i];
        if (!p.bDeviceIsConnected || Property(r.sys,i,ETrackedDeviceProperty_Prop_TrackingSystemName_String) != "lighthouse") continue;
        const auto cls = r.sys->GetTrackedDeviceClass(i);
        PowerDeviceSnapshot pd;
        pd.is_tracker = cls == ETrackedDeviceClass_TrackedDeviceClass_GenericTracker;
        pd.is_controller = cls == ETrackedDeviceClass_TrackedDeviceClass_Controller;
        if (!pd.is_controller && !pd.is_tracker) continue;
        pd.serial = Property(r.sys,i,ETrackedDeviceProperty_Prop_SerialNumber_String);
        if (pd.serial.empty()) continue;
        pd.connected = true;
        pd.tracking_valid = p.bPoseIsValid;
        ETrackedPropertyError e{};
        float battery = r.sys->GetFloatTrackedDeviceProperty(i,ETrackedDeviceProperty_Prop_DeviceBatteryPercentage_Float,&e);
        pd.battery_pct = !e && std::isfinite(battery) ? int(std::lround(std::clamp(battery,0.f,1.f)*100)) : 100;
        pd.charging = r.sys->GetBoolTrackedDeviceProperty(i,ETrackedDeviceProperty_Prop_DeviceIsCharging_Bool,&e) && !e;
        f.power_devices.push_back(pd);
        auto pose = p.bPoseIsValid ? Pose3FromOpenVrMatrix34(p.mDeviceToAbsoluteTracking.m) : Pose3{};
        if (pd.is_tracker) {
            if (f.trackers.empty() && (cfg_.head_tracker_serial.empty() || pd.serial == cfg_.head_tracker_serial))
                f.trackers.push_back({pd.serial,true,pd.charging,p.bPoseIsValid,now_sec,pose,Vector(p.vAngularVelocity)});
            continue;
        }
        int hand;
        if (pd.serial == cfg_.left_controller_serial) hand = 0;
        else if (pd.serial == cfg_.right_controller_serial) hand = 1;
        else {
            if (Property(r.sys,i,ETrackedDeviceProperty_Prop_ControllerType_String) != "knuckles") continue;
            auto role = r.sys->GetControllerRoleForTrackedDeviceIndex(i);
            if (role != ETrackedControllerRole_TrackedControllerRole_LeftHand && role != ETrackedControllerRole_TrackedControllerRole_RightHand)
                role = static_cast<ETrackedControllerRole>(r.sys->GetInt32TrackedDeviceProperty(i,ETrackedDeviceProperty_Prop_ControllerRoleHint_Int32,&e));
            if (role == ETrackedControllerRole_TrackedControllerRole_LeftHand) hand = 0;
            else if (role == ETrackedControllerRole_TrackedControllerRole_RightHand) hand = 1;
            else continue;
            if (r.selected[hand] != k_unTrackedDeviceIndexInvalid) continue;
        }
        r.selected[hand] = i;
        auto& s = (hand ? f.right : f.left).emplace();
        s.serial = pd.serial; s.connected = true; s.charging = pd.charging; s.battery_percent = pd.battery_pct;
        s.tracking_valid = pd.tracking_valid;
        s.optical_tracking_valid = s.tracking_valid && p.eTrackingResult == ETrackingResult_TrackingResult_Running_OK;
        s.world_from_head = pose;
        s.imu_to_head_world = {}; // OpenVR reports velocity at the device anchor.
        s.lin_vel = Vector(p.vVelocity); s.ang_vel = Vector(p.vAngularVelocity);
        if (ApplySteamVrObserverInput(snap, observer_tick, s)) r.observer_active = true;
        else if (have_actions) r.ReadInputs(s, hand);
        auto& activity = r.activity[s.serial];
        s.user_intent_mask = activity.Update(s,now_sec,s.optical_tracking_valid);
        s.hand_switch = activity.UpdateHandSwitch(s,now_sec,s.optical_tracking_valid);
    }
    return f;
}

bool OpenVrRelay::ObserverActive() const { return runtime_ && runtime_->observer_active; }
bool OpenVrRelay::SendHaptic(bool right, float amplitude, float frequency_hz, uint32_t duration_ms) {
    if (!runtime_) return false;
    auto& r = *runtime_;
    if (r.selected[right] == k_unTrackedDeviceIndexInvalid) return false;
    VRInputValueHandle_t origins[k_unMaxActionOriginCount]{};
    if (r.input->GetActionOrigins(r.set.ulActionSet, r.haptic, origins, k_unMaxActionOriginCount)) return false;
    for (auto origin : origins) {
        if (!origin) break;
        InputOriginInfo_t info{};
        if (!r.input->GetOriginTrackedDeviceInfo(origin,&info,sizeof(info)) &&
            info.trackedDeviceIndex == r.selected[right] && info.devicePath == r.hands[right])
            return !r.input->TriggerHapticVibrationAction(r.haptic,0,std::clamp(duration_ms*.001f,.002f,2.f),
                frequency_hz > 0 ? frequency_hz : 160.f,std::clamp(amplitude,0.f,1.f),info.devicePath);
    }
    return false;
}
#else
struct OpenVrRelay::Runtime {};
bool OpenVrRelay::ObserverActive() const { return false; }
bool OpenVrRelay::Start(std::string* err) {
    if (err) *err = "built without PIB_WITH_OPENVR";
    return false;
}
LighthouseFrame OpenVrRelay::Poll(double) { return {}; }
bool OpenVrRelay::SendHaptic(bool, float, float, uint32_t) { return false; }
#endif

OpenVrRelay::OpenVrRelay(const BridgeConfig& cfg) : cfg_(cfg) {}
OpenVrRelay::~OpenVrRelay() = default;
bool OpenVrRelay::IsRunning() const { return runtime_ != nullptr; }
void OpenVrRelay::Stop() { runtime_.reset(); }
}
