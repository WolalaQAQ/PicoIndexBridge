// Comprehensive offline unit + loopback integration tests for PicoIndexBridge.
// Covers:
//   1. SHA-256 & HMAC-SHA256 RFC 4231 vectors + wire packet signing/tamper detection
//   2. OVRLighthouseManager LocalSettings.json (BOM + nested JSON string) & live read-only discovery
//   3. SpaceSync Config JSON & live Registry read-only discovery
//   4. Independent Follow-SLAM spatial aligner (exact 0mm accuracy, hmdScale, outlier guard, recenter snap, coasting)
//   5. HTC Base Station 1.0 (0xCB00/0xCB01) & LH 2.0 (0x1525) BLE payload verification
//   6. PowerManager ref-count, wake-on-Knuckles, SteamVR handoff, selective body-tracker PowerOff, grace sleep
//   7. Index -> PICO button/touch/analog/pose mapping
//   8. Headset VirtualControllerState (32-byte pxrControllerInputData_, 336-byte pxrTracking_, 2s lease fail-safe,
//      physical PICO priority, Home key edges and Menu routing)
//   9. Live WinSock2 UDP loopback end-to-end test (PC UdpBridge <-> simulated Headset Hook + VirtualControllerState)

#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <initializer_list>
#include <iostream>
#include <limits>
#include <string>
#include <vector>
#include <nlohmann/json.hpp>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>

#include "pib_protocol.h"
#include "pib_live_state.h"
#include "pib/aligner.hpp"
#include "pib/ble_basestation.hpp"
#include "pib/ble_worker.hpp"
#include "pib/config.hpp"
#include "pib/lighthouse_host.hpp"
#include "pib/openvr_relay.hpp"
#include "pib/steamvr_takeover.hpp"
#ifdef PIB_TEST_OBSERVER
#include "input_capture.hpp"
#include "hand_preference.hpp"
#endif
#include "focus_tracker.h"
#include "pib/power_manager.hpp"
#include "pib/process_monitor.hpp"
#include "pib/status_api.hpp"
#include "pib/udp_bridge.hpp"
#include "controller_shm.h"
#include "virtual_state.h"
#include "../../headset/common/live_state_reader.h"

#ifdef PIB_WITH_LIBLH
#include "lh/session.hpp"
#endif

namespace {

constexpr int64_t kNsPerMs = 1'000'000;

int g_pass = 0;
int g_fail = 0;

#define EXPECT_TRUE(cond) do { \
    if (!(cond)) { \
        std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << " EXPECT_TRUE(" #cond ")\n"; \
        ++g_fail; \
    } else { ++g_pass; } \
} while (0)

#define EXPECT_NEAR(a, b, eps) do { \
    double _va = (double)(a), _vb = (double)(b); \
    if (std::fabs(_va - _vb) > (eps)) { \
        std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << " EXPECT_NEAR(" #a "=" << _va << ", " #b "=" << _vb << ", eps=" << (eps) << ")\n"; \
        ++g_fail; \
    } else { ++g_pass; } \
} while (0)

void TestCryptoAndProtocol() {
    // RFC 4231 Test Case 2: key = "Jefe", data = "what do ya want for nothing?"
    const char* key = "Jefe";
    const char* msg = "what do ya want for nothing?";
    uint8_t mac[32]{};
    pib_hmac_sha256(reinterpret_cast<const uint8_t*>(key), 4, msg, std::strlen(msg), mac);
    const uint8_t expected[32] = {
        0x5b,0xdc,0xc1,0x46,0xbf,0x60,0x75,0x4e,0x6a,0x04,0x24,0x26,0x08,0x95,0x75,0xc7,
        0x5a,0x00,0x3f,0x08,0x9d,0x27,0x39,0x83,0x9d,0xec,0x58,0xb9,0x64,0xec,0x38,0x43
    };
    EXPECT_TRUE(std::memcmp(mac, expected, 32) == 0);

    uint8_t psk[32]{};
    const char* hex = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
    EXPECT_TRUE(pib_parse_hex_key(hex, psk) == 1);

    PibControllerFramePacket pkt{};
    pkt.hdr.magic = PIB_MAGIC;
    pkt.hdr.version = PIB_VERSION;
    pkt.hdr.type = PIB_MSG_CONTROLLER_FRAME;
    pkt.hdr.payload_len = static_cast<uint16_t>(sizeof(pkt) - sizeof(PibHeader));
    pkt.hdr.seq = 42;
    pkt.flags = PIB_FLAG_ACTIVE;
    pkt.lease_ms = 2000;
    pib_sign_packet(&pkt, sizeof(pkt), psk);
    EXPECT_TRUE(pib_verify_packet(&pkt, sizeof(pkt), psk) == 1);

    // Tamper 1 bit -> must reject
    pkt.lease_ms ^= 1u;
    EXPECT_TRUE(pib_verify_packet(&pkt, sizeof(pkt), psk) == 0);

    // Axis & unit encoders
    EXPECT_TRUE(pib_encode_axis(0.0f) == 128);
    EXPECT_TRUE(pib_encode_axis(-1.0f) == 0);
    EXPECT_TRUE(pib_encode_axis(1.0f) == 255);
    EXPECT_TRUE(pib_encode_unit(0.0f) == 0);
    EXPECT_TRUE(pib_encode_unit(1.0f) == 255);
}

void TestConfigParsersAndLiveDiscovery() {
    // 1. OVRLighthouseManager LocalSettings.json (with UTF-8 BOM & nested JSON string)
    const std::string ovr_json =
        "\xEF\xBB\xBF"
        R"({"PowerManagement":"true","PowerDownMode":"\"Sleep\"","Devices":"[{\"Name\":\"HTC BS 345678\",\"BluetoothAddress\":\"02:00:00:00:00:01\",\"Id\":\"12345678\",\"IsManaged\":true},{\"Name\":\"HTC BS ABCDEF\",\"BluetoothAddress\":\"02:00:00:00:00:02\",\"Id\":\"90ABCDEF\",\"IsManaged\":true}]"})";
    std::vector<pib::BaseStationConfig> stations;
    EXPECT_TRUE(pib::ParseOvrLighthouseSettingsJson(ovr_json, stations));
    EXPECT_TRUE(stations.size() == 2);
    EXPECT_TRUE(stations[0].id == 0x12345678u);
    EXPECT_TRUE(stations[0].mac == "02:00:00:00:00:01");
    EXPECT_TRUE(stations[0].version == pib::BaseStationVersion::V1_HTC);
    EXPECT_TRUE(stations[1].id == 0x90ABCDEFu);

    uint64_t mac_val = 0;
    EXPECT_TRUE(pib::ParseBluetoothMac("02:00:00:00:00:01", mac_val));
    EXPECT_TRUE(mac_val == 0x020000000001ULL);

    // 2. SpaceSync Config JSON array
    const std::string ss_json = R"([
      {
        "hmdScale": 1.0125,
        "hmd_serial": "TEST-HMD",
        "rel_qw": 0.5,
        "rel_qx": -0.5,
        "rel_qy": 0.5,
        "rel_qz": -0.5,
        "rel_tx": -0.004,
        "rel_ty": 0.009,
        "rel_tz": 0.06125,
        "tracker_serial": "LHR-00000001",
        "validProfile": true
      }
    ])";
    pib::MountCalibration cal{};
    EXPECT_TRUE(pib::ParseSpaceSyncConfigJson(ss_json, cal));
    EXPECT_TRUE(cal.valid);
    EXPECT_TRUE(cal.head_tracker_serial == "LHR-00000001");
    EXPECT_NEAR(cal.hmd_scale, 1.0125, 1e-6);
    EXPECT_NEAR(cal.rel_t.z, 0.06125, 1e-6);

    // 3. Check auto-discovery invariants without assuming particular hardware.
    const auto live = pib::BuildAutoDiscoveredConfig();
    EXPECT_TRUE(live.head_tracker_serial == live.mount.head_tracker_serial);
    EXPECT_TRUE(!live.mount.valid || !live.head_tracker_serial.empty());
    EXPECT_TRUE(live.head_tracker_serial.empty() ||
                std::find(live.keep_on_serials.begin(), live.keep_on_serials.end(),
                          live.head_tracker_serial) != live.keep_on_serials.end());
    EXPECT_TRUE(std::find(live.body_tracker_serials.begin(), live.body_tracker_serials.end(),
                          live.head_tracker_serial) == live.body_tracker_serials.end());
}

void TestFollowSlamAligner() {
    pib::MountCalibration cal;
    cal.valid = true;
    cal.head_tracker_serial = "LHR-00000001";
    cal.hmd_scale = 1.0125;
    cal.rel_q = pib::Quat{0.5, -0.5, 0.5, -0.5}.normalized();
    cal.rel_t = {-0.004, 0.009, 0.06125};

    // Ground truth Lighthouse -> scaled-SLAM transform (44.5 deg yaw + 0.5 deg pitch + translation)
    const pib::Quat true_q_sl = pib::Quat::FromEulerDegYXZ(44.5, 0.5, -0.3);
    const pib::Vec3 true_t_sl = {-0.445, -0.012, 0.279};

    auto lh_to_slam = [&](const pib::Pose3& p_lh) -> pib::Pose3 {
        return {
            (true_q_sl * p_lh.q).normalized(),
            (true_q_sl.rotate(p_lh.p) + true_t_sl) / cal.hmd_scale
        };
    };

    pib::FollowSlamAligner aligner(cal);
    EXPECT_TRUE(!aligner.IsLocked());

    // Synthetic head tracker in Lighthouse space
    pib::Pose3 tracker_lh{pib::Quat::FromEulerDegYXZ(-120.0, 12.0, -4.0), {0.32, 1.58, -0.61}};
    pib::Pose3 hmd_lh = tracker_lh * pib::Pose3{cal.rel_q, cal.rel_t};
    pib::Pose3 hmd_slam = lh_to_slam(hmd_lh);

    EXPECT_TRUE(aligner.Update(tracker_lh, true, 0.1, hmd_slam, true, 0.011));
    EXPECT_TRUE(aligner.IsLocked());

    // Transform an arbitrary right Index controller pose -> must match ground truth to < 0.01 mm!
    pib::Pose3 ctrl_lh{pib::Quat::FromEulerDegYXZ(30.0, -25.0, 15.0), {0.55, 1.12, -0.95}};
    pib::Pose3 ctrl_expected = lh_to_slam(ctrl_lh);
    pib::Pose3 ctrl_got = aligner.TransformPose(ctrl_lh);
    EXPECT_NEAR((ctrl_got.p - ctrl_expected.p).norm(), 0.0, 1e-6);
    EXPECT_NEAR(pib::Quat::AngleRad(ctrl_got.q, ctrl_expected.q), 0.0, 1e-6);

    // 180 mm exceeds the new 150 mm gate, even below the old 250 mm threshold.
    pib::Pose3 glitch_hmd = hmd_slam;
    glitch_hmd.p.x += 0.18;
    aligner.Update(tracker_lh, true, 0.1, glitch_hmd, true, 0.011);
    EXPECT_TRUE(aligner.Stats().outliers_rejected == 1);
    pib::Pose3 ctrl_after_glitch = aligner.TransformPose(ctrl_lh);
    EXPECT_NEAR((ctrl_after_glitch.p - ctrl_expected.p).norm(), 0.0, 1e-6);

    // A rotation-only discontinuity must also leave the locked transform unchanged.
    pib::Pose3 rotation_glitch = hmd_slam;
    rotation_glitch.q = pib::Quat::FromEulerDegYXZ(57.22, 0.0, 0.0) * hmd_slam.q;
    aligner.Update(tracker_lh, true, 0.1, rotation_glitch, true, 0.011);
    EXPECT_TRUE(aligner.Stats().outliers_rejected == 2);
    EXPECT_NEAR(pib::Quat::AngleRad(aligner.CurrentTransform().q, true_q_sl), 0.0, 1e-6);

    // High angular velocity (> 1.8 rad/s) MUST coast cleanly without shifting alignment!
    pib::Pose3 phase_lag_hmd = hmd_slam;
    phase_lag_hmd.p.z += 0.08;
    aligner.Update(tracker_lh, true, 3.0, phase_lag_hmd, true, 0.011);
    EXPECT_TRUE(aligner.Stats().coast_frames >= 1);
    EXPECT_NEAR((aligner.TransformPose(ctrl_lh).p - ctrl_expected.p).norm(), 0.0, 1e-6);

    // 5 consecutive shifted frames (simulating PICO Guardian recenter!) MUST snap to new space!
    pib::Pose3 recentered_hmd = hmd_slam;
    recentered_hmd.p.x += 0.60;
    for (int i = 0; i < 4; ++i) {
        aligner.Update(tracker_lh, true, 0.05, recentered_hmd, true, 0.011);
    }
    EXPECT_TRUE(aligner.Stats().relocalizations == 0);
    EXPECT_NEAR((aligner.TransformPose(ctrl_lh).p - ctrl_expected.p).norm(), 0.0, 1e-6);
    aligner.Update(tracker_lh, true, 0.05, recentered_hmd, true, 0.011);
    pib::Pose3 ctrl_recentered = aligner.TransformPose(ctrl_lh);
    EXPECT_TRUE(aligner.Stats().relocalizations == 1);
    EXPECT_NEAR(ctrl_recentered.p.x, ctrl_expected.p.x + 0.60, 1e-5);
}

void TestTrackerHistoryAndTimedAlignment() {
    pib::TrackerPoseHistory history;
    EXPECT_TRUE(history.PairAt(10.0).mode == pib::TrackerPairMode::Missing);
    history.Push({10.0, {{}, {1.0, 0.0, 0.0}}, 0.0});
    history.Push({10.020, {pib::Quat::FromEulerDegYXZ(90, 0, 0), {3.0, 0.0, 0.0}}, 0.0});
    history.Push({10.020, {{}, {-999.0, 0.0, 0.0}}, 0.0}); // repeated device time
    const auto midpoint = history.PairAt(10.010);
    EXPECT_TRUE(midpoint.mode == pib::TrackerPairMode::Interpolated && midpoint.skew_sec == 0.0);
    EXPECT_NEAR(midpoint.sample.pose.p.x, 2.0, 1e-9);
    EXPECT_NEAR(pib::Quat::AngleRad(midpoint.sample.pose.q, pib::Quat::FromEulerDegYXZ(45, 0, 0)), 0.0, 1e-6);
    EXPECT_TRUE(midpoint.sample.angular_speed > 1.8); // derive fast rotation even if gyro velocity was missing
    EXPECT_TRUE(history.PairAt(10.020).mode == pib::TrackerPairMode::Exact);
    const auto nearest = history.PairAt(10.030);
    EXPECT_TRUE(nearest.mode == pib::TrackerPairMode::Nearest && nearest.sample.pose.p.x == 3.0);
    EXPECT_NEAR(nearest.skew_sec, -0.010, 1e-9);
    EXPECT_TRUE(history.PairAt(9.9).mode == pib::TrackerPairMode::Missing);
    EXPECT_TRUE(history.PairAt(10.100).mode == pib::TrackerPairMode::Missing);
    history.Push({10.220, {{}, {9.0, 0.0, 0.0}}, 0.0});
    EXPECT_TRUE(history.PairAt(10.120).mode == pib::TrackerPairMode::Missing); // no interpolation through a tracking gap
    for (int i = 0; i < 90; ++i) history.Push({20.0 + i * 0.002, {{}, {double(i), 0.0, 0.0}}, 0.0});
    const auto wrapped = history.PairAt(20.101);
    EXPECT_TRUE(wrapped.mode == pib::TrackerPairMode::Interpolated);
    EXPECT_NEAR(wrapped.sample.pose.p.x, 50.5, 1e-9);
    EXPECT_TRUE(history.PairAt(20.0).mode == pib::TrackerPairMode::Missing);

    pib::FollowSlamAligner aligner;
    aligner.PushTrackerPose({30.000, {{}, {0.0, 0.0, 0.0}}, 0.0});
    aligner.PushTrackerPose({30.020, {{}, {0.02, 0.0, 0.0}}, 0.0});
    EXPECT_TRUE(aligner.UpdateFromHmd({{}, {0.01, 0.0, 0.0}}, true, 30.020));
    EXPECT_TRUE(aligner.Stats().pair_mode == pib::TrackerPairMode::Interpolated);
    EXPECT_NEAR(aligner.CurrentTransform().p.norm(), 0.0, 1e-9); // newest LH sample would cause a 10 mm offset
    aligner.ClearTrackerHistory();
    EXPECT_TRUE(aligner.UpdateFromHmd({{}, {0.8, 0.0, 0.0}}, true, 30.030));
    EXPECT_TRUE(aligner.Stats().pair_mode == pib::TrackerPairMode::Missing && aligner.Stats().coast_frames == 1);

    // A missing HMD pose and a long packet gap both break streaks of large offsets.
    auto step = [&](double target, bool valid) {
        aligner.PushTrackerPose({target, {}, 0.0});
        return aligner.UpdateFromHmd({{}, {0.8, 0.0, 0.0}}, valid, target + 0.010);
    };
    for (int i = 0; i < 4; ++i) step(30.050 + i * 0.010, true);
    step(30.090, false);
    for (int i = 0; i < 4; ++i) step(30.100 + i * 0.010, true);
    EXPECT_TRUE(aligner.Stats().relocalizations == 0);
    for (int i = 0; i < 4; ++i) step(30.200 + i * 0.010, true);
    EXPECT_TRUE(aligner.Stats().relocalizations == 0);
    step(30.240, true);
    EXPECT_TRUE(aligner.Stats().relocalizations == 1);
    EXPECT_NEAR(aligner.CurrentTransform().p.x, 0.8, 1e-9);
}

void TestBlePackets() {
    // HTC BS 1.0 ID 12345678 -> little-endian bytes 78 56 34 12
    auto wake = pib::BuildHtcV1PowerPacket(pib::BaseStationPowerCommand::Wake, 0x12345678u);
    EXPECT_TRUE(wake[0] == 0x12 && wake[1] == 0x00 && wake[2] == 0x00 && wake[3] == 0x00);
    EXPECT_TRUE(wake[4] == 0x78 && wake[5] == 0x56 && wake[6] == 0x34 && wake[7] == 0x12);
    for (size_t i = 8; i < 20; ++i) EXPECT_TRUE(wake[i] == 0x00);

    auto sleep = pib::BuildHtcV1PowerPacket(pib::BaseStationPowerCommand::Sleep, 0x90ABCDEFu);
    EXPECT_TRUE(sleep[0] == 0x12 && sleep[1] == 0x02 && sleep[2] == 0x00 && sleep[3] == 0x01);
    EXPECT_TRUE(sleep[4] == 0xEF && sleep[5] == 0xCD && sleep[6] == 0xAB && sleep[7] == 0x90);

    // LH 2.0 bytes
    EXPECT_TRUE(pib::BuildValveV2PowerByte(pib::BaseStationPowerCommand::Wake) == 0x01);
    EXPECT_TRUE(pib::BuildValveV2PowerByte(pib::BaseStationPowerCommand::Sleep) == 0x00);
    EXPECT_TRUE(pib::BuildValveV2PowerByte(pib::BaseStationPowerCommand::Standby) == 0x02);
}

void TestBleDiscoveryAfterCacheMiss() {
    auto check = [](bool cached, bool advertised, bool can_open, std::vector<int> expected) {
        std::vector<int> calls;
        const bool result = pib::detail::OpenBleDevice(
            [&](std::optional<int> type) {
                calls.push_back(type.value_or(-1));
                return type ? can_open : cached;
            },
            [&]() -> std::optional<int> {
                calls.push_back(-2);
                if (advertised) return 0; // Public is address type 0, not "missing".
                return std::nullopt;
            });
        EXPECT_TRUE(result == (cached || (advertised && can_open)));
        EXPECT_TRUE(calls == expected);
    };
    check(true, false, false, {-1});
    check(false, true, true, {-1, -2, 0});
    check(false, false, false, {-1, -2});
    check(false, true, false, {-1, -2, 0});

    auto check_discovery = [](int succeeds_on, int expected_attempts) {
        int attempts = 0, waits = 0;
        const bool found = pib::detail::DiscoverBleService(
            [&] { return ++attempts == succeeds_on; }, [&] { ++waits; });
        EXPECT_TRUE(found == (succeeds_on <= 3));
        EXPECT_TRUE(attempts == expected_attempts && waits == expected_attempts - 1);
    };
    check_discovery(1, 1);
    check_discovery(2, 2);
    check_discovery(3, 3);
    check_discovery(4, 3);
}

void TestPowerManagerLifecycle() {
    pib::BridgeConfig cfg;
    cfg.head_tracker_serial = "LHR-00000001";
    cfg.keep_on_serials = {"LHR-00000001", "LHR-00000002", "LHR-00000003"};
    cfg.body_tracker_serials = {"LHR-00000004", "LHR-00000005", "LHR-00000006"};
    cfg.bs_sleep_grace_sec = 120;
    cfg.head_tracker_idle_off_sec = 100;
    cfg.controller_idle_off_sec = 300;
    cfg.enable_ble_power = true;

    pib::PowerManager pm(cfg);

    // 1. Normal PICO use (no Knuckles on): BS MUST stay asleep!
    pib::PowerInputs in{};
    in.now_sec = 10.0;
    in.headset_reachable = true;
    in.hmd_pose_valid = true;
    auto a1 = pm.Evaluate(in);
    EXPECT_TRUE(!a1.wake_base_stations && !a1.sleep_base_stations && !a1.want_pico_bridge_active);
    EXPECT_TRUE(pm.bs_state() == pib::BaseStationState::UnknownAsleep);

    // 2. Knuckles plugged in charging -> still does NOT wake BS!
    in.now_sec = 15.0;
    in.devices = {{"LHR-00000002", true, false, true, /*charging=*/true, false, false}};
    auto a2 = pm.Evaluate(in);
    EXPECT_TRUE(!a2.wake_base_stations && !a2.want_pico_bridge_active);

    // 3. User turns on Knuckles (not charging) while PICO is reachable -> wakes BS immediately!
    in.now_sec = 20.0;
    in.devices = {
        {"LHR-00000002", true, false, true, false, false, true},
        {"LHR-00000003", true, false, true, false, false, true},
        {"LHR-00000001", false, true, true, false, false, true}
    };
    auto a3 = pm.Evaluate(in);
    EXPECT_TRUE(a3.wake_base_stations);
    EXPECT_TRUE(a3.want_pico_bridge_active);
    EXPECT_TRUE(pm.bs_state() == pib::BaseStationState::Awake);

    // 4. User launches SteamVR -> PICO virtual bridge pauses, BS stays awake!
    in.now_sec = 50.0;
    in.steamvr_running = true;
    auto a4 = pm.Evaluate(in);
    EXPECT_TRUE(!a4.want_pico_bridge_active);
    EXPECT_TRUE(!a4.sleep_base_stations);
    EXPECT_TRUE(pm.bs_state() == pib::BaseStationState::Awake);

    // 5. User exits SteamVR -> simulate 1.5s USB HID reconnect gap (empty device list) before devices reappear!
    in.now_sec = 100.0;
    in.steamvr_running = false;
    in.devices.clear();
    auto a5_gap = pm.Evaluate(in);
    EXPECT_TRUE(!a5_gap.sleep_base_stations);
    EXPECT_TRUE(pm.bs_state() == pib::BaseStationState::GraceCountdown);

    // 1.5s later liblh reconnects all 6 devices -> GraceCountdown cancels back to Awake,
    // body trackers powered off selectively, head tracker + Knuckles stay ON!
    in.now_sec = 101.5;
    in.devices = {
        {"LHR-00000002", true, false, true, false, true, true},
        {"LHR-00000003", true, false, true, false, true, true},
        {"LHR-00000001", false, true, true, false, true, true},
        {"LHR-00000004", false, true, true, false, true, false},
        {"LHR-00000005", false, true, true, false, true, false},
        {"LHR-00000006", false, true, true, false, true, false}
    };
    auto a5 = pm.Evaluate(in);
    EXPECT_TRUE(a5.want_pico_bridge_active);
    EXPECT_TRUE(!a5.sleep_base_stations);
    EXPECT_TRUE(pm.bs_state() == pib::BaseStationState::Awake);
    EXPECT_TRUE(a5.power_off_devices.size() == 3);
    for (const auto& d : a5.power_off_devices) {
        EXPECT_TRUE(d.serial != "LHR-00000001" && d.serial != "LHR-00000002" && d.serial != "LHR-00000003");
        EXPECT_TRUE(d.reason == "steamvr_handoff");
    }

    // 5b. Physical PICO controllers connect -> bridge yields gracefully!
    in.now_sec = 110.0;
    in.phys_pico_controllers_active = true;
    auto a5b = pm.Evaluate(in);
    EXPECT_TRUE(!a5b.want_pico_bridge_active);
    in.phys_pico_controllers_active = false;
    in.now_sec = 120.0;
    auto a5c = pm.Evaluate(in);
    EXPECT_TRUE(a5c.want_pico_bridge_active);
    EXPECT_TRUE(pm.bs_state() == pib::BaseStationState::Awake);

    // 6. User turns off Knuckles (only head tracker remains) -> GraceCountdown -> head tracker off at +100s -> BS sleep at +120s!
    in.now_sec = 200.0;
    in.devices = {{"LHR-00000001", false, true, true, false, true, false}};
    auto a6 = pm.Evaluate(in);
    EXPECT_TRUE(!a6.want_pico_bridge_active);
    EXPECT_TRUE(pm.bs_state() == pib::BaseStationState::GraceCountdown);
    EXPECT_TRUE(!a6.sleep_base_stations && a6.power_off_devices.empty());

    in.now_sec = 301.0; // +101s -> head tracker powered off
    auto a7 = pm.Evaluate(in);
    EXPECT_TRUE(a7.power_off_devices.size() == 1 && a7.power_off_devices[0].serial == "LHR-00000001");
    EXPECT_TRUE(!a7.sleep_base_stations);
    in.devices[0].connected = false;

    in.now_sec = 321.0; // +121s -> base stations sleep!
    auto a8 = pm.Evaluate(in);
    EXPECT_TRUE(a8.sleep_base_stations && a8.power_off_devices.empty());
    EXPECT_TRUE(pm.bs_state() == pib::BaseStationState::UnknownAsleep);

    // 7. Long time later (> controller_idle_off_sec), user turns Knuckles back on without immediate motion ->
    //    must start a fresh idle timer and wake base stations rather than immediately timing out!
    in.now_sec = 2000.0;
    in.devices = {{"LHR-00000002", true, false, true, false, false, /*any_button_or_motion=*/false}};
    auto a9 = pm.Evaluate(in);
    EXPECT_TRUE(a9.wake_base_stations);
    EXPECT_TRUE(a9.want_pico_bridge_active);
    EXPECT_TRUE(pm.bs_state() == pib::BaseStationState::Awake);
}

void TestNoPoseSleepAndSync() {
    pib::BridgeConfig cfg;
    cfg.head_tracker_serial = "head";
    EXPECT_TRUE(cfg.no_pose_grace_sec == 60 && cfg.bs_sleep_grace_sec == 180 &&
                cfg.head_tracker_idle_off_sec == 120 && cfg.controller_idle_off_sec == 300);
    pib::PowerManager pm(cfg);
    pib::PowerInputs in{};
    in.headset_reachable = in.hmd_pose_valid = true;
    in.devices = {
        {"left", true, false, true, false, true, false},
        {"right", true, false, true, false, true, false},
        {"head", false, true, true, false, true, false},
    };
    auto step = [&](double time) {
        in.now_sec = time;
        return pm.Evaluate(in);
    };
    EXPECT_TRUE(step(1).wake_base_stations);
    in.hmd_pose_valid = false;
    EXPECT_TRUE(step(5).want_pico_bridge_active);
    EXPECT_TRUE(step(19).want_pico_bridge_active);
    in.hmd_pose_valid = true;
    EXPECT_TRUE(step(19.5).want_pico_bridge_active); // short pose gap does not count towards the next one
    in.hmd_pose_valid = false;
    EXPECT_TRUE(step(20).want_pico_bridge_active);
    EXPECT_TRUE(step(79.99).want_pico_bridge_active);
    EXPECT_NEAR(pm.NoPoseSeconds(79.99), 59.99, 1e-9);
    auto grace = step(80);
    EXPECT_TRUE(pm.bs_state() == pib::BaseStationState::GraceCountdown);
    EXPECT_TRUE(!grace.want_pico_bridge_active && !grace.sleep_base_stations && grace.bs_reason == "sustained_no_pose");
    EXPECT_NEAR(pm.BaseStationGraceRemaining(80), 180.0, 1e-9);
    auto head_idle = step(200);
    EXPECT_TRUE(!head_idle.sleep_base_stations && head_idle.power_off_devices.size() == 1 &&
                head_idle.power_off_devices[0].serial == "head" && head_idle.power_off_devices[0].reason == "head_tracker_idle");
    in.devices[2].connected = false;

    in.devices[1].any_button_or_motion = true;
    auto before_sleep = step(259.99);
    EXPECT_TRUE(!before_sleep.sleep_base_stations && before_sleep.power_off_devices.empty());
    in.devices[1].any_button_or_motion = false;
    auto sleep = step(260);
    EXPECT_TRUE(sleep.sleep_base_stations && sleep.bs_reason == "sustained_no_pose");
    EXPECT_TRUE(pm.bs_state() == pib::BaseStationState::UnknownAsleep);
    EXPECT_TRUE(sleep.power_off_devices.size() == 2 && pm.BaseStationGraceRemaining(260) == 0);
    for (const auto& request : sleep.power_off_devices) {
        EXPECT_TRUE(request.serial != "head" && request.reason == "bs_sleep_sync" && !request.retry);
    }
    in.devices[0].connected = false;
    EXPECT_TRUE(step(279.99).power_off_devices.empty());
    const auto retry = step(280);
    EXPECT_TRUE(!retry.sleep_base_stations && retry.power_off_devices.size() == 1 &&
                retry.power_off_devices[0].serial == "right" &&
                retry.power_off_devices[0].reason == "bs_sleep_sync" && retry.power_off_devices[0].retry);
    EXPECT_TRUE(step(560).power_off_devices.empty()); // no further idle/sync attempts in this sleep cycle

    in.devices[1].connected = false;
    in.devices[0].connected = true;
    in.hmd_pose_valid = true;
    auto resumed = step(561);
    EXPECT_TRUE(resumed.want_pico_bridge_active && resumed.wake_base_stations);
}

void TestBaseStationSleepSyncTargets() {
    for (const bool charging : {false, true}) {
        pib::BridgeConfig cfg;
        cfg.head_tracker_serial = "head";
        cfg.head_tracker_idle_off_sec = cfg.bs_sleep_grace_sec;
        cfg.controller_idle_off_sec = cfg.bs_sleep_grace_sec; // simultaneous idle must not duplicate a request
        pib::PowerManager pm(cfg);
        pib::PowerInputs in{};
        in.headset_reachable = in.hmd_pose_valid = true;
        in.devices = {
            {"left", true, false, true, false, true, false},
            {"right", true, false, true, charging, true, false},
            {"head", false, true, true, charging, true, false},
            {"body", false, true, true, false, true, false},
        };
        auto step = [&](double time) {
            in.now_sec = time;
            return pm.Evaluate(in);
        };
        EXPECT_TRUE(step(1).wake_base_stations);
        in.phys_pico_controllers_active = true;
        EXPECT_TRUE(!step(1).sleep_base_stations);
        EXPECT_TRUE(step(180.99).power_off_devices.empty());
        const auto sleep = step(181);
        EXPECT_TRUE(sleep.sleep_base_stations && sleep.bs_reason == "physical_pico");
        EXPECT_TRUE(sleep.power_off_devices.size() == (charging ? 1u : 3u));
        std::set<std::string> targets;
        for (const auto& req : sleep.power_off_devices) {
            EXPECT_TRUE(req.reason == "bs_sleep_sync" && !req.retry);
            targets.insert(req.serial);
        }
        EXPECT_TRUE(targets.contains("left") && !targets.contains("body"));
        EXPECT_TRUE(targets.contains("right") == !charging && targets.contains("head") == !charging);
        EXPECT_TRUE(step(200.99).power_off_devices.empty());

        in.steamvr_running = true; // new session wins over the deferred shutdown
        const auto handoff = step(201);
        EXPECT_TRUE(handoff.wake_base_stations && handoff.power_off_devices.empty());
    }
}

void TestControllerPowerActivityAndIdle() {
    pib::ControllerPowerActivity activity;
    pib::LighthouseControllerSample sample{};
    sample.connected = true;
    sample.lin_vel = {0.3, 0, 0};
    sample.ang_vel = {1, 0, 0};
    EXPECT_TRUE(!activity.Update(sample, 100.0, true)); // invalid tracking, even above both speed thresholds
    EXPECT_TRUE(!activity.Update(sample, 100.2, true));
    sample.tracking_valid = true;
    EXPECT_TRUE(!activity.Update(sample, 101.0, false)); // valid extrapolated/coasting pose is not optical
    EXPECT_TRUE(!activity.Update(sample, 101.2, false));
    EXPECT_TRUE(!activity.Update(sample, 102.0, true));
    EXPECT_TRUE(!activity.Update(sample, 102.0, true)); // same snapshot cannot accumulate time
    sample.lin_vel = {0.08, 0, 0};
    sample.ang_vel = {0.25, 0, 0};
    EXPECT_TRUE(!activity.Update(sample, 102.01, true)); // isolated spike followed by rest
    EXPECT_TRUE(!activity.Update(sample, 102.3, true)); // exact thresholds do not qualify
    sample.lin_vel = {0.081, 0, 0};
    EXPECT_TRUE(!activity.Update(sample, 103.000, true));
    EXPECT_TRUE(!activity.Update(sample, 103.075, true));
    EXPECT_TRUE(!activity.Update(sample, 103.149, true));
    EXPECT_TRUE(activity.Update(sample, 103.151, true));
    EXPECT_TRUE(!activity.Update(sample, 103.400, true)); // a gap breaks the debounce
    sample.lin_vel = {};
    sample.ang_vel = {0.251, 0, 0};
    EXPECT_TRUE(!activity.Update(sample, 103.450, false)); // optical loss resets qualified motion
    EXPECT_TRUE(!activity.Update(sample, 103.500, true));
    EXPECT_TRUE(!activity.Update(sample, 103.575, true));
    EXPECT_TRUE(activity.Update(sample, 103.651, true));

    sample.tracking_valid = false;
    sample.trackpad_touch = sample.a_touch = true;
    sample.trigger = sample.grip_force = 0.15f;
    sample.trackpad_force = 0.24f;
    sample.stick_x = -0.20f;
    EXPECT_TRUE(!activity.Update(sample, 104.0, false)); // touch and subthreshold analog values aren't activity
    sample.trigger = 0.151f;
    EXPECT_TRUE(activity.Update(sample, 104.01, false));
    sample.trigger = 0;
    sample.grip_force = 0.151f;
    EXPECT_TRUE(activity.Update(sample, 104.02, false));
    sample.grip_force = 0;
    sample.trackpad_force = 0.25f;
    EXPECT_TRUE(activity.Update(sample, 104.03, false));
    sample.trackpad_force = 0;
    sample.stick_x = -0.201f;
    EXPECT_TRUE(activity.Update(sample, 104.04, false));
    sample.stick_x = 0;
    sample.a_click = true;
    EXPECT_TRUE(activity.Update(sample, 104.05, false)); // a real button counts even without tracking
    sample.charging = true;
    EXPECT_TRUE(!activity.Update(sample, 104.06, true));

    pib::BridgeConfig cfg;
    pib::PowerManager pm(cfg);
    pib::PowerInputs in{};
    in.headset_reachable = in.hmd_pose_valid = true;
    in.devices = {
        {"idle", true, false, true, false, false, false},
        {"moving", true, false, true, false, true, false},
        {"button", true, false, true, false, false, false},
    };
    auto step = [&](double time) {
        in.now_sec = time;
        return pm.Evaluate(in);
    };
    EXPECT_TRUE(step(1).wake_base_stations);
    pib::ControllerPowerActivity idle, moving, button;
    sample = {};
    sample.connected = true;
    sample.lin_vel = {0.2, 0, 0};
    in.devices[0].any_button_or_motion = idle.Update(sample, 250.0, false);
    sample.tracking_valid = true;
    in.devices[1].any_button_or_motion = moving.Update(sample, 250.0, true);
    sample.a_click = true;
    in.devices[2].any_button_or_motion = button.Update(sample, 250.0, false);
    EXPECT_TRUE(step(250).power_off_devices.empty());
    in.devices[2].any_button_or_motion = false;
    sample.a_click = false;
    in.devices[1].any_button_or_motion = moving.Update(sample, 250.075, true);
    EXPECT_TRUE(step(250.075).power_off_devices.empty());
    in.devices[1].any_button_or_motion = moving.Update(sample, 250.151, true);
    sample.lin_vel = {};
    EXPECT_TRUE(step(250.151).power_off_devices.empty());
    in.devices[1].any_button_or_motion = moving.Update(sample, 251.0, true);
    in.devices[0].any_button_or_motion = idle.Update(sample, 300.999, true);
    EXPECT_TRUE(step(300.999).power_off_devices.empty());
    const auto off = step(301);
    EXPECT_TRUE(off.want_pico_bridge_active && !off.sleep_base_stations && pm.bs_state() == pib::BaseStationState::Awake);
    EXPECT_TRUE(off.power_off_devices.size() == 1 && off.power_off_devices[0].serial == "idle" &&
                off.power_off_devices[0].reason == "controller_idle");
}

void TestPrewearWakeAndSleep() {
    pib::BridgeConfig cfg;
    cfg.head_tracker_serial = "head";
    pib::PowerManager pm(cfg);
    pib::PowerInputs in{};
    in.headset_reachable = true;
    in.devices = {
        {"head", false, true, false, false, false, false},
        {"left", true, false, false, false, false, false},
        {"body", false, true, true, false, false, true},
        {"charging", true, false, true, true, false, true},
    };
    auto step = [&](double time) {
        in.now_sec = time;
        return pm.Evaluate(in);
    };
    EXPECT_TRUE(!step(1).wake_base_stations && !step(60).wake_base_stations);
    EXPECT_TRUE(pm.bs_state() == pib::BaseStationState::UnknownAsleep);

    // Tracker-only wake while the headset is still reachable but has never sent a pose.
    in.devices[0].connected = true;
    const auto tracker = step(70);
    EXPECT_TRUE(tracker.wake_base_stations && !tracker.want_pico_bridge_active);
    EXPECT_TRUE(tracker.bs_reason == "prewear_input" && pm.bs_state() == pib::BaseStationState::GraceCountdown);
    const auto tracker_idle = step(190);
    EXPECT_TRUE(!tracker_idle.sleep_base_stations && tracker_idle.power_off_devices.size() == 1 &&
                tracker_idle.power_off_devices[0].serial == "head");
    in.devices[0].connected = false;
    EXPECT_TRUE(!step(249.99).sleep_base_stations);
    const auto unused_tracker = step(250);
    EXPECT_TRUE(unused_tracker.sleep_base_stations && !unused_tracker.want_pico_bridge_active);
    EXPECT_TRUE(unused_tracker.power_off_devices.empty());
    EXPECT_TRUE(!step(251).wake_base_stations); // stale connected state cannot re-arm

    // Knuckles can also wake from fully offline. A new activity edge extends
    // the window once; keeping the button held does not renew it.
    in.headset_reachable = false;
    in.devices[0].connected = false;
    in.devices[1].connected = true;
    const auto controller = step(260);
    EXPECT_TRUE(controller.wake_base_stations && !controller.want_pico_bridge_active);
    in.headset_reachable = true; // heartbeat returning without a pose does not activate the bridge
    EXPECT_TRUE(!step(270).want_pico_bridge_active);
    in.devices[1].any_button_or_motion = true;
    EXPECT_TRUE(!step(310).wake_base_stations); // bases already on; extend existing window
    EXPECT_TRUE(!step(440).sleep_base_stations && !step(489.99).sleep_base_stations);
    const auto prewear_sleep = step(490);
    EXPECT_TRUE(prewear_sleep.sleep_base_stations && pm.bs_state() == pib::BaseStationState::UnknownAsleep);
    EXPECT_TRUE(prewear_sleep.power_off_devices.size() == 1 && prewear_sleep.power_off_devices[0].serial == "left" &&
                prewear_sleep.power_off_devices[0].reason == "bs_sleep_sync");
    EXPECT_TRUE(!step(491).wake_base_stations);
    in.devices[1].any_button_or_motion = false;
    EXPECT_TRUE(!step(492).wake_base_stations);
    in.devices[1].any_button_or_motion = true;
    EXPECT_TRUE(step(493).wake_base_stations);

    // First valid pose promotes the pending wake without an extra BLE write.
    in.hmd_pose_valid = true;
    const auto worn = step(500);
    EXPECT_TRUE(worn.want_pico_bridge_active && !worn.wake_base_stations && pm.bs_state() == pib::BaseStationState::Awake);
    in.hmd_pose_valid = false;
    EXPECT_TRUE(step(520).want_pico_bridge_active && step(579.99).want_pico_bridge_active);
    const auto taken_off = step(580);
    EXPECT_TRUE(!taken_off.want_pico_bridge_active && taken_off.bs_reason == "sustained_no_pose");
    EXPECT_TRUE(!step(759.99).sleep_base_stations);
    EXPECT_TRUE(step(760).sleep_base_stations && pm.bs_state() == pib::BaseStationState::UnknownAsleep);
    EXPECT_TRUE(!step(761).wake_base_stations);
}

void TestBidirectionalControllerArbitration() {
    using Source = pib::ControllerSource;
    pib::ControllerArbiter arbiter;
    pib::ArbitrationInputs in{};
    in.headset_reachable = in.alignment_locked = true;
    in.phys_pico_mask = 3;
    in.hands[0] = {"left", true, true, 0};
    const auto step = [&](uint64_t time) {
        in.now_ms = time;
        return arbiter.Evaluate(in);
    };
    EXPECT_TRUE(step(1000).source == Source::Pico);
    in.hands[0].intent_mask = 1;
    EXPECT_TRUE(step(1000).source == Source::Pico); // same-tick input belongs to the baseline
    in.hands[0].intent_mask = 0;
    EXPECT_TRUE(step(1010).ControllerFrameFlags() == 0);
    in.hands[0].intent_mask = 1;
    const auto takeover = step(1020);
    EXPECT_TRUE(takeover.source == Source::Knuckles && std::string_view(takeover.reason) == "knuckles_intent");
    EXPECT_TRUE(takeover.ControllerFrameFlags() == (PIB_FLAG_ACTIVE | PIB_FLAG_PREFER_VIRTUAL));
    EXPECT_TRUE(step(1030).source == Source::Knuckles); // idle native links alone cannot take over

    in.phys_user_active = true;
    in.hands[0].intent_mask = 3;
    const auto off = step(1040);
    EXPECT_TRUE(off.source == Source::Pico && std::string_view(off.reason) == "phys_user_active");
    EXPECT_TRUE(off.ControllerFrameFlags() == 0 && !off.prewake_knuckles);
    in.hands[0].intent_mask = 7;
    EXPECT_TRUE(step(1050).source == Source::Pico); // a new input during native activity cannot win
    in.phys_user_active = false;
    EXPECT_TRUE(step(1060).source == Source::Pico); // held virtual controls do not become fresh on release
    EXPECT_TRUE(step(1400).source == Source::Pico);
    in.hands[0].intent_mask = 0;
    EXPECT_TRUE(step(1410).source == Source::Pico);

    pib::ControllerPowerActivity activity;
    pib::LighthouseControllerSample moving{};
    moving.connected = moving.tracking_valid = true;
    moving.lin_vel = {0.2, 0, 0};
    in.hands[0].intent_mask = activity.Update(moving, 1.500, true);
    EXPECT_TRUE(step(1500).source == Source::Pico);
    in.hands[0].intent_mask = activity.Update(moving, 1.575, true);
    EXPECT_TRUE(step(1575).source == Source::Pico);
    in.hands[0].intent_mask = activity.Update(moving, 1.651, true);
    EXPECT_TRUE(step(1651).source == Source::Knuckles);
    in.hands[0].tracking_valid = false;
    EXPECT_TRUE(step(1700).source == Source::Knuckles);
    EXPECT_TRUE(step(1999).source == Source::Knuckles);
    const auto lost = step(2000);
    EXPECT_TRUE(lost.source == Source::Pico && std::string_view(lost.reason) == "knuckles_tracking_lost");
    in.hands[0].tracking_valid = true;
    EXPECT_TRUE(step(2010).source == Source::Pico); // recovery is not a fresh gesture
    in.hands[0].intent_mask |= 2;
    EXPECT_TRUE(step(2020).source == Source::Knuckles); // a different key is fresh even while already moving
    in.hands[0].available = false;
    EXPECT_TRUE(step(2030).source == Source::Pico); // no wait when all disconnect
    in.hands[0] = {"left", true, true, 0};
    in.phys_pico_mask = 0;
    EXPECT_TRUE(step(2040).source == Source::Knuckles);
    in.steamvr_active = true;
    EXPECT_TRUE(step(2050).source == Source::SteamVR && step(2051).ControllerFrameFlags() == 0);
    in.steamvr_active = false;
    in.phys_pico_mask = 3;
    in.hands[0].intent_mask = 4;
    EXPECT_TRUE(step(2060).source == Source::Pico);
    EXPECT_TRUE(step(2070).source == Source::Pico);
    in.headset_reachable = false;
    EXPECT_TRUE(step(2080).source == Source::None);
}

void TestArbitrationPrewakeAndAlignment() {
    using Source = pib::ControllerSource;
    pib::ControllerArbiter arbiter;
    pib::PowerManager power({});
    pib::ArbitrationInputs in{};
    in.headset_reachable = true;
    in.phys_pico_mask = 3;
    in.hands[0] = {"left", true, false, 0};
    in.hands[1] = {"right", true, true, 0};
    const auto step = [&](uint64_t time) {
        in.now_ms = time;
        return arbiter.Evaluate(in);
    };
    pib::PowerInputs pin{};
    pin.headset_reachable = pin.hmd_pose_valid = true;
    pin.devices = {{"left", true, false, true, false, false, false}};
    const auto pwr = [&](uint64_t time, const pib::ArbitrationDecision& decision) {
        pin.now_sec = time / 1000.0;
        pin.phys_pico_controllers_active = decision.source == Source::Pico;
        pin.knuckles_prewake_requested = decision.prewake_knuckles;
        return power.Evaluate(pin);
    };
    EXPECT_TRUE(!pwr(1000, step(1000)).wake_base_stations);
    in.hands[0].intent_mask = 1;
    const auto preparing = step(1020);
    EXPECT_TRUE(preparing.source == Source::Pico && preparing.prewake_knuckles && preparing.ControllerFrameFlags() == 0);
    const auto wake = pwr(1020, preparing);
    EXPECT_TRUE(wake.wake_base_stations && !wake.want_pico_bridge_active && wake.bs_reason == "prewear_input");
    EXPECT_TRUE(!step(1030).prewake_knuckles); // one edge, not a held-level renewal
    in.alignment_locked = true;
    EXPECT_TRUE(step(1040).source == Source::Pico); // other hand's tracked pose does not qualify this intent
    in.hands[0].tracking_valid = true;
    const auto ready = step(1060);
    EXPECT_TRUE(ready.source == Source::Knuckles && pwr(1060, ready).want_pico_bridge_active);
    EXPECT_TRUE(power.bs_state() == pib::BaseStationState::Awake);
    in.phys_user_active = true;
    const auto yielded = pwr(1070, step(1070));
    EXPECT_TRUE(!yielded.want_pico_bridge_active && power.bs_state() == pib::BaseStationState::GraceCountdown);
    EXPECT_TRUE(yielded.bs_reason == "physical_pico");

    in.phys_user_active = false;
    in.alignment_locked = false;
    in.hands[0].intent_mask = 2;
    EXPECT_TRUE(step(1100).prewake_knuckles);
    in.alignment_locked = true;
    EXPECT_TRUE(step(11100).source == Source::Pico); // stale prewake may not grant a lease
}

void TestKnucklesHandContactAndMotion() {
    pib::ControllerPowerActivity activity;
    pib::LighthouseControllerSample sample{};
    sample.connected = sample.tracking_valid = true;
    sample.input_known = true;
    const auto state = [&] { return activity.UpdateHandSwitch(sample, 1.0, true); };
    EXPECT_TRUE(!state().trackpad_known && !state().putdown_ready); // Other actions can be active.
    sample.trackpad_touch_known = true;
    sample.grip_force = sample.stick_x = sample.trigger = sample.trackpad_force = 1;
    sample.finger_curl.fill(1);
    sample.a_click = sample.b_touch = sample.system_touch = sample.grip_touch = true;
    sample.a_touch = sample.trigger_touch = true;
    sample.lin_vel.x = 0.04;
    sample.ang_vel.y = 0.40;
    EXPECT_TRUE(state().stationary && state().putdown_ready && !state().pickup_ready);
    sample.lin_vel.x = 0.04001;
    EXPECT_TRUE(!state().putdown_ready);
    sample.lin_vel.x = 0;
    sample.ang_vel.y = 0.40001;
    EXPECT_TRUE(!state().putdown_ready);
    sample.trackpad_touch = true;
    sample.lin_vel.x = 0.02;
    sample.ang_vel.y = 0.15;
    EXPECT_TRUE(state().trackpad_touched && !state().moving && !state().putdown_ready);
    sample.ang_vel.y = 0.15001;
    EXPECT_TRUE(state().pickup_ready);
    sample.ang_vel.y = 0;
    sample.lin_vel.x = 0.02001;
    EXPECT_TRUE(state().pickup_ready);
    sample.trackpad_touch_known = false;
    EXPECT_TRUE(state().moving && !state().trackpad_touched && !state().pickup_ready);
    sample.trackpad_touch_known = true;
    EXPECT_TRUE(!activity.UpdateHandSwitch(sample, 1.0, false).pickup_ready);
    sample.ang_vel.z = std::numeric_limits<double>::quiet_NaN();
    EXPECT_TRUE(!state().pose_known && !state().moving && !state().stationary);
    sample.ang_vel = {};
    sample.tracking_valid = false;
    EXPECT_TRUE(!state().pose_known && state().trackpad_touched);
    sample.charging = true;
    EXPECT_TRUE(!state().trackpad_known);
    sample.charging = sample.connected = false;
    EXPECT_TRUE(!state().trackpad_known);

#ifdef PIB_WITH_LIBLH
    lh::ControllerInput openhouse{};
    pib::CopyIndexInput(openhouse, sample);
    EXPECT_TRUE(!sample.trackpad_touch_known);
    openhouse.hostTime = 3.0;
    openhouse.systemTouch = true;
    openhouse.fingerIndex = 0.30;
    openhouse.fingerMiddle = 0.20;
    openhouse.fingerRing = 0.10;
    openhouse.fingerPinky = 0.05;
    pib::CopyIndexInput(openhouse, sample);
    EXPECT_TRUE((sample.input_known && sample.trackpad_touch_known && sample.system_touch &&
                 sample.finger_curl == std::array<float, 4>{0.30f, 0.20f, 0.10f, 0.05f}));
#endif
}

void TestKnucklesHandTrackingArbitration() {
    using Source = pib::ControllerSource;
    pib::ControllerArbiter arbiter;
    pib::ArbitrationInputs in{};
    in.headset_reachable = in.alignment_locked = true;
    const pib::HandSwitchActivity resting{.trackpad_known = true, .pose_known = true,
                                          .stationary = true, .putdown_ready = true};
    const pib::HandSwitchActivity contact{.trackpad_known = true, .trackpad_touched = true};
    const pib::HandSwitchActivity pickup{.trackpad_known = true, .trackpad_touched = true,
                                         .pose_known = true, .moving = true, .pickup_ready = true};
    in.hands = {{{"left", true, true, 0, contact}, {"right", true, true, 0, resting}}};
    const auto step = [&](uint64_t time) {
        in.now_ms = time;
        return arbiter.Evaluate(in);
    };
    const auto start = step(1000);
    EXPECT_TRUE(start.source == Source::Knuckles);
    in.knuckles_streaming = true;
    EXPECT_TRUE(step(15'000).source == Source::Knuckles); // motionless but held
    in.hands[0].hand_switch = resting;
    EXPECT_TRUE(step(16'000).source == Source::Knuckles);
    in.hands[1].hand_switch = {};
    EXPECT_TRUE(step(17'499).source == Source::Knuckles); // unknown input interrupts putdown
    in.hands[1].hand_switch = resting;
    EXPECT_TRUE(step(17'500).source == Source::Knuckles);
    EXPECT_TRUE(step(18'499).source == Source::Knuckles);
    const auto hands = step(18'500);
    EXPECT_TRUE(hands.source == Source::Hand && hands.ControllerFrameFlags() == 0);
    EXPECT_TRUE(std::string_view(hands.reason) == "knuckles_putdown" &&
                std::string_view(pib::ControllerSourceName(hands.source)) == "hand");

    pib::VirtualControllerState headset;
    PibControllerFramePacket fp{};
    fp.hdr.seq = 1;
    fp.flags = start.ControllerFrameFlags() | PIB_FLAG_SUPPRESS_HAND;
    fp.lease_ms = PIB_DEFAULT_LEASE_MS;
    fp.hands[0].connected = 1;
    headset.ApplyFrame(fp, 18'999, 18'999 * kNsPerMs, false);
    EXPECT_TRUE(headset.ShouldSuppressHandTracking(18'999));
    PibControllerFramePacket off{};
    off.hdr.seq = 2;
    off.flags = hands.ControllerFrameFlags();
    EXPECT_TRUE(headset.ApplyFrame(off, 19'000, 19'000 * kNsPerMs, false).frame_applied);
    EXPECT_TRUE(!headset.ShouldSuppressHandTracking(19'000) && headset.SnapshotLiveState(19'000).active_mask == 0);

    in.knuckles_streaming = false;
    in.hands[0].intent_mask = 1u << 12; // bare movement from the old PICO-intent path
    in.hands[0].hand_switch = {};
    const auto bump = step(19'100);
    EXPECT_TRUE(bump.source == Source::Hand && !bump.prewake_knuckles);
    in.hands[0].hand_switch = contact;
    in.hands[1].hand_switch = {.trackpad_known = true, .pose_known = true, .moving = true};
    const auto touched = step(19'200);
    EXPECT_TRUE(touched.source == Source::Hand && touched.prewake_knuckles);
    EXPECT_TRUE(step(19'250).source == Source::Hand);
    in.hands[0].hand_switch = pickup;
    // A real pickup can wait for alignment, but cannot grant a lease indefinitely.
    auto warming = arbiter;
    auto delayed = in;
    delayed.alignment_locked = false;
    EXPECT_TRUE(warming.Evaluate(delayed).source == Source::Hand);
    delayed.hands[0].hand_switch = contact;
    delayed.alignment_locked = true;
    auto expired = warming;
    delayed.now_ms += 29'999;
    EXPECT_TRUE(warming.Evaluate(delayed).source == Source::Knuckles);
    ++delayed.now_ms;
    EXPECT_TRUE(expired.Evaluate(delayed).source == Source::Hand);
    const auto picked = step(19'301);
    EXPECT_TRUE(picked.source == Source::Knuckles && picked.ControllerFrameFlags() == start.ControllerFrameFlags());
    EXPECT_TRUE(std::string_view(picked.reason) == "knuckles_pickup");
    fp.hdr.seq = 4;
    EXPECT_TRUE(headset.ApplyFrame(fp, 19'301, 19'301 * kNsPerMs, false).frame_applied);
    EXPECT_TRUE(headset.ShouldSuppressHandTracking(19'301));

    in.knuckles_streaming = true;
    in.hands[0].hand_switch = in.hands[1].hand_switch = resting;
    EXPECT_TRUE(step(20'000).source == Source::Knuckles);
    EXPECT_TRUE(step(21'500).source == Source::Hand);
    in.knuckles_streaming = false;
    in.hands[0].tracking_valid = false;
    in.hands[0].hand_switch = contact; // input even while bases are asleep
    const auto waking = step(22'000);
    EXPECT_TRUE(waking.source == Source::Hand && waking.prewake_knuckles);
    EXPECT_TRUE(step(32'001).source == Source::Hand); // the other hand's pose does not qualify
    in.hands[0].tracking_valid = true;
    EXPECT_TRUE(step(32'500).source == Source::Hand); // contact alone still cannot pick up
    in.hands[0].hand_switch = pickup;
    EXPECT_TRUE(step(33'000).source == Source::Knuckles);

    in.phys_pico_mask = 1;
    in.phys_user_active = true;
    EXPECT_TRUE(step(33'010).source == Source::Pico);
    in.phys_user_active = false;
    EXPECT_TRUE(step(33'020).source == Source::Pico); // old intent not replayed
    in.hands[0].intent_mask |= 2;
    EXPECT_TRUE(step(33'030).source == Source::Knuckles);
    in.steamvr_active = true;
    EXPECT_TRUE(step(33'040).source == Source::SteamVR);

    pib::BridgeConfig cfg;
    cfg.auto_release_for_hand_tracking = false;
    pib::ControllerArbiter disabled(cfg);
    in = {};
    in.headset_reachable = in.alignment_locked = in.knuckles_streaming = true;
    in.hands[0] = {"left", true, true, 0, resting};
    EXPECT_TRUE(disabled.Evaluate(in).source == Source::Knuckles);
    in.now_ms = 1500;
    EXPECT_TRUE(disabled.Evaluate(in).source == Source::Knuckles);
    in.now_ms = 15'000;
    EXPECT_TRUE(disabled.Evaluate(in).source == Source::Knuckles);
}

void TestPerHandSwitchTimers() {
    using Source = pib::ControllerSource;
    pib::HandSwitchPolicy policy;
    pib::ControllerPowerActivity activity;
    std::array<pib::LighthouseControllerSample, 2> samples{};
    auto& left = samples[0];
    auto& right = samples[1];
    left.serial = "left";
    right.serial = "right";
    for (auto& sample : samples)
        sample.connected = sample.trackpad_touch_known = sample.tracking_valid = true;
    const auto tick = [&](uint64_t ms) {
        std::array<pib::ArbitrationHand, 2> sides{};
        for (size_t i = 0; i < sides.size(); ++i) {
            const auto& s = samples[i];
            sides[i] = {s.serial, s.connected, s.tracking_valid, 0, activity.UpdateHandSwitch(s, 0, true)};
        }
        return policy.Evaluate(ms, sides, 1000);
    };
    left.trackpad_touch = true;
    right.lin_vel.x = 0.021;
    EXPECT_TRUE(tick(0) == Source::None); // Cross-hand touch and motion.
    left.ang_vel.y = 0.151;
    EXPECT_TRUE(tick(1) == Source::Knuckles);
    left.trackpad_touch = false;
    EXPECT_TRUE(tick(10) == Source::Knuckles);
    right.trackpad_touch_known = false;
    EXPECT_TRUE(tick(1009) == Source::Knuckles);
    right.trackpad_touch_known = true;
    EXPECT_TRUE(tick(1010) == Source::Knuckles);
    right.tracking_valid = false;
    EXPECT_TRUE(tick(2009) == Source::Knuckles);
    right.tracking_valid = true;
    EXPECT_TRUE(tick(2010) == Source::Knuckles);
    right.serial = "replacement";
    EXPECT_TRUE(tick(3009) == Source::Knuckles);
    EXPECT_TRUE(tick(4008) == Source::Knuckles);
    EXPECT_TRUE(tick(4009) == Source::Hand);
    left.connected = right.connected = false;
    EXPECT_TRUE(tick(4010) == Source::None);
    left.connected = true;
    EXPECT_TRUE(tick(4020) == Source::None);
    EXPECT_TRUE(tick(4000) == Source::None); // Clock rollback starts a new interval.
    EXPECT_TRUE(tick(4999) == Source::None);
    EXPECT_TRUE(tick(5000) == Source::Hand);
}

void TestHandTrackingPowerGrace() {
    pib::BridgeConfig cfg;
    cfg.head_tracker_serial = "head";
    pib::PowerManager pm(cfg);
    pib::PowerInputs in{};
    in.headset_reachable = in.hmd_pose_valid = true;
    in.devices = {{"left", true, false, true, false, true, false},
                  {"head", false, true, true, false, true, false}};
    const auto step = [&](double time) {
        in.now_sec = time;
        return pm.Evaluate(in);
    };
    in.devices[0].controller_held = true;
    EXPECT_TRUE(step(0).want_pico_bridge_active);
    const auto held = step(400);
    EXPECT_TRUE(held.want_pico_bridge_active && held.power_off_devices.empty());
    in.devices[0].controller_held = false;
    in.hand_tracking_active = true;
    const auto released = step(402);
    EXPECT_TRUE(!released.want_pico_bridge_active && !released.sleep_base_stations &&
                released.bs_reason == "hand_tracking" && pm.bs_state() == pib::BaseStationState::GraceCountdown);
    EXPECT_TRUE(!step(522).sleep_base_stations && step(522).power_off_devices.empty());
    in.hand_tracking_active = false;
    const auto quickly_picked = step(581);
    EXPECT_TRUE(quickly_picked.want_pico_bridge_active && !quickly_picked.wake_base_stations &&
                pm.bs_state() == pib::BaseStationState::Awake);
    in.hand_tracking_active = true;
    EXPECT_TRUE(!step(582).sleep_base_stations);
    EXPECT_TRUE(!step(761.99).sleep_base_stations);
    const auto sleep = step(762);
    EXPECT_TRUE(sleep.sleep_base_stations && sleep.power_off_devices.empty() &&
                pm.bs_state() == pib::BaseStationState::UnknownAsleep);
    EXPECT_TRUE(step(800).power_off_devices.empty()); // still available for touch-to-wake
    in.knuckles_prewake_requested = true;
    const auto prewake = step(810);
    EXPECT_TRUE(prewake.wake_base_stations && !prewake.want_pico_bridge_active);
    in.knuckles_prewake_requested = in.hand_tracking_active = false;
    in.devices[0].controller_held = true;
    const auto resumed = step(818);
    EXPECT_TRUE(resumed.want_pico_bridge_active && resumed.power_off_devices.empty() &&
                pm.bs_state() == pib::BaseStationState::Awake);
}

void TestVirtualPhysicalHandoff() {
    static_assert(sizeof(PibControllerFramePacket) == 232 && offsetof(PibControllerFramePacket, flags) == 36);
    static_assert(sizeof(PibHmdPosePacket) == 68 && offsetof(PibHmdPosePacket, status_flags) == 64);
    static_assert(PIB_VERSION == 1 && PIB_FLAG_PREFER_VIRTUAL == 0x10 && PIB_STATUS_PHYS_USER_ACTIVE == 0x80);
    pxrControllerInputData_ raw{};
    raw.left_stick_x = raw.right_stick_y = 88;
    raw.right_stick_x = raw.left_stick_y = 168;
    raw.left_trigger = raw.right_grip = 40;
    raw.touches = ~0u;
    EXPECT_TRUE(!pib::DetectPhysicalUserInput(raw));
    raw.right_stick_y = 87;
    EXPECT_TRUE(pib::DetectPhysicalUserInput(raw) && !pib::DetectPhysicalUserInput(raw, 1));
    raw.right_stick_y = 88;
    raw.left_stick_x = 169;
    EXPECT_TRUE(pib::DetectPhysicalUserInput(raw, 1));
    raw.left_stick_x = 128;
    raw.left_trigger = 41;
    EXPECT_TRUE(pib::DetectPhysicalUserInput(raw));
    raw.left_trigger = 40;
    raw.right_grip = 41;
    EXPECT_TRUE(pib::DetectPhysicalUserInput(raw));
    raw.right_grip = 40;
    raw.buttons = PIB_BTN_AX | (PIB_BTN_BY << 16);
    EXPECT_TRUE(pib::DetectPhysicalUserInput(raw) && !pib::DetectPhysicalUserInput(raw, 0));

    pib::VirtualControllerState headset;
    headset.UpdatePhysicalState(true, true);
    PibControllerFramePacket frame{};
    frame.hdr.seq = 10;
    frame.flags = PIB_FLAG_ACTIVE;
    frame.lease_ms = 2000;
    frame.hands[0].connected = frame.hands[1].connected = 1;
    frame.hands[0].buttons = PIB_BTN_GRIP;
    frame.hands[1].buttons = PIB_BTN_TRIGGER;
    frame.hands[0].system_button = 1;
    auto tr = headset.ApplyFrame(frame, 100, 100 * kNsPerMs, false);
    EXPECT_TRUE(tr.frame_applied && tr.key_event_count == 0 && !headset.IsAnyVirtualActive(100));
    auto merged = raw;
    headset.MergeInputData(&merged, 100);
    EXPECT_TRUE(std::memcmp(&raw, &merged, sizeof(raw)) == 0);

    ++frame.hdr.seq;
    frame.flags |= PIB_FLAG_PREFER_VIRTUAL;
    tr = headset.ApplyFrame(frame, 110, 110 * kNsPerMs, false);
    EXPECT_TRUE(headset.PrefersVirtual(110) && headset.IsVirtualHandActive(0, 110) && headset.IsVirtualHandActive(1, 110));
    EXPECT_TRUE(!headset.IsPhysicalHandVisible(0, 110) && headset.phys_left() && headset.phys_right());
    EXPECT_TRUE(!tr.connect_changed[0] && !tr.connect_changed[1]); // same visible hand slots
    EXPECT_TRUE(tr.key_event_count == 1 && tr.key_events[0].is_down == 1);
    headset.MergeInputData(&merged, 110);
    EXPECT_TRUE(merged.buttons == (PIB_BTN_GRIP | (PIB_BTN_TRIGGER << 16)) && merged.touches == 0);
    const auto live = headset.SnapshotLiveState(110);
    PibLiveHandInput hand_input{};
    EXPECT_TRUE(live.active_mask == 3 && live.input_valid_mask == 3 &&
                pib::ReadLiveHandInput(live, 110, 1, hand_input) && hand_input.buttons == PIB_BTN_TRIGGER);

    ++frame.hdr.seq;
    frame.hands[1].connected = 0;
    tr = headset.ApplyFrame(frame, 120, 120 * kNsPerMs, false);
    EXPECT_TRUE(!tr.connect_changed[0] && tr.connect_changed[1] && tr.connect_state[1] == 0);
    EXPECT_TRUE(headset.SnapshotLiveState(120).active_mask == 1);
    merged = raw;
    headset.MergeInputData(&merged, 120);
    EXPECT_TRUE(merged.buttons == PIB_BTN_GRIP && merged.right_grip == 0 && merged.right_stick_x == 128);

    PibControllerFramePacket off{};
    off.hdr.seq = frame.hdr.seq + 1;
    tr = headset.ApplyFrame(off, 130, 130 * kNsPerMs, false);
    EXPECT_TRUE(tr.frame_applied && !headset.PrefersVirtual(130) && headset.IsPhysicalHandVisible(1, 130));
    EXPECT_TRUE(!tr.connect_changed[0] && tr.connect_changed[1] && tr.connect_state[1] == 1);
    EXPECT_TRUE(tr.key_event_count == 1 && tr.key_events[0].keycode == PXR_VKEY_HOME && tr.key_events[0].is_down == 0);
    EXPECT_TRUE(!headset.ApplyFrame(frame, 131, 131 * kNsPerMs, false).frame_applied); // reordered ON cannot restore old Home
    EXPECT_TRUE(headset.SnapshotLiveState(131).active_mask == 0);
    merged = raw;
    headset.MergeInputData(&merged, 131);
    EXPECT_TRUE(std::memcmp(&raw, &merged, sizeof(raw)) == 0);
}

void TestHeadsetVirtualStateAndAbi() {
    pib::VirtualControllerState st;

    // Build an active controller frame
    PibControllerFramePacket fp{};
    fp.hdr.seq = 1;
    fp.flags = PIB_FLAG_ACTIVE | PIB_FLAG_SUPPRESS_HAND | PIB_FLAG_MAIN_HAND_RIGHT | PIB_FLAG_USE_EXPLICIT_GRIP;
    fp.lease_ms = 2000;
    fp.hands[0].connected = 1;
    fp.hands[0].tracking_valid = 1;
    fp.hands[0].buttons = PIB_BTN_AX | PIB_BTN_TRIGGER;
    fp.hands[0].touches = PIB_TOUCH_AX | PIB_TOUCH_THUMBSTICK;
    fp.hands[0].trigger = 200;
    fp.hands[0].grip = 120;
    fp.hands[0].stick_x = 192;
    fp.hands[0].stick_y = 64;
    fp.hands[0].battery_level = 4;
    fp.hands[0].pose_q[3] = 1.0f;
    fp.hands[0].pose_p[0] = -0.25f;
    fp.hands[0].pose_p[1] = 1.10f;
    fp.hands[0].pose_p[2] = -0.40f;

    fp.hands[1].connected = 1;
    fp.hands[1].tracking_valid = 1;
    fp.hands[1].buttons = PIB_BTN_BY | PIB_BTN_GRIP;
    fp.hands[1].touches = PIB_TOUCH_TRIGGER;
    fp.hands[1].trigger = 255;
    fp.hands[1].grip = 240;
    fp.hands[1].stick_x = 128;
    fp.hands[1].stick_y = 255;
    fp.hands[1].battery_level = 5;
    fp.hands[1].system_button = 1; // Home pressed!
    fp.hands[1].pose_q[3] = 1.0f;
    fp.hands[1].pose_p[0] = 0.25f;
    fp.hands[1].grip_q[3] = 1.0f;
    fp.hands[1].grip_p[0] = 0.27f;

    auto tr = st.ApplyFrame(fp, 1000, 300 * kNsPerMs, /*diff_home_key=*/false);
    EXPECT_TRUE(tr.connect_changed[0] && tr.connect_state[0] == 1);
    EXPECT_TRUE(tr.connect_changed[1] && tr.connect_state[1] == 1);
    EXPECT_TRUE(tr.active_input_changed && tr.active_input_type == PXR_ACTIVE_INPUT_CONTROLLER);
    EXPECT_TRUE(tr.key_event_count == 1 && tr.key_events[0].keycode == PXR_VKEY_HOME && tr.key_events[0].is_down == 1);
    EXPECT_TRUE(st.ShouldSuppressHandTracking(1000));
    EXPECT_TRUE(st.PreferredMainHand(1000) == 1);

    // Verify 32-byte pxrControllerInputData_ binary packing!
    pxrControllerInputData_ input{};
    st.MergeInputData(&input, 1500);
    EXPECT_TRUE((input.buttons & 0xFFFFu) == (PIB_BTN_AX | PIB_BTN_TRIGGER));
    EXPECT_TRUE((input.buttons >> 16) == (PIB_BTN_BY | PIB_BTN_GRIP));
    EXPECT_TRUE((input.touches & 0xFFFFu) == (PIB_TOUCH_AX | PIB_TOUCH_THUMBSTICK));
    EXPECT_TRUE((input.touches >> 16) == PIB_TOUCH_TRIGGER);
    EXPECT_TRUE(input.left_trigger == 200 && input.left_stick_x == 192 && input.left_battery == 4);
    EXPECT_TRUE(input.right_trigger == 255 && input.right_stick_y == 255 && input.right_battery == 5);

    // Verify 336-byte pxrTracking_ filling!
    pxrTracking_ trk{};
    EXPECT_TRUE(st.FillTrackingData(0, &trk, 1005));
    EXPECT_TRUE(trk.status == 1);
    EXPECT_NEAR(trk.local.px, -0.25, 1e-6);
    EXPECT_NEAR(trk.global.px, -0.25, 1e-6);
    EXPECT_TRUE(trk.local.timestamp_ns == 300 * kNsPerMs && trk.global.timestamp_ns == 300 * kNsPerMs);

    pxrPosef_ grip{};
    EXPECT_TRUE(st.FillExplicitGripPose(1, &grip, 1500));
    EXPECT_NEAR(grip.px, 0.27, 1e-6);

    // Physical PICO left controller connects -> takes priority over virtual left, right stays virtual!
    st.UpdatePhysicalState(true, false);
    EXPECT_TRUE(!st.IsVirtualHandActive(0, 1600));
    EXPECT_TRUE(st.IsVirtualHandActive(1, 1600));

    // 2s lease expires (1000 + 2000 = 3000 -> at 3001 ms) -> MUST auto-disconnect virtual right & release Home key!
    st.UpdatePhysicalState(false, false);
    auto tr_exp = st.Tick(3001, false);
    EXPECT_TRUE(!st.IsAnyVirtualActive(3001));
    EXPECT_TRUE(tr_exp.connect_changed[1] && tr_exp.connect_state[1] == 0);
    EXPECT_TRUE(tr_exp.key_event_count == 1 && tr_exp.key_events[0].keycode == PXR_VKEY_HOME && tr_exp.key_events[0].is_down == 0);

    // Session-restart sequence handling:
    // 1) Start an active session at seq=50; out-of-order seq=49 within lease must be ignored.
    fp.hdr.seq = 50;
    fp.hands[0].trigger = 123;
    st.ApplyFrame(fp, 4000, 3300 * kNsPerMs, false);
    EXPECT_TRUE(st.IsVirtualHandActive(0, 4000));
    fp.hdr.seq = 49;
    fp.hands[0].trigger = 222;
    EXPECT_TRUE(!st.ApplyFrame(fp, 4100, 3400 * kNsPerMs, false).frame_applied);
    pxrControllerInputData_ ooo_in{};
    st.MergeInputData(&ooo_in, 4100);
    EXPECT_TRUE(ooo_in.left_trigger == 123);

    // 2) After lease expires (4000 + 2000 < 7000), restarted PC daemon sends seq=2 (DISCOVER was seq=1) -> must accept!
    fp.hdr.seq = 2;
    fp.hands[0].trigger = 77;
    st.ApplyFrame(fp, 7000, 6300 * kNsPerMs, false);
    EXPECT_TRUE(st.IsVirtualHandActive(0, 7000));
    pxrControllerInputData_ restart_in{};
    st.MergeInputData(&restart_in, 7000);
    EXPECT_TRUE(restart_in.left_trigger == 77);
}

void TestSharedHomeAndMenuRouting() {
    pib::VirtualControllerState state;
    PibControllerFramePacket fp{};
    fp.flags = PIB_FLAG_ACTIVE;
    fp.lease_ms = 2000;
    fp.hands[1].connected = 1;
    fp.hands[1].buttons = PIB_BTN_AX | PIB_BTN_LEFT_MENU_REQUEST | PIB_BTN_APP; // mask out legacy Capture
    fp.hands[1].app_virtual_key = 1; // obsolete wire field must never emit 0x388
    uint64_t now = 1000;
    auto apply = [&](bool diff_home_key = false) {
        ++fp.hdr.seq;
        ++now;
        return state.ApplyFrame(fp, now, now * kNsPerMs, diff_home_key);
    };
    auto input = [&] {
        pxrControllerInputData_ data{};
        data.left_stick_x = 42;
        state.MergeInputData(&data, now);
        return data;
    };
    auto right_menu = apply();
    EXPECT_TRUE(!right_menu.connect_changed[0] && right_menu.connect_changed[1] && right_menu.key_event_count == 0);
    EXPECT_TRUE(!state.IsVirtualHandActive(0, now) && state.IsVirtualHandActive(1, now));
    EXPECT_TRUE(input().buttons == (0x00000008u | (PIB_BTN_AX << 16)) && input().left_stick_x == 42);

    fp.hands[0].connected = 1;
    fp.hands[0].buttons = PIB_BTN_APP;
    fp.hands[1].buttons = PIB_BTN_LEFT_MENU_REQUEST;
    fp.hands[0].system_button = fp.hands[1].system_button = 1;
    auto both_down = apply();
    EXPECT_TRUE(input().buttons == 0x00000008u);
    EXPECT_TRUE(both_down.key_event_count == 1 && both_down.key_events[0].keycode == PXR_VKEY_HOME &&
                both_down.key_events[0].is_down);

    fp.hands[0].buttons = 0;
    fp.hands[0].system_button = 0;
    auto left_released = apply();
    EXPECT_TRUE(left_released.key_event_count == 0 && input().buttons == 0x00000008u);
    fp.hands[1].buttons = 0;
    fp.hands[1].system_button = 0;
    auto right_released = apply();
    EXPECT_TRUE(right_released.key_event_count == 1 && right_released.key_events[0].keycode == PXR_VKEY_HOME &&
                !right_released.key_events[0].is_down && input().buttons == 0);

    fp.hands[0].buttons = PIB_BTN_APP;
    fp.hands[0].system_button = fp.hands[1].system_button = 1;
    auto split = apply(true);
    EXPECT_TRUE(input().buttons == 0x00000008u);
    EXPECT_TRUE(split.key_event_count == 2 && split.key_events[0].keycode == PXR_VKEY_LEFT_HOME &&
                split.key_events[1].keycode == PXR_VKEY_RIGHT_HOME);
    auto expired = state.Tick(now + 2001, true);
    EXPECT_TRUE(expired.key_event_count == 2 && !expired.key_events[0].is_down && !expired.key_events[1].is_down);
}

void TestUdpLoopbackEndToEnd() {
    const std::string token = "fedcba9876543210fedcba9876543210fedcba9876543210fedcba9876543210";
    uint8_t key[32]{};
    EXPECT_TRUE(pib_parse_hex_key(token.c_str(), key) == 1);

    // Mock headset UDP socket on 127.0.0.1 ephemeral port
    WSADATA wsa{};
    WSAStartup(MAKEWORD(2, 2), &wsa);
    SOCKET hmd_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    EXPECT_TRUE(hmd_sock != INVALID_SOCKET);
    u_long nb = 1;
    ioctlsocket(hmd_sock, FIONBIO, &nb);
    sockaddr_in hmd_addr{};
    hmd_addr.sin_family = AF_INET;
    hmd_addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    hmd_addr.sin_port = 0;
    EXPECT_TRUE(bind(hmd_sock, reinterpret_cast<sockaddr*>(&hmd_addr), sizeof(hmd_addr)) == 0);
    int hlen = sizeof(hmd_addr);
    getsockname(hmd_sock, reinterpret_cast<sockaddr*>(&hmd_addr), &hlen);
    uint16_t hmd_port = ntohs(hmd_addr.sin_port);

    // PC UdpBridge targeting mock headset
    pib::UdpBridge pc;
    std::string err;
    EXPECT_TRUE(pc.Open(token, "127.0.0.1", hmd_port, 0, &err));
    EXPECT_TRUE(pc.SendDiscover());

    // Headset receives DISCOVER, replies with HMD_POSE + HAPTIC
    uint8_t buf[1024]{};
    sockaddr_in pc_peer{};
    int plen = sizeof(pc_peer);
    Sleep(10);
    int n = recvfrom(hmd_sock, reinterpret_cast<char*>(buf), sizeof(buf), 0,
                     reinterpret_cast<sockaddr*>(&pc_peer), &plen);
    EXPECT_TRUE(n == static_cast<int>(sizeof(PibDiscoverPacket)));
    EXPECT_TRUE(pib_verify_packet(buf, static_cast<size_t>(n), key) == 1);

    PibHmdPosePacket hp{};
    hp.hdr.magic = PIB_MAGIC;
    hp.hdr.version = PIB_VERSION;
    hp.hdr.type = PIB_MSG_HMD_POSE;
    hp.hdr.payload_len = static_cast<uint16_t>(sizeof(hp) - sizeof(PibHeader));
    hp.hdr.seq = 1;
    hp.hmd_valid = 1;
    hp.hmd_q[3] = 1.0f;
    hp.hmd_p[1] = 1.65f;
    hp.status_flags = PIB_STATUS_HOOK_READY | PIB_STATUS_TRACKING_OK |
                      PIB_STATUS_FOCUS_KNOWN | PIB_STATUS_SYSTEM_UI_FOCUSED;
    pib_sign_packet(&hp, sizeof(hp), key);
    sendto(hmd_sock, reinterpret_cast<const char*>(&hp), sizeof(hp), 0,
           reinterpret_cast<sockaddr*>(&pc_peer), plen);

    PibHapticPacket hap{};
    hap.hdr.magic = PIB_MAGIC;
    hap.hdr.version = PIB_VERSION;
    hap.hdr.type = PIB_MSG_HAPTIC;
    hap.hdr.payload_len = static_cast<uint16_t>(sizeof(hap) - sizeof(PibHeader));
    hap.hdr.seq = 2;
    hap.hand = 1;
    hap.amplitude = 0.75f;
    hap.frequency = 160.0f;
    hap.duration_ms = 25;
    pib_sign_packet(&hap, sizeof(hap), key);
    sendto(hmd_sock, reinterpret_cast<const char*>(&hap), sizeof(hap), 0,
           reinterpret_cast<sockaddr*>(&pc_peer), plen);

    Sleep(10);
    pib::ReceivedHmdState rx_hmd{};
    std::vector<pib::ReceivedHapticEvent> rx_hap;
    pc.PollIncoming(5000, rx_hmd, rx_hap);
    EXPECT_TRUE(rx_hmd.valid && rx_hmd.hmd_pose_valid);
    EXPECT_TRUE(rx_hmd.status_flags == hp.status_flags);
    EXPECT_NEAR(rx_hmd.hmd_p[1], 1.65f, 1e-5);
    EXPECT_TRUE(rx_hap.size() == 1 && rx_hap[0].hand == 1 && rx_hap[0].duration_ms == 25);

    // Fixed-IP fallback broadcast discovery must still transmit and re-learn a migrated peer IP.
    EXPECT_TRUE(pc.SendDiscover(true));
    Sleep(10);
    EXPECT_TRUE(recvfrom(hmd_sock, reinterpret_cast<char*>(buf), sizeof(buf), 0, nullptr, nullptr) ==
                static_cast<int>(sizeof(PibDiscoverPacket)));
    SOCKET hmd_moved = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (hmd_moved != INVALID_SOCKET) {
        sockaddr_in moved_addr{};
        moved_addr.sin_family = AF_INET;
        moved_addr.sin_addr.s_addr = htonl(0x7F000002u); // 127.0.0.2
        moved_addr.sin_port = 0;
        if (bind(hmd_moved, reinterpret_cast<const sockaddr*>(&moved_addr), sizeof(moved_addr)) == 0) {
            hp.hdr.seq = 2;
            pib_sign_packet(&hp, sizeof(hp), key);
            sockaddr_in pc_dst{};
            pc_dst.sin_family = AF_INET;
            pc_dst.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            pc_dst.sin_port = htons(pc.LocalPort());
            sendto(hmd_moved, reinterpret_cast<const char*>(&hp), sizeof(hp), 0,
                   reinterpret_cast<const sockaddr*>(&pc_dst), sizeof(pc_dst));
            Sleep(10);
            pc.PollIncoming(5020, rx_hmd, rx_hap);
            EXPECT_TRUE(pc.PeerIp() == "127.0.0.2");
            // Restore peer to original mock socket for the controller frame check below.
            hp.hdr.seq = 3;
            pib_sign_packet(&hp, sizeof(hp), key);
            sendto(hmd_sock, reinterpret_cast<const char*>(&hp), sizeof(hp), 0,
                   reinterpret_cast<const sockaddr*>(&pc_peer), plen);
            Sleep(10);
            pc.PollIncoming(5040, rx_hmd, rx_hap);
            EXPECT_TRUE(pc.PeerIp() == "127.0.0.1");
        }
        closesocket(hmd_moved);
    }

    // PC sends controller frame -> headset VirtualControllerState applies it
    PibControllerFramePacket cf{};
    cf.flags = PIB_FLAG_ACTIVE;
    cf.lease_ms = 2000;
    cf.hands[0].connected = 1;
    cf.hands[0].tracking_valid = 1;
    cf.hands[0].trigger = 255;
    cf.hands[0].pose_q[3] = 1.0f;
    EXPECT_TRUE(pc.SendControllerFrame(cf));

    Sleep(10);
    n = recvfrom(hmd_sock, reinterpret_cast<char*>(buf), sizeof(buf), 0, nullptr, nullptr);
    EXPECT_TRUE(n == static_cast<int>(sizeof(PibControllerFramePacket)));
    EXPECT_TRUE(pib_verify_packet(buf, static_cast<size_t>(n), key) == 1);

    PibControllerFramePacket rx_cf{};
    std::memcpy(&rx_cf, buf, sizeof(rx_cf));
    pib::VirtualControllerState vst;
    vst.ApplyFrame(rx_cf, 5000, 5000 * kNsPerMs, false);
    EXPECT_TRUE(vst.IsVirtualHandActive(0, 5000));
    pxrControllerInputData_ out_in{};
    vst.MergeInputData(&out_in, 5000);
    EXPECT_TRUE(out_in.left_trigger == 255);

    // Headset reboot / sequence reset test:
    // Send seq=50 -> accepted; out-of-order seq=49 within 2.5s -> ignored; seq=2 after >=2.5s silence -> accepted!
    hp.hdr.seq = 50;
    hp.hmd_p[1] = 1.70f;
    pib_sign_packet(&hp, sizeof(hp), key);
    sendto(hmd_sock, reinterpret_cast<const char*>(&hp), sizeof(hp), 0,
           reinterpret_cast<sockaddr*>(&pc_peer), plen);
    Sleep(10);
    pc.PollIncoming(5100, rx_hmd, rx_hap);
    EXPECT_NEAR(rx_hmd.hmd_p[1], 1.70f, 1e-5);

    hp.hdr.seq = 49;
    hp.hmd_p[1] = 1.20f;
    pib_sign_packet(&hp, sizeof(hp), key);
    sendto(hmd_sock, reinterpret_cast<const char*>(&hp), sizeof(hp), 0,
           reinterpret_cast<sockaddr*>(&pc_peer), plen);
    Sleep(10);
    pc.PollIncoming(5200, rx_hmd, rx_hap);
    EXPECT_NEAR(rx_hmd.hmd_p[1], 1.70f, 1e-5);

    hp.hdr.seq = 2;
    hp.hmd_p[1] = 1.82f;
    pib_sign_packet(&hp, sizeof(hp), key);
    sendto(hmd_sock, reinterpret_cast<const char*>(&hp), sizeof(hp), 0,
           reinterpret_cast<sockaddr*>(&pc_peer), plen);
    Sleep(10);
    pc.PollIncoming(8000, rx_hmd, rx_hap);
    EXPECT_NEAR(rx_hmd.hmd_p[1], 1.82f, 1e-5);

    closesocket(hmd_sock);
    pc.Close();
}

void TestIndexToPicoMappingAndConfigRoundTrip() {
    pib::MountCalibration cal{};
    cal.valid = true;
    cal.hmd_scale = 1.0;
    pib::FollowSlamAligner aligner(cal);
    aligner.Update({}, true, 0.0, {}, true, 0.011);
    EXPECT_TRUE(aligner.IsLocked());

    pib::LighthouseControllerSample src{};
    src.connected = true;
    src.tracking_valid = true;
    src.battery_percent = 72;
    src.a_click = true;
    src.b_touch = true;
    src.system_click = true;
    src.trackpad_touch = true;
    src.trackpad_force = 0.25f;
    src.thumbstick_click = true;
    src.trigger = 0.90f;
    src.grip_force = 0.75f;
    src.stick_x = -0.5f;
    src.stick_y = 1.0f;
    src.world_from_head = {pib::Quat::Identity(), {0.2, 1.0, -0.5}};

    pib::HandOffsetConfig aim_off{{0.0, 0.0, 0.0}, 0.0, -35.0, 0.0};
    pib::HandOffsetConfig grip_off{};
    pib::IndexHandInputState input_state;
    PibControllerHand right = pib::MapIndexToPicoHand(src, true, aligner, aim_off, grip_off, input_state, 1000);
    EXPECT_TRUE(right.connected == 1 && right.tracking_valid == 1);
    EXPECT_TRUE(right.battery_level == 4);
    EXPECT_TRUE(right.system_button == 1);
    EXPECT_TRUE((right.buttons & (PIB_BTN_HOME | PIB_BTN_TOUCHPAD | PIB_BTN_APP)) == 0);
    EXPECT_TRUE((right.buttons & PIB_BTN_AX) != 0);
    EXPECT_TRUE((right.buttons & PIB_BTN_LEFT_MENU_REQUEST) == 0);
    EXPECT_TRUE(right.app_virtual_key == 0);
    EXPECT_TRUE((right.buttons & PIB_BTN_GRIP) != 0);
    EXPECT_TRUE((right.buttons & PIB_BTN_THUMBSTICK) != 0);
    EXPECT_TRUE((right.buttons & PIB_BTN_TRIGGER) == 0);
    EXPECT_TRUE((right.touches & PIB_TOUCH_BY) != 0);
    EXPECT_TRUE((right.touches & PIB_TOUCH_THUMBREST) != 0);
    EXPECT_TRUE(right.trigger == 0);
    EXPECT_TRUE(right.stick_y == 255);
    EXPECT_NEAR(right.grip_p[0], 0.2, 1e-5);
    EXPECT_NEAR(right.grip_p[1], 1.0, 1e-5);
    EXPECT_NEAR(right.grip_p[2], -0.5, 1e-5);

    // Config save/load round-trip in current working directory (avoids TEMP write restrictions)
    auto cfg = pib::BuildAutoDiscoveredConfig();
    cfg.headset_ip = "192.0.2.88";
    cfg.token_hex = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
    cfg.bs_sleep_grace_sec = 90;
    cfg.no_pose_grace_sec = 18;
    EXPECT_TRUE(!cfg.suppress_hand_tracking && cfg.steamvr_suppress_hand_tracking);
    cfg.suppress_hand_tracking = true;
    cfg.steamvr_suppress_hand_tracking = false;
    cfg.auto_release_for_hand_tracking = false;
    cfg.knuckles_putdown_sec = 2.25;
    EXPECT_TRUE(cfg.status_port == 29756);
    cfg.status_port = 0;
    EXPECT_TRUE(cfg.send_hz == 120);
    cfg.send_hz = 144;
    std::string tmp_path = "pib_test_cfg.tmp.json";
    std::string err;
    EXPECT_TRUE(pib::SaveBridgeConfig(tmp_path, cfg, &err));
    pib::BridgeConfig loaded;
    EXPECT_TRUE(pib::LoadBridgeConfig(tmp_path, loaded, &err));
    EXPECT_TRUE(loaded.headset_ip == "192.0.2.88");
    EXPECT_TRUE(loaded.token_hex == cfg.token_hex);
    EXPECT_TRUE(loaded.bs_sleep_grace_sec == 90);
    EXPECT_TRUE(loaded.suppress_hand_tracking && !loaded.steamvr_suppress_hand_tracking);
    EXPECT_TRUE(loaded.no_pose_grace_sec == 18);
    EXPECT_TRUE(!loaded.auto_release_for_hand_tracking && loaded.knuckles_putdown_sec == 2.25);
    EXPECT_TRUE(loaded.status_port == 0);
    EXPECT_TRUE(loaded.send_hz == 144);
    EXPECT_TRUE(loaded.base_stations.size() == cfg.base_stations.size());
    std::ofstream(tmp_path) << "{}";
    EXPECT_TRUE(pib::LoadBridgeConfig(tmp_path, loaded, &err));
    EXPECT_TRUE(loaded.no_pose_grace_sec == 60 && loaded.bs_sleep_grace_sec == 180 && loaded.status_port == 29756);
    EXPECT_TRUE(loaded.auto_release_for_hand_tracking && loaded.knuckles_putdown_sec == 1.0);
    EXPECT_TRUE(!loaded.suppress_hand_tracking && loaded.steamvr_suppress_hand_tracking);
    std::ofstream(tmp_path) << R"({"hmd_no_pose_grace_sec":15,"no_pose_grace_sec":60,"bs_sleep_grace_sec":180})";
    EXPECT_TRUE(pib::LoadBridgeConfig(tmp_path, loaded, &err));
    EXPECT_TRUE(loaded.no_pose_grace_sec == 60 && loaded.bs_sleep_grace_sec == 180);
    std::ofstream(tmp_path) << R"({"hmd_no_pose_grace_sec":15})";
    EXPECT_TRUE(pib::LoadBridgeConfig(tmp_path, loaded, &err) && loaded.no_pose_grace_sec == 15);
    std::remove(tmp_path.c_str());
}

void TestOpenHousePosePassthrough() {
    pib::MountCalibration cal{};
    cal.hmd_scale = 2.0;
    pib::FollowSlamAligner aligner(cal);
    aligner.Update({}, true, 0.0, {}, true, 0.011);

    pib::LighthouseControllerSample src{};
    src.connected = src.tracking_valid = true;
    const auto q = pib::Quat::FromEulerDegYXZ(0, 0, 90);
    src.world_from_head = {q, {1, 2, 3}};
    src.imu_to_head_world = {0.1, 0, 0};
    src.lin_vel = {0.4, 0, 0};
    src.ang_vel = {0, 0, 2};
    pib::IndexHandInputState input;
    const auto fresh = pib::MapIndexToPicoHand(src, false, aligner, {{0.1, 0, 0}}, {{0, 0.2, 0}}, input, 1000);
    EXPECT_NEAR(fresh.lin_vel[0], 0.0, 1e-6);
    EXPECT_NEAR(fresh.lin_vel[1], 0.1, 1e-6);
    EXPECT_NEAR(fresh.ang_vel[2], 2.0, 1e-6);
    EXPECT_NEAR((pib::Vec3{fresh.pose_p[0], fresh.pose_p[1], fresh.pose_p[2]} - pib::Vec3{0.5, 1.1, 1.5}).norm(), 0.0, 1e-6);
    EXPECT_NEAR((pib::Vec3{fresh.grip_p[0], fresh.grip_p[1], fresh.grip_p[2]} - pib::Vec3{0.3, 1.0, 1.5}).norm(), 0.0, 1e-6);
    EXPECT_NEAR(pib::Quat::AngleRad(pib::Quat::FromWireXYZW(fresh.pose_q), q), 0.0, 1e-6);
    EXPECT_NEAR(pib::Quat::AngleRad(pib::Quat::FromWireXYZW(fresh.grip_q), q), 0.0, 1e-6);

    src.lin_vel = src.ang_vel = {};
    const auto stopped = pib::MapIndexToPicoHand(src, false, aligner, {{0.1, 0, 0}}, {{0, 0.2, 0}}, input, 1010);
    EXPECT_TRUE(std::memcmp(stopped.pose_p, fresh.pose_p, sizeof(fresh.pose_p)) == 0);
    EXPECT_TRUE(std::memcmp(stopped.grip_p, fresh.grip_p, sizeof(fresh.grip_p)) == 0);
    EXPECT_TRUE(std::memcmp(stopped.pose_q, fresh.pose_q, sizeof(fresh.pose_q)) == 0);
}

void TestDirectPosePassthrough() {
    pib::VirtualControllerState st;
    PibControllerFramePacket fp{};
    fp.flags = PIB_FLAG_ACTIVE | PIB_FLAG_USE_EXPLICIT_GRIP;
    fp.lease_ms = 2000;
    auto& h = fp.hands[0];
    h.connected = h.tracking_valid = 1;
    h.pose_p[0] = 0.1f;
    h.grip_p[0] = 0.3f;
    const auto q = pib::Quat::FromEulerDegYXZ(0, 90, 0);
    const auto wire_q = q.toWireXYZW();
    std::memcpy(h.pose_q, wire_q.data(), sizeof(h.pose_q));
    std::memcpy(h.grip_q, wire_q.data(), sizeof(h.grip_q));
    h.lin_vel[0] = 1;
    h.ang_vel[2] = 2;
    // Deliberately distant epochs, as after suspend. Lease uses only BOOTTIME.
    const uint64_t recv_boot_ms = 40'000;
    const int64_t recv_mono_ns = 4'000 * kNsPerMs + 123'456;
    fp.hdr.seq = 2;
    EXPECT_TRUE(st.ApplyFrame(fp, recv_boot_ms, recv_mono_ns, false).frame_applied);

    pxrTracking_ aim{};
    pxrPosef_ grip{};
    for (const uint64_t age_ms : {6, 60, 1000}) {
        const auto now = recv_boot_ms + age_ms;
        EXPECT_TRUE(st.FillTrackingData(0, &aim, now));
        EXPECT_TRUE(st.FillExplicitGripPose(0, &grip, now));
        EXPECT_TRUE(aim.local.px == h.pose_p[0] && aim.global.px == h.pose_p[0]);
        EXPECT_TRUE(grip.px == h.grip_p[0] && grip.py == 0);
        EXPECT_TRUE(aim.local.qx == h.pose_q[0] && aim.local.qz == h.pose_q[2] && grip.qx == h.grip_q[0]);
        EXPECT_TRUE(aim.local.lin_vel_x == 1.0 && aim.global.ang_vel_z == 2.0);
        EXPECT_TRUE(aim.local.timestamp_ns == recv_mono_ns && aim.global.timestamp_ns == recv_mono_ns);
    }
    EXPECT_TRUE(!st.ApplyFrame(fp, recv_boot_ms + 25, recv_mono_ns + 25 * kNsPerMs, false).frame_applied);
    EXPECT_TRUE(st.FillTrackingData(0, &aim, recv_boot_ms + 30) && aim.local.timestamp_ns == recv_mono_ns);
    EXPECT_TRUE(!st.FillTrackingData(0, &aim, recv_boot_ms + 2001));
}

void TestLiveInputExtension() {
    pib::VirtualControllerState st;
    PibControllerFramePacket fp{};
    fp.hdr.seq = 0x1'0000'0042ull;
    fp.flags = PIB_FLAG_ACTIVE;
    fp.lease_ms = 2000;
    fp.hands[0].connected = fp.hands[1].connected = 1;
    fp.hands[0].buttons = PIB_BTN_AX;
    fp.hands[0].stick_x = fp.hands[0].stick_y = 128;
    fp.hands[1].buttons = PIB_BTN_LEFT_MENU_REQUEST | PIB_BTN_BY | PIB_BTN_TRIGGER |
                           PIB_BTN_GRIP | PIB_BTN_THUMBSTICK;
    fp.hands[1].trigger = 255;
    fp.hands[1].grip = 85;
    fp.hands[1].stick_x = 67;
    fp.hands[1].stick_y = 201;
    EXPECT_TRUE(st.ApplyFrame(fp, 1000, 30 * kNsPerMs, false).frame_applied);

    const auto snap = st.SnapshotLiveState(1001);
    EXPECT_TRUE(sizeof(snap) == 64 && snap.version == 1 && snap.input_ext_version == 1);
    EXPECT_TRUE(snap.input_reserved == 0 && snap.input_valid_mask == 3 && snap.active_mask == 3);
    EXPECT_TRUE(snap.input_frame_seq == 0x42 && snap.input_rx_boottime_ms == 1000);
    PibLiveHandInput input{};
    EXPECT_TRUE(pib::ReadLiveHandInput(snap, 1002, 0, input) && input.buttons == PIB_BTN_AX);
    EXPECT_TRUE(pib::ReadLiveHandInput(snap, 1002, 1, input) && input.buttons == fp.hands[1].buttons);
    EXPECT_TRUE(input.trigger == 255 && input.grip == 85 && input.stick_x == 67 && input.stick_y == 201);

    // System UI still sees combined Menu routing; the shared input never does.
    pxrControllerInputData_ merged{};
    st.MergeInputData(&merged, 1002);
    EXPECT_TRUE((merged.buttons & PIB_BTN_APP) != 0 && (snap.input[0].buttons & PIB_BTN_APP) == 0);
    EXPECT_TRUE(pib::ReadLiveHandInput(snap, 1100, 1, input));
    const auto expect_neutral = [&](const PibLiveState& state, uint64_t now, unsigned hand) {
        input = {0xffff, 255, 255, 0, 255};
        EXPECT_TRUE(!pib::ReadLiveHandInput(state, now, hand, input));
        EXPECT_TRUE(input.buttons == 0 && input.trigger == 0 && input.grip == 0 &&
                    input.stick_x == 128 && input.stick_y == 128);
    };
    expect_neutral(snap, 1101, 1);
    expect_neutral(snap, 999, 1);
    expect_neutral(snap, 1002, 2);
    PibLiveState legacy = snap;
    legacy.input_ext_version = 0;
    expect_neutral(legacy, 1002, 1);

    st.UpdatePhysicalState(false, true);
    const auto physical = st.SnapshotLiveState(1010);
    EXPECT_TRUE(physical.input_valid_mask == 1 && physical.phys_connected[1] == 1);
    expect_neutral(physical, 1010, 1);
    EXPECT_TRUE(pib::ReadLiveHandInput(physical, 1010, 0, input) && input.buttons == PIB_BTN_AX);
    st.UpdatePhysicalState(false, false);

    EXPECT_TRUE(!st.ApplyFrame(fp, 1099, 129 * kNsPerMs, false).frame_applied);
    const auto heartbeat = st.SnapshotLiveState(1101);
    EXPECT_TRUE(heartbeat.active_mask == 3 && heartbeat.input_valid_mask == 0);
    EXPECT_TRUE(heartbeat.updated_boottime_ms == 1101 && heartbeat.input_rx_boottime_ms == 1000 &&
                heartbeat.input_frame_seq == 0x42);
    expect_neutral(heartbeat, 1101, 1);
    expect_neutral(st.SnapshotLiveState(3001), 3001, 0);

    ++fp.hdr.seq;
    fp.flags = 0;
    EXPECT_TRUE(st.ApplyFrame(fp, 1110, 140 * kNsPerMs, false).frame_applied);
    const auto off = st.SnapshotLiveState(1110);
    EXPECT_TRUE(off.active_mask == 0 && off.input_valid_mask == 0 && off.input_frame_seq == 0x43);
    expect_neutral(off, 1110, 1);
}

void TestIndexSystemGestures() {
    pib::FollowSlamAligner aligner({});
    pib::IndexHandInputState states[2];
    pib::LighthouseControllerSample src{};
    src.connected = true;
    src.serial = "first";
    const auto step = [&](bool down, uint64_t now, unsigned hand = 0) {
        src.system_click = down;
        return pib::MapIndexToPicoHand(src, hand == 1, aligner, {}, {}, states[hand], now);
    };
    const auto neutral = [](const PibControllerHand& h) {
        return h.buttons == 0 && h.system_button == 0 && h.app_virtual_key == 0;
    };
    EXPECT_TRUE(neutral(step(false, 1000)));
    EXPECT_TRUE(neutral(step(true, 1010)));
    EXPECT_TRUE(neutral(step(false, 1409))); // 399 ms qualifies
    EXPECT_TRUE(neutral(step(false, 1628))); // 219 ms after release
    const auto single = step(false, 1629);
    EXPECT_TRUE(single.buttons == PIB_BTN_APP && single.system_button == 0);
    EXPECT_TRUE(step(false, 1728).buttons == PIB_BTN_APP);
    EXPECT_TRUE(neutral(step(false, 1729)));
    EXPECT_TRUE(neutral(step(false, 1900, 1)));
    EXPECT_TRUE(neutral(step(true, 1910, 1)));
    EXPECT_TRUE(neutral(step(false, 2010, 1)));
    EXPECT_TRUE(neutral(step(false, 2230, 0))); // right-hand timer never sets a left button
    const auto right_single = step(false, 2231, 1);
    EXPECT_TRUE(right_single.buttons == PIB_BTN_LEFT_MENU_REQUEST && right_single.system_button == 0 &&
                right_single.app_virtual_key == 0);
    // Verify the real right-only consumer still emits left Menu without a phantom left hand.
    pib::VirtualControllerState headset;
    PibControllerFramePacket frame{};
    frame.hdr.seq = 1;
    frame.flags = PIB_FLAG_ACTIVE;
    frame.lease_ms = 2000;
    frame.hands[1] = right_single;
    headset.ApplyFrame(frame, 2231, 2231 * kNsPerMs, false);
    pxrControllerInputData_ menu{};
    headset.MergeInputData(&menu, 2231);
    EXPECT_TRUE(menu.buttons == PIB_BTN_APP && !headset.IsVirtualHandActive(0, 2231) &&
                headset.IsVirtualHandActive(1, 2231));

    EXPECT_TRUE(neutral(step(true, 3000)));
    EXPECT_TRUE(neutral(step(false, 3100)));
    EXPECT_TRUE(neutral(step(true, 3319))); // second edge at 219 ms, no pending Menu
    EXPECT_TRUE(neutral(step(true, 3767)));
    const auto double_click = step(false, 3768); // second held for 449 ms
    EXPECT_TRUE(double_click.system_button == 1 && double_click.buttons == 0);
    EXPECT_TRUE(step(false, 3867).system_button == 1);
    EXPECT_TRUE(neutral(step(false, 3868)));
    EXPECT_TRUE(neutral(step(false, 4300))); // canceled single must not arrive later

    EXPECT_TRUE(neutral(step(true, 5000)));
    EXPECT_TRUE(neutral(step(true, 5450)));
    EXPECT_TRUE(neutral(step(false, 5451)));
    EXPECT_TRUE(neutral(step(false, 6000)));
    EXPECT_TRUE(neutral(step(true, 6100)));
    EXPECT_TRUE(neutral(step(false, 6200)));
    EXPECT_TRUE(neutral(step(true, 6300)));
    EXPECT_TRUE(neutral(step(false, 6750))); // long second press cancels both outputs
    EXPECT_TRUE(neutral(step(false, 7100)));
    EXPECT_TRUE(neutral(step(true, 7200)));
    EXPECT_TRUE(neutral(step(false, 7600))); // exactly 400 ms: no single
    EXPECT_TRUE(neutral(step(false, 7920)));

    EXPECT_TRUE(neutral(step(true, 8000)));
    EXPECT_TRUE(neutral(step(false, 8050)));
    src.connected = false;
    EXPECT_TRUE(neutral(step(false, 8100)) && states[0].serial.empty());
    src.connected = true;
    EXPECT_TRUE(neutral(step(false, 8500)));
    EXPECT_TRUE(neutral(step(true, 8600)));
    EXPECT_TRUE(neutral(step(false, 8650)));
    src.serial = "replacement";
    EXPECT_TRUE(neutral(step(false, 9000)));

    EXPECT_TRUE(neutral(step(true, 9100)));
    EXPECT_TRUE(neutral(step(false, 9150)));
    EXPECT_TRUE(neutral(step(true, 9200)));
    EXPECT_TRUE(step(false, 9250).system_button == 1);
    states[0].Reset(); // the same reset used by bridge OFF and SteamVR handoff
    EXPECT_TRUE(neutral(step(false, 9260)));
    EXPECT_TRUE(neutral(step(true, 9300)));
    states[0].Reset();
    EXPECT_TRUE(neutral(step(true, 9310))); // already held when streaming resumes
    EXPECT_TRUE(neutral(step(false, 9350)));
    EXPECT_TRUE(neutral(step(false, 9800))); // no ghost single after resuming mid-press
}

void TestIndexPressureHysteresis() {
    pib::FollowSlamAligner aligner({});
    pib::IndexHandInputState left, right;
    pib::LighthouseControllerSample src{};
    src.connected = true;
    src.serial = "first";
    auto map = [&](pib::IndexHandInputState& state, uint64_t now, bool is_right = false) {
        return pib::MapIndexToPicoHand(src, is_right, aligner, {}, {}, state, now);
    };

#ifdef PIB_WITH_LIBLH
    lh::ControllerInput raw{};
    raw.trackpadTouch = true;
    raw.fingerIndex = raw.fingerMiddle = raw.fingerRing = raw.fingerPinky = 1.0;
    raw.gripClick = raw.trackpadClick = true; // Wand-only fields must not affect Index
    pib::CopyIndexInput(raw, src);
    auto curled = map(left, 1000);
    EXPECT_TRUE(curled.grip == 0 && (curled.buttons & PIB_BTN_GRIP) == 0);
    EXPECT_TRUE(curled.system_button == 0 && curled.touches == PIB_TOUCH_THUMBREST);
    raw.trackpadForce = 0.25;
    raw.gripForce = 0.15;
    pib::CopyIndexInput(raw, src);
    EXPECT_TRUE(src.trackpad_force == 0.25f && src.grip_force == 0.15f);
#endif
    src.trackpad_touch = true;
    src.trackpad_force = 0.8f;
    src.grip_force = 0.0f;
    const auto idle = map(left, 1010);
    EXPECT_TRUE(idle.system_button == 0 && idle.grip == 0 && (idle.buttons & PIB_BTN_GRIP) == 0);
    EXPECT_TRUE(map(left, 1310).system_button == 0);
    src.trackpad_force = 0.20f;
    EXPECT_TRUE(map(left, 1320).system_button == 0);
    src.trackpad_force = 0.24f;
    src.grip_force = 0.12f;
    const auto preload = map(left, 1325);
    EXPECT_TRUE(preload.grip == 71 && preload.grip < 217 && (preload.buttons & PIB_BTN_GRIP) == 0);
    src.grip_force = 0.14f;
    auto light = map(left, 1330);
    EXPECT_TRUE(light.system_button == 0 && light.touches == PIB_TOUCH_THUMBREST);
    EXPECT_TRUE((light.buttons & PIB_BTN_GRIP) == 0 && light.grip == 92);

    src.trackpad_force = 0.25f;
    src.grip_force = 0.15f;
    auto down = map(left, 1400);
    EXPECT_TRUE(down.system_button == 0 && (down.buttons & PIB_BTN_GRIP) != 0);
    EXPECT_TRUE(down.grip >= 243 && down.grip < 255); // Held squeeze exceeds 0.95.
    EXPECT_TRUE((down.buttons & (PIB_BTN_APP | PIB_BTN_TOUCHPAD | PIB_BTN_HOME)) == 0);
    src.trackpad_force = 0.22f;
    src.grip_force = 0.10f;
    EXPECT_TRUE(map(left, 1599).system_button == 0);
    auto held = map(left, 1600);
    auto other = map(right, 1600, true);
    EXPECT_TRUE(held.system_button == 0 && (held.buttons & PIB_BTN_GRIP) != 0);
    EXPECT_TRUE(other.system_button == 0 && (other.buttons & PIB_BTN_GRIP) == 0);
    EXPECT_TRUE(held.grip >= 243 && held.grip < down.grip && other.grip == 51);
    EXPECT_TRUE(map(left, 2700).system_button == 0); // No Home from sustained grip + pad.
    EXPECT_TRUE(map(right, 2700, true).system_button == 0);
    src.grip_force = 0.50f;
    const auto full = map(left, 2705);
    EXPECT_TRUE(full.grip == 255 && (full.buttons & PIB_BTN_GRIP) != 0);
    src.grip_force = 0.051f;
    const auto almost_up = map(left, 2709);
    EXPECT_TRUE(almost_up.grip == 246 && (almost_up.buttons & PIB_BTN_GRIP) != 0);
    src.grip_force = 0.05f;
    auto up = map(left, 2710);
    EXPECT_TRUE(up.system_button == 0 && up.grip == 0 && (up.buttons & PIB_BTN_GRIP) == 0);
    src.grip_force = 2.0f;
    EXPECT_TRUE(map(left, 2720).grip == 255);
    src.trigger = 0.70f;
    auto menu = map(left, 2920);
    EXPECT_TRUE(menu.system_button == 0 && (menu.buttons & PIB_BTN_APP));
    EXPECT_TRUE(!(menu.buttons & PIB_BTN_TRIGGER) && menu.trigger == 0);
    src.trackpad_force = 0.20f;
    EXPECT_TRUE(!(map(left, 2930).buttons & PIB_BTN_APP));
    src.trackpad_force = 0.25f;
    EXPECT_TRUE(map(left, 2940).buttons & PIB_BTN_APP);
    EXPECT_TRUE(map(right, 2940, true).system_button == 1);
    src.trigger = 0;
    src.trackpad_force = 0.22f;
    src.grip_force = 0.10f;
    src.serial = "replacement";
    auto replaced = map(left, 3150);
    EXPECT_TRUE(replaced.system_button == 0 && replaced.buttons == 0 && replaced.grip == 0);
    const auto replacement_preload = map(left, 3151);
    EXPECT_TRUE(replacement_preload.grip == 51 && (replacement_preload.buttons & PIB_BTN_GRIP) == 0);
    src.trackpad_force = src.grip_force = 1.0f;
    EXPECT_TRUE(map(left, 3160).system_button == 0);
    EXPECT_TRUE(map(left, 3360).system_button == 0);
    src.connected = false;
    const auto disconnected = map(left, 3370);
    EXPECT_TRUE(disconnected.buttons == 0 && disconnected.grip == 0 &&
                !left.trackpad_pressed && !left.grip_pressed);
    src.connected = true;
    src.trackpad_force = 0.22f;
    src.grip_force = -1.0f;
    auto reconnected = map(left, 3600);
    EXPECT_TRUE(reconnected.system_button == 0 && reconnected.buttons == 0 && reconnected.grip == 0);

    src.trackpad_force = 0.0f;
    src.grip_force = 1.0f;
    EXPECT_TRUE(map(left, 3610).system_button == 0);
    src.trackpad_force = 1.0f;
    src.grip_force = 0.0f;
    EXPECT_TRUE(map(right, 3610, true).system_button == 0);
    EXPECT_TRUE(map(right, 3810, true).system_button == 0); // no cross-hand chord
    right.Reset();
    auto steam = [&](bool down, uint64_t t) {
        src.system_click = down;
        return pib::MapIndexToPicoHand(src, true, aligner, {}, {}, right, t, {.steamvr_mode=true});
    };
    steam(false, 4000); steam(true, 4010); steam(false, 4030);
    EXPECT_TRUE(steam(false, 4400).buttons == 0);
    steam(true, 4500); steam(false, 4520); steam(true, 4540);
    EXPECT_TRUE(steam(false, 4560).system_button == 0);
}

void TestSystemFocusTracker() {
    pib::SystemFocusTracker t;
    constexpr auto action = "pxr.action.appstate_change";
    constexpr auto app = "example.xr.app";
    auto observe = [&](const char* pkg, const char* state) { return t.ObserveAppStateChange(action, pkg, state); };
    EXPECT_TRUE(sizeof(PibHmdPosePacket) == 68 && !t.StatusFlags());
    for (const char* shell : {"com.picoxr.xrshell", "com.pvr.vrshell", "com.pvr.seethrough.setting", "com.pico.guardian"}) {
        EXPECT_TRUE(!observe(shell, "1"));
        EXPECT_TRUE(observe(shell, "3"));
        EXPECT_TRUE(!observe(shell, "2") && !observe(app, "1"));
        EXPECT_TRUE(t.focus_known() && t.system_ui_focused() && std::strcmp(t.focused_pkg(), shell) == 0);
        EXPECT_TRUE(t.StatusFlags() == (PIB_STATUS_FOCUS_KNOWN | PIB_STATUS_SYSTEM_UI_FOCUSED));
        EXPECT_TRUE(observe(app, "2") && !observe(shell, "1"));
        EXPECT_TRUE(t.StatusFlags() == PIB_STATUS_FOCUS_KNOWN && std::strcmp(t.focused_pkg(), app) == 0);
        EXPECT_TRUE(!t.ObserveAppStateChange("other", app, "1") && !t.ObserveAppStateChange(nullptr, app, "1"));
        EXPECT_TRUE(!observe(nullptr, "1") && !observe("", "2") && !observe(app, nullptr));
        for (auto bad : {"", " ", " 1", "1 ", "1x", "0x1", "1.0", "2147483648", "+-1"})
            EXPECT_TRUE(!observe(app, bad));
        EXPECT_TRUE(t.focus_known() && !t.system_ui_focused());
        EXPECT_TRUE(observe(app, "0") && !t.StatusFlags() && !*t.focused_pkg());
    }
    EXPECT_TRUE(!t.IsSystemUiPackage("com.pico.guardian.extra"));
    const std::string max_pkg(127, 'a');
    EXPECT_TRUE(observe(max_pkg.c_str(), "2") && !observe(max_pkg.c_str(), "3"));
    EXPECT_TRUE(observe((max_pkg + "b").c_str(), "2") && !t.focus_known());
}

void TestOpenVrPose() {
    float identity[3][4] = {{1,0,0,1},{0,1,0,-2},{0,0,1,3}};
    auto pose = pib::Pose3FromOpenVrMatrix34(identity);
    EXPECT_TRUE(pose.q.w == 1 && pose.q.x == 0 && pose.q.y == 0 && pose.q.z == 0);
    EXPECT_TRUE(pose.p.x == 1 && pose.p.y == -2 && pose.p.z == 3);
    float quarter_turn[3][4] = {{0,-1,0,0},{1,0,0,0},{0,0,1,0}};
    auto v = pib::Pose3FromOpenVrMatrix34(quarter_turn).q.rotate({1,0,0});
    EXPECT_NEAR(v.x,0,1e-6);
    EXPECT_NEAR(v.y,1,1e-6);
    float half_turn[3][4] = {{0,-1,0,0},{-1,0,0,0},{0,0,-1,0}};
    EXPECT_NEAR(pib::Pose3FromOpenVrMatrix34(half_turn).q.rotate({1,0,0}).y,-1,1e-6);
#ifndef PIB_WITH_OPENVR
    pib::OpenVrRelay stub({});
    std::string error;
    EXPECT_TRUE(!stub.Start(&error) && !error.empty() && !stub.IsRunning());
    EXPECT_TRUE(!stub.Poll(1).left && !stub.SendHaptic(false,1,100,25));
    stub.Stop();
#endif
}

void TestSteamVrHmdCoast() {
    pib::SteamVrHmdFreshness freshness;
    pib::FollowSlamAligner aligner({.valid = true});
    pib::Pose3 standing{}, slam{};
    standing.p.y = slam.p.y = 1.6;
    slam.p.x = 0.25;
    const auto tick = [&](uint64_t ms, bool system_ui = false) {
        const double t = ms / 1000.0;
        const pib::OpenVrHmdSample hmd{true, true, t, standing};
        const bool fresh = freshness.PushReference(aligner, ms, hmd, slam, true, system_ui);
        aligner.UpdateFromHmd(slam, true, t);
        return fresh;
    };
    EXPECT_TRUE(tick(0) && aligner.IsLocked());
    EXPECT_TRUE(tick(150)); // Both devices stationary.
    const auto before = aligner.TransformPose({}, {});
    slam.q = pib::Quat::FromEulerDegYXZ(1, 0, 0);
    EXPECT_TRUE(!tick(160));
    slam.q = pib::Quat::Identity();
    EXPECT_TRUE(!tick(170)); // Once frozen, returning the head to its origin doesn't thaw it.
    const auto after = aligner.TransformPose({}, {});
    EXPECT_TRUE(aligner.IsLocked() && aligner.Stats().coast_frames == 2);
    EXPECT_NEAR((after.p - before.p).norm(), 0, 1e-12);
    EXPECT_NEAR(pib::Quat::AngleRad(after.q, before.q), 0, 1e-12);
    standing.p.z = slam.p.z = 0.1;
    EXPECT_TRUE(tick(180, true));
    EXPECT_TRUE(!tick(185, true)); // A duplicate while the menu has focus.
    slam.p.x += 0.003;
    EXPECT_TRUE(!tick(280));
    standing.p.x += 0.003;
    EXPECT_TRUE(tick(290) && aligner.Stats().updates_accepted == 4);
    EXPECT_TRUE(!freshness.PushReference(aligner, 300, std::nullopt, slam, true, true));
    aligner.Reset();
    EXPECT_TRUE(tick(310, true) && aligner.IsLocked()); // Initial acquisition even with a static focused menu.
}

void TestVirtualTrackingAcquisition() {
    pib::VirtualControllerState state;
    PibControllerFramePacket frame{};
    frame.flags = PIB_FLAG_ACTIVE;
    frame.lease_ms = PIB_DEFAULT_LEASE_MS;
    frame.hands[1].connected = 1;
    const auto next = [&]() {
        const auto seq = ++frame.hdr.seq;
        return state.ApplyFrame(frame, seq, seq * kNsPerMs, false);
    };
    EXPECT_TRUE(next().active_input_changed); // HomeHold pulse, no pose yet.
    EXPECT_TRUE(!next().active_input_changed);
    frame.hands[1].tracking_valid = 1;
    auto acquired = next();
    EXPECT_TRUE(acquired.active_input_changed && acquired.active_input_type == PXR_ACTIVE_INPUT_CONTROLLER);
    EXPECT_TRUE(!acquired.connect_changed[1] && !next().active_input_changed);
    frame.hands[0].connected = frame.hands[0].tracking_valid = 1;
    EXPECT_TRUE(next().active_input_changed);
    frame.hands[1].tracking_valid = 0;
    EXPECT_TRUE(!next().active_input_changed);
    frame.hands[1].tracking_valid = 1;
    EXPECT_TRUE(next().active_input_changed && !next().active_input_changed);
}

void TestVirtualActiveInputRestore() {
    for (bool explicit_off : {true, false}) {
        pib::VirtualControllerState state;
        state.UpdatePhysicalState(true, true);
        PibControllerFramePacket frame{};
        frame.hdr.seq = 1;
        frame.flags = PIB_FLAG_ACTIVE | PIB_FLAG_PREFER_VIRTUAL;
        frame.lease_ms = PIB_DEFAULT_LEASE_MS;
        frame.hands[1].connected = 1;
        const auto active = state.ApplyFrame(frame, 1, kNsPerMs, false);
        EXPECT_TRUE(active.active_input_changed && !active.active_input_restore);

        ++frame.hdr.seq;
        frame.flags = 0;
        const auto release_ms = explicit_off ? 2 : state.lease_deadline_ms() + 1;
        const auto released = explicit_off ? state.ApplyFrame(frame, release_ms, release_ms * kNsPerMs, false)
                                           : state.Tick(release_ms, false);
        EXPECT_TRUE(released.active_input_restore && !released.active_input_changed);
        EXPECT_TRUE(!state.Tick(release_ms + 1, false).active_input_restore);
    }
}

void TestSteamVrTakeover() {
    using Mode = pib::SteamVrTakeoverMode;
    pib::SteamVrTakeoverController ctrl;
    pib::SteamVrTakeoverInputs in;
    in.headset_reachable = in.hmd_6dof = in.alignment_locked = true;
    in.suppress_hand_tracking_cfg = in.auto_release_for_hand_tracking_cfg = true;
    in.left.emplace().connected = in.right.emplace().connected = true;
    in.left->serial = "left";
    in.right->serial = "right";
    auto tick = [&](uint64_t t) { in.now_ms = t; return ctrl.Evaluate(in); };
    auto pulse = [](const auto& d) {
        return d.stream_active && !d.pose_valid && !d.suppress_hand && !d.pass_through_inputs;
    };
    auto client = [](const auto& d) {
        return d.mode == Mode::ClientMenu && d.stream_active && d.pose_valid &&
               d.suppress_hand && d.pass_through_inputs;
    };
    in.left->thumbstick_click = in.right->thumbstick_click = true;
    EXPECT_TRUE(tick(0).mode == Mode::Idle && !tick(1).stream_active); // OverlayPulse is off by default
    in.enable_overlay_pulse = true;
    in.left->thumbstick_click = in.right->thumbstick_click = false;
    tick(2);
    in.left->thumbstick_click = in.right->thumbstick_click = true;
    auto warm = tick(10);
    EXPECT_TRUE(warm.mode == Mode::OverlayPulse && warm.neutral_buttons && pulse(warm));
    PibControllerHand mapped{};
    mapped.connected = mapped.tracking_valid = mapped.system_button = 1;
    mapped.buttons = PIB_BTN_AX; mapped.trigger = 200; mapped.pose_p[1] = 1.1f;
    for (bool right : {false,true}) {
        const auto hand = pib::SteamVrHandForDirective(warm, {}, right);
        EXPECT_TRUE(hand.connected && !hand.tracking_valid && !hand.buttons && !hand.system_button);
        EXPECT_TRUE(hand.pose_q[3] == 1 && hand.grip_q[3] == 1 && hand.stick_x == 128 && hand.pad_y == 128);
    }
    EXPECT_TRUE(tick(89).neutral_buttons);
    auto sticks = tick(90);
    EXPECT_TRUE(sticks.force_l3_r3);
    for (bool right : {false,true}) {
        const auto hand = pib::SteamVrHandForDirective(sticks,mapped,right);
        EXPECT_TRUE(hand.buttons == PIB_BTN_THUMBSTICK && !hand.system_button && !hand.trigger && !hand.tracking_valid);
    }
    EXPECT_TRUE(tick(229).force_l3_r3);
    EXPECT_TRUE(tick(230).neutral_buttons);
    EXPECT_TRUE(tick(279).neutral_buttons);
    EXPECT_TRUE(tick(280).mode == Mode::Idle);
    EXPECT_TRUE(!tick(500).stream_active);
    in.left->thumbstick_click = false;
    tick(510);
    in.left->thumbstick_click = true;
    EXPECT_TRUE(tick(520).mode == Mode::OverlayPulse);
    in.left->thumbstick_click = in.right->thumbstick_click = false;
    tick(800);

    auto left = [&](bool down) { in.left->trigger_click = down; in.left->trackpad_force = 0.25f; };
    left(true);
    auto first = tick(1000);
    EXPECT_TRUE(first.mode == Mode::MenuPulse && pulse(first) && first.neutral_buttons);
    left(false);
    EXPECT_TRUE(tick(1059).neutral_buttons);
    auto single = tick(1060); // Hold begins immediately after 60ms warmup, in parallel with WaitSecond.
    EXPECT_TRUE(single.force_left_menu);
    EXPECT_TRUE(pib::SteamVrHandForDirective(single,{},false).buttons == PIB_BTN_APP);
    EXPECT_TRUE(!pib::SteamVrHandForDirective(single,{},true).connected);
    EXPECT_TRUE(tick(1290).force_left_menu); // Transitions WaitSecond -> Single with no gap.
    EXPECT_TRUE(tick(2319).force_left_menu);
    EXPECT_TRUE(tick(2320).neutral_buttons);
    EXPECT_TRUE(tick(2359).neutral_buttons);
    EXPECT_TRUE(client(tick(2360)));
    left(true);
    EXPECT_TRUE(tick(2370).pass_through_inputs);
    left(false);
    EXPECT_TRUE(!tick(2380).neutral_buttons);
    EXPECT_TRUE(client(tick(2619)));
    EXPECT_TRUE(tick(2620).mode == Mode::Idle);
    ctrl.Reset();
    left(true); tick(3000);
    left(false); tick(3040);
    EXPECT_TRUE(tick(3060).force_left_menu); // Pulse 1 starts at +60ms.
    left(true);
    EXPECT_TRUE(tick(3280).neutral_buttons); // Second edge at +240ms drops Pulse 1 for 50ms gap.
    left(false);
    EXPECT_TRUE(tick(3329).neutral_buttons);
    EXPECT_TRUE(tick(3330).force_left_menu); // Pulse 2 lands inside VD's 500ms double-click window.
    EXPECT_TRUE(tick(3409).force_left_menu);
    EXPECT_TRUE(tick(3410).neutral_buttons);
    EXPECT_TRUE(client(tick(3460)));
    left(true); tick(3470); left(false); tick(3480);
    EXPECT_TRUE(client(tick(3730))); // Desktop single toggles its own overlay.
    left(true); tick(3740); left(false); tick(3750);
    left(true); tick(3990); left(false);
    EXPECT_TRUE(tick(4000).neutral_buttons && tick(4079).neutral_buttons);
    EXPECT_TRUE(tick(4080).mode == Mode::Idle);
    ctrl.Reset();
    // Ultra-fast double-click arriving before Pulse 1 has been held 70ms emits a clean pair after warmup.
    left(true); tick(3500);
    left(false); tick(3520);
    left(true);
    EXPECT_TRUE(tick(3540).neutral_buttons); // Still inside 60ms connect warmup.
    left(false);
    EXPECT_TRUE(tick(3560).force_left_menu);
    EXPECT_TRUE(tick(3629).force_left_menu);
    EXPECT_TRUE(tick(3630).neutral_buttons);
    EXPECT_TRUE(tick(3680).force_left_menu);
    EXPECT_TRUE(tick(3760).neutral_buttons);
    EXPECT_TRUE(client(tick(3810)));
    ctrl.Reset();
    left(true); tick(4000);
    EXPECT_TRUE(tick(4059).neutral_buttons);
    in.left->trackpad_force = 0.22f;
    EXPECT_TRUE(tick(4060).force_left_menu);
    in.left->trackpad_force = 0.20f;
    EXPECT_TRUE(tick(4500).neutral_buttons);
    EXPECT_TRUE(tick(4559).neutral_buttons);
    EXPECT_TRUE(tick(4560).mode == Mode::Idle);

    left(true); tick(5000);
    left(false); tick(5050);
    EXPECT_TRUE(tick(5060).force_left_menu);
    auto entered = tick(6360);
    EXPECT_TRUE(client(entered));
    const auto passthrough = pib::SteamVrHandForDirective(entered, mapped, true);
    EXPECT_TRUE(std::memcmp(&passthrough,&mapped,sizeof(mapped)) == 0);
    in.left->hand_switch.putdown_ready = true;
    EXPECT_TRUE(tick(7400).stream_active); // Other controller is still held.
    in.right->hand_switch.putdown_ready = true;
    EXPECT_TRUE(tick(7410).stream_active);
    EXPECT_TRUE(tick(8409).stream_active);
    auto putdown = tick(8410);
    EXPECT_TRUE(!putdown.stream_active && !putdown.suppress_hand && putdown.mode == Mode::ClientMenu);
    in.right->hand_switch.putdown_ready = false;
    EXPECT_TRUE(!tick(8950).stream_active); // Motion alone isn't a pickup edge.
    in.right->hand_switch.pickup_ready = true;
    EXPECT_TRUE(client(tick(9000)));
    in.right->hand_switch.pickup_ready = false;
    in.right->hand_switch.putdown_ready = true;
    EXPECT_TRUE(client(tick(9001)));
    // Left's dwell has already elapsed; replace the other device just before its deadline.
    in.right->serial = "replacement";
    EXPECT_TRUE(client(tick(10000)));
    EXPECT_TRUE(client(tick(10999)));
    EXPECT_TRUE(!tick(11000).stream_active);
    in.left->thumbstick_click = in.right->thumbstick_click = true;
    EXPECT_TRUE(client(tick(11001))); // Shortcut restores the lease without pickup.
    in.left->thumbstick_click = in.right->thumbstick_click = false;
    left(true); tick(11010); left(false); tick(11040);
    left(true); tick(11050); left(false);
    EXPECT_TRUE(client(tick(11070)) && !tick(11160).neutral_buttons); // Menu -> Desktop
    left(true); tick(11200); left(false); tick(11230);
    left(true); tick(11330); left(false);
    EXPECT_TRUE(tick(11350).neutral_buttons && tick(11429).neutral_buttons);
    EXPECT_TRUE(tick(11430).mode == Mode::Idle);
    ctrl.Reset();

    auto home = [&](bool down) {
        in.right->trigger = down ? 0.70f : 0;
        in.right->trackpad_force = 0.25f;
    };
    home(true);
    auto press = tick(10000);
    EXPECT_TRUE(press.mode == Mode::HomeHold && press.force_right_home && press.home_key_only && pulse(press));
    auto home_hand = pib::SteamVrHandForDirective(press, mapped, true);
    EXPECT_TRUE(!home_hand.connected && home_hand.system_button && !home_hand.tracking_valid);
    EXPECT_TRUE(!pib::SteamVrHandForDirective(press, mapped, false).connected);
    home(false);
    auto menu = tick(10699); // focus_known==false fallback still opens PicoMenu
    EXPECT_TRUE(menu.mode == Mode::PicoMenu && menu.pose_valid && menu.pass_through_inputs &&
                !menu.suppress_hand && !menu.force_right_home && !menu.system_ui_only);
    home(true);
    EXPECT_TRUE(tick(11000).pass_through_inputs);
    home(false);
    auto tail = tick(11100);
    EXPECT_TRUE(tail.mode == Mode::PicoMenu && tail.stream_active && tail.neutral_buttons);
    auto released = pib::SteamVrHandForDirective(tail,mapped,true);
    EXPECT_TRUE(released.tracking_valid && !released.system_button && !released.buttons && !released.trigger);
    EXPECT_TRUE(released.pose_p[1] == mapped.pose_p[1]);
    EXPECT_TRUE(tick(11179).neutral_buttons);
    EXPECT_TRUE(tick(11180).mode == Mode::Idle);
    home(true); tick(12000);
    EXPECT_TRUE(tick(12699).force_right_home);
    home(false);
    EXPECT_TRUE(tick(12700).neutral_buttons);
    EXPECT_TRUE(tick(12779).mode == Mode::HomeHold);
    EXPECT_TRUE(tick(12780).mode == Mode::Idle);

    ctrl.Reset();
    in.focus_known = true;
    in.system_ui_focused = true; // An unsolicited Guardian prompt, with no chord.
    EXPECT_TRUE(tick(13000).mode == Mode::PicoMenu);
    in.system_ui_focused = false;
    EXPECT_TRUE(tick(13001).mode == Mode::Idle);
    home(true); tick(13100);
    in.system_ui_focused = true;
    EXPECT_TRUE(tick(13110).mode == Mode::PicoMenu);
    in.focus_known = false;
    home(false);
    auto focus_lost = tick(13120);
    EXPECT_TRUE(!focus_lost.neutral_buttons && focus_lost.system_ui_only && tick(13220).mode == Mode::PicoMenu);
    in.focus_known = true; in.system_ui_focused = false;
    EXPECT_TRUE(tick(13230).mode == Mode::Idle);
    // With authoritative focus known, short Home release must NOT enter PicoMenu while app still has focus.
    home(true); tick(13300); home(false);
    auto wait_rel = tick(13350);
    EXPECT_TRUE(wait_rel.mode == Mode::HomeHold && wait_rel.home_key_only && wait_rel.neutral_buttons);
    EXPECT_TRUE(tick(13429).mode == Mode::HomeHold);
    EXPECT_TRUE(tick(13430).mode == Mode::Idle);
    // Once system_ui focus actually arrives, PicoMenu enters with system_ui_only=true!
    in.system_ui_focused = true;
    auto focused_menu = tick(13450);
    EXPECT_TRUE(focused_menu.mode == Mode::PicoMenu && focused_menu.system_ui_only);
    in.system_ui_focused = false;
    EXPECT_TRUE(tick(13451).mode == Mode::Idle);

    left(true); tick(15000);
    EXPECT_TRUE(tick(16319).force_left_menu);
    left(false);
    EXPECT_TRUE(client(tick(16320))); // Direct 1320ms hold (60ms warmup + 1260ms hold).
    in.focus_known = false;
    home(true); tick(16400); home(false);
    EXPECT_TRUE(tick(16450).mode == Mode::PicoMenu);
    in.focus_known = in.system_ui_focused = true;
    EXPECT_TRUE(tick(16460).mode == Mode::PicoMenu);
    in.system_ui_focused = false;
    EXPECT_TRUE(client(tick(16470)));
    in.system_ui_focused = true;
    EXPECT_TRUE(tick(16500).mode == Mode::PicoMenu);
    in.system_ui_focused = false;
    EXPECT_TRUE(client(tick(16510)));
    left(true); home(true);
    auto escape = tick(16600);
    EXPECT_TRUE(escape.mode == Mode::Idle && escape.neutral_buttons && !escape.stream_active);
    EXPECT_TRUE(!tick(16700).stream_active);
    left(false); home(false); tick(16800);
    in.system_ui_focused = true;
    EXPECT_TRUE(tick(16810).mode == Mode::PicoMenu);
    in.headset_reachable = false;
    EXPECT_TRUE(!tick(16820).stream_active);
    in.headset_reachable = true; in.focus_known = false;
    EXPECT_TRUE(tick(16830).mode == Mode::Idle);

    left(true); tick(17000); left(false);
    EXPECT_TRUE(client(tick(18320)));
    home(true); tick(18400); home(false);
    EXPECT_TRUE(tick(18410).mode == Mode::PicoMenu);
    home(true); tick(18500); home(false);
    EXPECT_TRUE(tick(18510).neutral_buttons);
    in.focus_known = in.system_ui_focused = true;
    EXPECT_TRUE(!tick(18580).neutral_buttons && tick(18600).mode == Mode::PicoMenu);
    in.focus_known = false;
    home(true); tick(18700); home(false);
    EXPECT_TRUE(tick(18710).neutral_buttons);
    EXPECT_TRUE(client(tick(18790)));
    in.focus_known = true;
    EXPECT_TRUE(client(tick(18800))); // A late system sample cannot immediately undo manual release.
    EXPECT_TRUE(tick(19990).mode == Mode::PicoMenu);
}

void TestObserverSnapshot() {
    PibSteamVrInputSnapshot shared{}, frame{}, received{};
    shared.seq = 5;
    EXPECT_TRUE(!pib::ReadSteamVrSnapshot(shared, received));
    frame.magic = PIB_SVR_INPUT_MAGIC;
    frame.version = PIB_SVR_INPUT_VERSION;
    frame.heartbeat_ms = 1000;
    frame.vrserver_pid = 1;
    frame.controller_count = 2;
    auto& c = frame.controllers[1];
    std::strcpy(c.serial, "test-right");
    c.connected = 1;
    c.bool_values = c.bool_known = (1u << PIB_SVR_BOOL_COUNT) - 1;
    c.scalar_known = (1u << PIB_SVR_SCALAR_COUNT) - 1;
    for (unsigned i = 0; i < PIB_SVR_SCALAR_COUNT; ++i) c.scalars[i] = .5f + i;
    pib::WriteSteamVrSnapshot(shared, frame);
    EXPECT_TRUE(pib::ReadSteamVrSnapshot(shared, received) && received.seq == 6 && received.vrserver_pid == 1);
    pib::LighthouseControllerSample s;
    s.serial = "test-right";
    EXPECT_TRUE(pib::ApplySteamVrObserverInput(received, 3000, s));
    EXPECT_TRUE(s.input_known && s.trackpad_touch_known && s.trackpad_touch && s.trackpad_click);
    EXPECT_TRUE(s.trigger_click && s.trigger_touch && s.system_click && s.system_touch);
    EXPECT_TRUE(s.a_click && s.a_touch && s.b_click && s.b_touch && s.thumbstick_click && s.thumbstick_touch && s.grip_touch);
    EXPECT_TRUE(s.trigger == .5f && s.trackpad_force == 1.5f && s.pad_x == 2.5f && s.pad_y == 3.5f);
    EXPECT_TRUE(s.stick_x == 4.5f && s.stick_y == 5.5f && s.grip_value == 6.5f && s.grip_force == 7.5f);
    for (unsigned i = 0; i < 4; ++i) EXPECT_TRUE(s.finger_curl[i] == 8.5f + i);
    pib::SteamVrTakeoverInputs in;
    in.headset_reachable = s.connected = true;
    in.right = s;
    EXPECT_TRUE(pib::SteamVrTakeoverController{}.Evaluate(in).force_right_home);
    auto& next = received.controllers[1];
    next.bool_known &= ~(1u << PIB_SVR_TRACKPAD_TOUCH);
    next.scalar_known &= ~(1u << PIB_SVR_GRIP_FORCE);
    EXPECT_TRUE(pib::ApplySteamVrObserverInput(received, 1000, s) && !s.trackpad_touch_known && !s.trackpad_touch && !s.grip_force);
    next.bool_known |= 1u << PIB_SVR_TRACKPAD_TOUCH;
    next.bool_values = 0;
    EXPECT_TRUE(pib::ApplySteamVrObserverInput(received, 1001, s) && s.trackpad_touch_known && !s.trackpad_touch);
    EXPECT_TRUE(!pib::ApplySteamVrObserverInput(received, 3001, s));
    EXPECT_TRUE(!pib::ApplySteamVrObserverInput(received, 999, s));
    s.serial = "test";
    EXPECT_TRUE(!pib::ApplySteamVrObserverInput(received, 1000, s));
    s.serial = "test-right";
    next.connected = 0;
    EXPECT_TRUE(!pib::ApplySteamVrObserverInput(received, 1000, s));
    next.connected = 1;
    ++received.version;
    EXPECT_TRUE(!pib::ApplySteamVrObserverInput(received, 1000, s));
    --received.version;
    received.magic = 0;
    EXPECT_TRUE(!pib::ApplySteamVrObserverInput(received, 1000, s));

    HANDLE section = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(frame), nullptr);
    EXPECT_TRUE(section != nullptr);
    if (!section) return;
    auto writer = static_cast<PibSteamVrInputSnapshot*>(MapViewOfFile(section, FILE_MAP_WRITE, 0, 0, sizeof(frame)));
    auto reader = static_cast<const PibSteamVrInputSnapshot*>(MapViewOfFile(section, FILE_MAP_READ, 0, 0, sizeof(frame)));
    EXPECT_TRUE(writer && reader);
    if (writer && reader) {
        pib::WriteSteamVrSnapshot(*writer, frame);
        EXPECT_TRUE(pib::ReadSteamVrSnapshot(*reader, received) && received.seq == 2);
        EXPECT_TRUE(pib::ApplySteamVrObserverInput(received, 1000, s));
        pib::WriteSteamVrSnapshot(*writer, {});
        EXPECT_TRUE(pib::ReadSteamVrSnapshot(*reader, received) && !received.vrserver_pid && !received.heartbeat_ms);
        EXPECT_TRUE(!pib::ApplySteamVrObserverInput(received, 1001, s));
    }
    if (reader) UnmapViewOfFile(reader);
    if (writer) UnmapViewOfFile(writer);
    CloseHandle(section);
}

#ifdef PIB_TEST_OBSERVER
void TestCaptureStore() {
    pib::InputCapture capture;
    constexpr const char* booleans[] = {"a/click","a/touch","b/click","b/touch","system/click","system/touch",
        "trigger/click","trigger/touch","thumbstick/click","thumbstick/touch","trackpad/touch","trackpad/click","grip/touch"};
    constexpr const char* scalars[] = {"trigger/value","trackpad/force","trackpad/x","trackpad/y","thumbstick/x",
        "thumbstick/y","grip/value","grip/force","finger/index","finger/middle","finger/ring","finger/pinky"};
    PibSteamVrControllerInput state{};
    capture.RegisterBooleanComponent(3, "/input/test/click", 700);
    capture.RegisterScalarComponent(3, "/input/test/value", 701);
    capture.RecordBooleanUpdate(700, true, 1);
    capture.RecordScalarUpdate(701, 1.f, 1);
    EXPECT_TRUE(!capture.ReadContainerState(3, state));
    for (unsigned i = 0; i < std::size(booleans); ++i) {
        capture.RegisterBooleanComponent(1, (std::string("/input/") + booleans[i]).c_str(), i + 1);
        capture.RecordBooleanUpdate(i + 1, true, 10 + i);
        EXPECT_TRUE(capture.ReadContainerState(1, state));
        EXPECT_TRUE(state.bool_known == (2u << i) - 1 && state.bool_values == (1u << i));
        capture.RecordBooleanUpdate(i + 1, false, 20 + i);
    }
    for (unsigned i = 0; i < std::size(scalars); ++i) {
        capture.RegisterScalarComponent(1, (std::string("/input/") + scalars[i]).c_str(), 100 + i);
        capture.RecordScalarUpdate(100 + i, float(i) + .25f, 50 + i);
        EXPECT_TRUE(capture.ReadContainerState(1, state));
        EXPECT_TRUE(state.scalar_known == (2u << i) - 1 && state.scalars[i] == float(i) + .25f && state.last_input_ms == 50 + i);
    }
    capture.RegisterBooleanComponent(2, "/input/trackpad/touch", 300);
    capture.RecordBooleanUpdate(300, true, 99);
    EXPECT_TRUE(capture.ReadContainerState(2, state) && state.bool_values == (1u << PIB_SVR_TRACKPAD_TOUCH) && !state.scalar_known);
    EXPECT_TRUE(capture.ReadContainerState(1, state) && !state.bool_values && state.last_input_ms == 61);
    capture.RegisterBooleanComponent(2, "/input/trackpad/touch", 301);
    capture.RecordBooleanUpdate(300, true, 100);
    EXPECT_TRUE(capture.ReadContainerState(2, state) && !state.bool_values && !state.bool_known);
    capture.RecordBooleanUpdate(301, true, 102);
    capture.ClearContainerState(2);
    EXPECT_TRUE(capture.ReadContainerState(2, state) && !state.bool_values && !state.last_input_ms);
    capture.RecordBooleanUpdate(301, false, 103);
    EXPECT_TRUE(capture.ReadContainerState(2, state) && state.bool_known && !state.bool_values && state.last_input_ms == 103);
}

// Exercise the four public ABI slots in this process, without starting a VR runtime.
struct MockDriverInput {
    unsigned updates = 0;
    virtual vr::EVRInputError CreateBoolean(uint64_t, const char*, uint64_t* out) {
        *out = 21;
        return vr::VRInputError_None;
    }
    virtual vr::EVRInputError UpdateBoolean(uint64_t, bool, double) {
        ++updates;
        SetLastError(43);
        return vr::VRInputError_None;
    }
    virtual vr::EVRInputError CreateScalar(uint64_t, const char*, uint64_t* out, vr::EVRScalarType, vr::EVRScalarUnits) {
        *out = 22;
        return vr::VRInputError_None;
    }
    virtual vr::EVRInputError UpdateScalar(uint64_t, float, double) {
        ++updates;
        return vr::VRInputError_None;
    }
};
class MockCaptureContext final : public vr::IVRDriverContext {
public:
    MockDriverInput input;
    int requests = 0;
    void* GetGenericInterface(const char* version, vr::EVRInitError* error) override {
        if (!std::strcmp(version, "IVRDriverInput_005") || !std::strcmp(version, "IVRDriverInput_004") ||
            !std::strcmp(version, "IVRDriverInput_003")) {
            ++requests;
            *error = vr::VRInitError_None;
            return &input; // SteamVR versions can share the same table.
        }
        *error = vr::VRInitError_Init_InterfaceNotFound;
        return nullptr;
    }
    vr::DriverHandle_t GetDriverHandle() override { return 1; }
};
void TestCaptureWrappers() {
    MockCaptureContext context;
    pib::InputCapture capture;
    bool started = capture.Start(&context);
    EXPECT_TRUE(started && context.requests == 3);
    if (!started) return;
    auto table = *reinterpret_cast<void* volatile**>(&context.input);
    using CreateBool = vr::EVRInputError(*)(void*, uint64_t, const char*, uint64_t*);
    using UpdateBool = vr::EVRInputError(*)(void*, uint64_t, bool, double);
    using CreateScalar = vr::EVRInputError(*)(void*, uint64_t, const char*, uint64_t*, vr::EVRScalarType, vr::EVRScalarUnits);
    using UpdateScalar = vr::EVRInputError(*)(void*, uint64_t, float, double);
    const auto cached = reinterpret_cast<UpdateBool>(table[1]);
    uint64_t button = 0, scalar = 0;
    EXPECT_TRUE(!reinterpret_cast<CreateBool>(table[0])(&context.input, 1, "/input/b/click", &button) && button == 21);
    EXPECT_TRUE(!cached(&context.input, button, true, 0) && GetLastError() == 43);
    EXPECT_TRUE(!reinterpret_cast<CreateScalar>(table[2])(&context.input, 1, "/input/grip/value", &scalar,
                vr::VRScalarType_Absolute, vr::VRScalarUnits_NormalizedOneSided) && scalar == 22);
    EXPECT_TRUE(!reinterpret_cast<UpdateScalar>(table[3])(&context.input, scalar, .75f, 0));
    capture.Stop();
    EXPECT_TRUE(!cached(&context.input, button, false, 0) && context.input.updates == 3);
    PibSteamVrControllerInput state{};
    EXPECT_TRUE(capture.ReadContainerState(1, state) && state.bool_values == (1u << PIB_SVR_B_CLICK) &&
                state.scalars[PIB_SVR_GRIP_VALUE] == .75f);
}

class MockHandProperties final : public vr::IVRProperties {
public:
    std::optional<int32_t> priorities[3]{-7, std::nullopt, 42};
    unsigned writes[3]{};
    const char* systems[5]{"VirtualDesktop", "VirtualDesktop", "other", "lighthouse", "oculus"};
    const char* types[5]{"vd_hand_controller", "vd_hand_controller", "vd_hand_controller", "knuckles", "oculus_touch"};
    vr::PropertyContainerHandle_t TrackedDeviceToPropertyContainer(vr::TrackedDeviceIndex_t i) override {
        return i < 5 ? i + 1 : 0;
    }
    const char* GetPropErrorNameFromEnum(vr::ETrackedPropertyError) override { return ""; }
    vr::ETrackedPropertyError ReadPropertyBatch(uint64_t c, vr::PropertyRead_t* batch, uint32_t count) override {
        for (unsigned i = 0; i < count; ++i) {
            auto& r = batch[i];
            auto read = [&](const void* value, uint32_t size, vr::PropertyTypeTag_t tag) {
                r.unRequiredBufferSize = size;
                r.unTag = tag;
                r.eError = size <= r.unBufferSize ? vr::TrackedProp_Success : vr::TrackedProp_BufferTooSmall;
                if (!r.eError) std::memcpy(r.pvBuffer, value, size);
            };
            const char* text = nullptr;
            const int32_t device_class = vr::TrackedDeviceClass_Controller;
            switch (r.prop) {
            case vr::Prop_DeviceClass_Int32: read(&device_class, 4, vr::k_unInt32PropertyTag); break;
            case vr::Prop_TrackingSystemName_String:
            case vr::Prop_ActualTrackingSystemName_String: text = systems[c-1]; break;
            case vr::Prop_ControllerType_String: text = types[c-1]; break;
            case vr::Prop_SerialNumber_String: text = c == 2 ? "HANDR" : "HANDL"; break;
            case vr::Prop_ControllerHandSelectionPriority_Int32:
                if (c <= 3 && priorities[c-1]) read(&*priorities[c-1], 4, vr::k_unInt32PropertyTag);
                else { r.eError = vr::TrackedProp_UnknownProperty; r.unTag = r.unRequiredBufferSize = 0; }
                break;
            default: return vr::TrackedProp_InvalidOperation;
            }
            if (text) read(text, uint32_t(std::strlen(text) + 1), vr::k_unStringPropertyTag);
        }
        return vr::TrackedProp_Success;
    }
    vr::ETrackedPropertyError WritePropertyBatch(uint64_t c, vr::PropertyWrite_t* w, uint32_t count) override {
        if (count != 1 || w->prop != vr::Prop_ControllerHandSelectionPriority_Int32 || c > 3) return vr::TrackedProp_InvalidOperation;
        ++writes[c-1];
        if (w->writeType == vr::PropertyWrite_Erase) priorities[c-1].reset();
        else priorities[c-1] = *static_cast<int32_t*>(w->pvBuffer);
        return w->eError = vr::TrackedProp_Success;
    }
};

void TestHandPreference() {
    MockHandProperties props;
    pib::HandPreference pref;
    for (int cycle = 1; cycle <= 2; ++cycle) {
        pref.Update(props, true);
        pref.Update(props, true);
        EXPECT_TRUE(props.priorities[0] == 100 && props.priorities[1] == 100);
        pref.Update(props, false);
        pref.Update(props, false);
        EXPECT_TRUE(props.priorities[0] == -7 && !props.priorities[1]);
        EXPECT_TRUE(props.writes[0] == 2 * cycle && props.writes[1] == 2 * cycle);
        EXPECT_TRUE(props.writes[2] == 0 && props.priorities[2] == 42);
    }

    // StaleControllerCleaner + PoseObserver: positively targets Valve's driver_oculus controllers,
    // retries incomplete properties, invalidates host pointers on disconnect, and orders synthetic
    // disconnects atomically against live driver updates via generation checks.
    pib::PoseObserver observer;
    pib::StaleControllerCleaner cleaner;
    vr::TrackedDevicePose_t poses[vr::k_unMaxTrackedDeviceCount]{};
    for (int d : {0, 2, 3, 4}) {
        poses[d].bDeviceIsConnected = true;
        poses[d].bPoseIsValid = true;
        poses[d].eTrackingResult = vr::TrackingResult_Running_OK;
    }
    struct MockHost { std::vector<uint32_t> cleared; };
    MockHost own_host{}, oculus_host{}, vd_host{}, lh_host{}, other_host{};
    auto mock_pose_fn = [](void* host, uint32_t dev, const vr::DriverPose_t& p, uint32_t sz) {
        EXPECT_TRUE(sz == sizeof(vr::DriverPose_t));
        EXPECT_TRUE(!p.deviceIsConnected && !p.poseIsValid && p.result == vr::TrackingResult_Uninitialized);
        static_cast<MockHost*>(host)->cleared.push_back(dev);
    };
    struct Ctx { pib::PoseObserver* obs; std::vector<uint32_t>* log; } ctx{&observer, nullptr};
    std::vector<uint32_t> logged;
    ctx.log = &logged;
    auto lookup = [](void* c, uint32_t dev, pib::StaleControllerCleaner::ObservedPose& out) {
        return static_cast<Ctx*>(c)->obs->Lookup(dev, out);
    };
    auto invalidate = [](void* c, uint32_t dev) {
        static_cast<Ctx*>(c)->obs->Invalidate(dev);
    };
    auto disconnect_if_stale = [](void* c, uint32_t dev, void* own, uint64_t gen,
                                  uint64_t now_ms, uint64_t min_ms, const vr::DriverPose_t& p) {
        return static_cast<Ctx*>(c)->obs->DisconnectIfStale(dev, own, gen, now_ms, min_ms, p);
    };
    auto on_cleared = [](void* c, uint32_t dev) {
        static_cast<Ctx*>(c)->log->push_back(dev);
    };
    observer.Record(0, &vd_host, mock_pose_fn, sizeof(vr::DriverPose_t), 3000);
    observer.Record(2, &other_host, mock_pose_fn, sizeof(vr::DriverPose_t), 3000);
    observer.Record(3, &lh_host, mock_pose_fn, sizeof(vr::DriverPose_t), 3000);
    observer.Record(4, &oculus_host, mock_pose_fn, sizeof(vr::DriverPose_t), 3000);
    // Knuckles offline -> never clear Oculus controller
    cleaner.Update(props, poses, false, 4000, 4000, &own_host, lookup, invalidate, disconnect_if_stale, on_cleared, &ctx);
    EXPECT_TRUE(oculus_host.cleared.empty() && logged.empty());
    // Knuckles online, Oculus pose actively updating -> never clear
    observer.Record(4, &oculus_host, mock_pose_fn, sizeof(vr::DriverPose_t), 4200);
    cleaner.Update(props, poses, true, 4400, 4400, &own_host, lookup, invalidate, disconnect_if_stale, on_cleared, &ctx);
    observer.Record(4, &oculus_host, mock_pose_fn, sizeof(vr::DriverPose_t), 4500);
    // One-sided 400ms Touch pose stall while Knuckles continuously advance (4550..4899 = 349ms > 300ms, < 500ms):
    // Touch resumes at 4900 -> MUST NOT disconnect! (Distinguishes 500ms guard from 300ms.)
    cleaner.Update(props, poses, true, 4550, 4550, &own_host, lookup, invalidate, disconnect_if_stale, on_cleared, &ctx);
    cleaner.Update(props, poses, true, 4700, 4700, &own_host, lookup, invalidate, disconnect_if_stale, on_cleared, &ctx);
    cleaner.Update(props, poses, true, 4899, 4899, &own_host, lookup, invalidate, disconnect_if_stale, on_cleared, &ctx);
    EXPECT_TRUE(oculus_host.cleared.empty());
    observer.Record(4, &oculus_host, mock_pose_fn, sizeof(vr::DriverPose_t), 4900);
    cleaner.Update(props, poses, true, 4950, 4950, &own_host, lookup, invalidate, disconnect_if_stale, on_cleared, &ctx);
    EXPECT_TRUE(oculus_host.cleared.empty());
    // Process-wide vrserver stall recovery: both pause at 4950, Knuckles jumps first to 5600 (gap=650ms > 250ms)
    // before Touch resumes -> must NOT disconnect on a single post-stall Knuckles sample!
    // Also test backward timestamp regression when switching to another Knuckles controller (5600 -> 4950):
    // must reset BOTH endpoints so 5600 - 4950 cannot falsely satisfy the 500ms guard!
    cleaner.Update(props, poses, true, 4950, 5600, &own_host, lookup, invalidate, disconnect_if_stale, on_cleared, &ctx);
    cleaner.Update(props, poses, true, 5600, 5600, &own_host, lookup, invalidate, disconnect_if_stale, on_cleared, &ctx);
    cleaner.Update(props, poses, true, 4950, 5650, &own_host, lookup, invalidate, disconnect_if_stale, on_cleared, &ctx);
    EXPECT_TRUE(oculus_host.cleared.empty());
    // Oculus stays silent while Knuckles delivers an unbroken 500ms stream of advancing poses ->
    // ONLY device 4 (oculus/oculus_touch) cleared via oculus_host!
    cleaner.Update(props, poses, true, 5600, 5650, &own_host, lookup, invalidate, disconnect_if_stale, on_cleared, &ctx);
    cleaner.Update(props, poses, true, 5800, 5800, &own_host, lookup, invalidate, disconnect_if_stale, on_cleared, &ctx);
    cleaner.Update(props, poses, true, 6000, 6000, &own_host, lookup, invalidate, disconnect_if_stale, on_cleared, &ctx);
    EXPECT_TRUE(oculus_host.cleared.empty());
    cleaner.Update(props, poses, true, 6100, 6100, &own_host, lookup, invalidate, disconnect_if_stale, on_cleared, &ctx);
    EXPECT_TRUE(oculus_host.cleared.size() == 1 && oculus_host.cleared[0] == 4);
    EXPECT_TRUE(vd_host.cleared.empty() && other_host.cleared.empty() && lh_host.cleared.empty() && own_host.cleared.empty());
    EXPECT_TRUE(logged.size() == 1 && logged[0] == 4);
    // Generation mismatch aborts synthetic disconnect if a live update raced in
    pib::StaleControllerCleaner::ObservedPose snap{};
    EXPECT_TRUE(observer.Lookup(4, snap));
    vr::DriverPose_t dummy_disc{};
    EXPECT_TRUE(!observer.DisconnectIfStale(4, &own_host, snap.generation - 1, 9000, 500, dummy_disc));
    EXPECT_TRUE(oculus_host.cleared.size() == 1);
    // Retries capped at 3 if vrserver somehow leaves bDeviceIsConnected true
    cleaner.Update(props, poses, true, 6300, 6600, &own_host, lookup, invalidate, disconnect_if_stale, on_cleared, &ctx);
    cleaner.Update(props, poses, true, 6500, 7100, &own_host, lookup, invalidate, disconnect_if_stale, on_cleared, &ctx);
    cleaner.Update(props, poses, true, 6700, 7600, &own_host, lookup, invalidate, disconnect_if_stale, on_cleared, &ctx);
    EXPECT_TRUE(oculus_host.cleared.size() == 3);
    // Disconnect invalidates retained host pointer; reconnecting without a new Record does NOT call stale host
    poses[4].bDeviceIsConnected = false;
    cleaner.Update(props, poses, true, 7700, 7700, &own_host, lookup, invalidate, disconnect_if_stale, on_cleared, &ctx);
    EXPECT_TRUE(!observer.Lookup(4, snap));
    poses[4].bDeviceIsConnected = true;
    cleaner.Update(props, poses, true, 7900, 7900, &own_host, lookup, invalidate, disconnect_if_stale, on_cleared, &ctx);
    EXPECT_TRUE(oculus_host.cleared.size() == 3);
    // Fresh Record after reconnect clears cleanly again once Knuckles advances unbroken for 500ms
    observer.Record(4, &oculus_host, mock_pose_fn, sizeof(vr::DriverPose_t), 7900);
    cleaner.Update(props, poses, true, 8000, 8000, &own_host, lookup, invalidate, disconnect_if_stale, on_cleared, &ctx);
    cleaner.Update(props, poses, true, 8200, 8200, &own_host, lookup, invalidate, disconnect_if_stale, on_cleared, &ctx);
    cleaner.Update(props, poses, true, 8400, 8400, &own_host, lookup, invalidate, disconnect_if_stale, on_cleared, &ctx);
    cleaner.Update(props, poses, true, 8500, 8500, &own_host, lookup, invalidate, disconnect_if_stale, on_cleared, &ctx);
    EXPECT_TRUE(oculus_host.cleared.size() == 4);
    // Never invokes own_host or mismatched pose size
    observer.Record(4, &own_host, mock_pose_fn, sizeof(vr::DriverPose_t), 8600);
    cleaner.Update(props, poses, true, 8800, 8800, &own_host, lookup, invalidate, disconnect_if_stale, on_cleared, &ctx);
    cleaner.Update(props, poses, true, 9000, 9000, &own_host, lookup, invalidate, disconnect_if_stale, on_cleared, &ctx);
    cleaner.Update(props, poses, true, 9200, 9200, &own_host, lookup, invalidate, disconnect_if_stale, on_cleared, &ctx);
    EXPECT_TRUE(own_host.cleared.empty() && oculus_host.cleared.size() == 4);
}
#endif

void TestSuppressionOnlyLease() {
    pib::VirtualControllerState state;
    PibControllerFramePacket frame{};
    frame.flags = PIB_FLAG_SUPPRESS_HAND;
    frame.lease_ms = 2000;
    frame.hands[0].connected = frame.hands[0].system_button = 1; // Ignored on non-active packets.
    auto apply = [&](uint64_t seq, uint64_t t) {
        frame.hdr.seq = seq;
        return state.ApplyFrame(frame, t, t * kNsPerMs, false);
    };
    auto tr = apply(2, 100);
    EXPECT_TRUE(tr.frame_applied && !tr.connect_changed[0] && !tr.connect_changed[1] && !tr.active_input_changed &&
                !tr.active_input_restore && !tr.key_event_count);
    EXPECT_TRUE(!state.IsAnyVirtualActive(101) && state.ShouldSuppressHandTracking(101));
    EXPECT_TRUE(!state.SnapshotLiveState(101).active_mask && !state.lease_deadline_ms());
    EXPECT_TRUE(!apply(1, 102).frame_applied);
    EXPECT_TRUE(state.ShouldSuppressHandTracking(2100) && !state.ShouldSuppressHandTracking(2101));
    EXPECT_TRUE(apply(1, 2200).frame_applied);
    frame.flags = frame.lease_ms = 0;
    EXPECT_TRUE(apply(2, 2201).frame_applied && !state.ShouldSuppressHandTracking(2201));
    frame.flags = PIB_FLAG_SUPPRESS_HAND;
    EXPECT_TRUE(!apply(1, 2202).frame_applied);
    EXPECT_TRUE(apply(3, 2202).frame_applied && !state.ShouldSuppressHandTracking(2202));
    frame.flags |= PIB_FLAG_ACTIVE;
    frame.lease_ms = 2000;
    EXPECT_TRUE(apply(4, 2300).active_input_changed && state.ShouldSuppressHandTracking(2300));
    frame.flags = PIB_FLAG_SUPPRESS_HAND;
    EXPECT_TRUE(apply(5, 2301).active_input_restore && state.ShouldSuppressHandTracking(2301));
    EXPECT_TRUE(!state.IsAnyVirtualActive(2301));
    state.YieldToPhysical(2302);
    EXPECT_TRUE(!state.ShouldSuppressHandTracking(2302) && !apply(4, 2303).frame_applied);
}

void TestSteamVrGameplaySuppression() {
    using Mode = pib::SteamVrTakeoverMode;
    pib::SteamVrTakeoverController controller;
    pib::SteamVrTakeoverInputs in;
    in.headset_reachable = in.alignment_locked = in.right.emplace().connected = true;
    in.right->serial = "test-right";
    auto tick = [&](uint64_t now) { in.now_ms = now; return controller.Evaluate(in); };
    EXPECT_TRUE(!tick(1).suppress_hand);
    in.right->hand_switch.pickup_ready = true;
    const auto pickup = tick(2);
    EXPECT_TRUE(pickup.mode == Mode::Idle && pickup.suppress_hand && !pickup.stream_active);
    in.right->hand_switch.pickup_ready = false;
    in.right->hand_switch.putdown_ready = true;
    EXPECT_TRUE(tick(100).suppress_hand && tick(1099).suppress_hand && !tick(1100).suppress_hand);
    in.right->hand_switch.pickup_ready = true;
    in.right->hand_switch.putdown_ready = false;
    EXPECT_TRUE(tick(1110).suppress_hand);
    in.right->trigger_click = true;
    in.right->trackpad_force = .3f;
    in.right->hand_switch.pickup_ready = false;
    in.right->hand_switch.putdown_ready = true;
    for (uint64_t t : {1120, 1121, 1800, 2400}) {
        const auto hold = tick(t);
        EXPECT_TRUE(hold.mode == Mode::HomeHold && hold.force_right_home && hold.suppress_hand);
    }
    in.right->trigger_click = false;
    EXPECT_TRUE(tick(2410).suppress_hand && tick(2489).suppress_hand && tick(2490).suppress_hand);
    in.right->connected = false;
    EXPECT_TRUE(!tick(2491).suppress_hand);
    in.right->connected = in.right->hand_switch.pickup_ready = true;
    in.steamvr_suppress_hand_tracking_cfg = false;
    EXPECT_TRUE(!tick(2500).suppress_hand);

    controller.Reset();
    in.steamvr_suppress_hand_tracking_cfg = in.auto_release_for_hand_tracking_cfg = true;
    in.right->hand_switch.putdown_ready = false;
    EXPECT_TRUE(tick(3000).suppress_hand);
    in.left.emplace().connected = true;
    in.left->serial = "test-left";
    in.left->trigger_click = true;
    in.left->trackpad_force = .3f;
    EXPECT_TRUE(tick(3001).suppress_hand);
    in.left->trigger_click = false;
    const auto client = tick(4321);
    EXPECT_TRUE(client.mode == Mode::ClientMenu && client.stream_active && client.suppress_hand);
    in.right->hand_switch.pickup_ready = false;
    in.right->hand_switch.putdown_ready = in.left->hand_switch.putdown_ready = true;
    EXPECT_TRUE(tick(4322).suppress_hand && tick(5321).suppress_hand);
    const auto released = tick(5322);
    EXPECT_TRUE(!released.stream_active && !released.suppress_hand);
    in.left->trigger_click = in.right->trigger_click = true;
    in.left->hand_switch.putdown_ready = in.right->hand_switch.putdown_ready = false;
    const auto back = tick(5323);
    EXPECT_TRUE(back.mode == Mode::Idle && !back.suppress_hand && !back.stream_active);
    in.right->hand_switch.pickup_ready = true;
    EXPECT_TRUE(tick(5324).suppress_hand);
}

void TestControllerShmEncoderAndRingBuffer() {
    // Exact forward simulation of libpico_controller_tracking.client.so::alg_get_controller_data_new
    // + predict_motion_new + getResetControllerPose (verified from PICO OS 5.13.7 disassembly).
    auto simulate_pico_forward = [](int hand,
                                    const PibAlgoResult& in,
                                    int64_t target_qtimer_ns,
                                    const pib::Pose3& pose_offset_m,
                                    PibAlgoResult& out_global,
                                    PibAlgoResult& out_local) {
        out_global = in;
        // 1. +90 deg Z-axis swap: out_x = -in_y, out_y = +in_x, out_z = +in_z
        out_global.x  = -in.y;
        out_global.y  =  in.x;
        out_global.z  =  in.z;
        out_global.rw =  in.rw;
        out_global.rx = -in.ry;
        out_global.ry =  in.rx;
        out_global.rz =  in.rz;
        out_global.lin_vel[0] = -in.lin_vel[1];
        out_global.lin_vel[1] =  in.lin_vel[0];
        out_global.lin_vel[2] =  in.lin_vel[2];
        double w_body[3] = {-in.ang_vel[1], in.ang_vel[0], in.ang_vel[2]};

        pib::Quat q_init{out_global.rw, out_global.rx, out_global.ry, out_global.rz};
        pib::Vec3 w_world = q_init.rotate({w_body[0], w_body[1], w_body[2]});

        // 2. predict_motion_new
        double dt = static_cast<double>(target_qtimer_ns - in.timestamp_ns) * 1e-9;
        pib::Quat q_pred = q_init;
        pib::Vec3 p_pred{out_global.x, out_global.y, out_global.z};
        if (dt <= 1.0) {
            p_pred.x += out_global.lin_vel[0] * dt;
            p_pred.y += out_global.lin_vel[1] * dt;
            p_pred.z += out_global.lin_vel[2] * dt;
            double wnorm = std::sqrt(w_body[0] * w_body[0] + w_body[1] * w_body[1] + w_body[2] * w_body[2]);
            if (wnorm > 0.001) {
                pib::Quat dq = pib::Quat::FromAxisAngle({w_body[0] / wnorm, w_body[1] / wnorm, w_body[2] / wnorm},
                                                        wnorm * dt);
                q_pred = (q_init * dq).normalized();
            }
        }
        out_global.timestamp_ns = target_qtimer_ns;
        out_global.ang_vel[0] = w_world.x;
        out_global.ang_vel[1] = w_world.y;
        out_global.ang_vel[2] = w_world.z;

        // 3. model=1.0 lever arm addition
        pib::Vec3 lever = (hand == 0) ? pib::Vec3{-7.2606, -16.4648, 6.4187}
                                      : pib::Vec3{ 7.2606, -16.4648, 6.4187};
        pib::Vec3 p_lever = p_pred + q_pred.rotate(lever);
        out_global.x = p_lever.x;
        out_global.y = p_lever.y;
        out_global.z = p_lever.z;
        out_global.rw = q_pred.w;
        out_global.rx = q_pred.x;
        out_global.ry = q_pred.y;
        out_global.rz = q_pred.z;

        // 4. getResetControllerPose(pose_offset)
        out_local = out_global;
        pib::Quat q_loc = (pose_offset_m.q * q_pred).normalized();
        pib::Vec3 p_loc = pose_offset_m.p * 1000.0 + pose_offset_m.q.rotate(p_lever);
        out_local.x = p_loc.x;
        out_local.y = p_loc.y;
        out_local.z = p_loc.z;
        out_local.rw = q_loc.w;
        out_local.rx = q_loc.x;
        out_local.ry = q_loc.y;
        out_local.rz = q_loc.z;
    };

    // Allocate a mock type=3 ring buffer matching PICO 5.13.7 layout (0x28 + 50 * 0x2e0 = 36840 bytes)
    constexpr size_t kCap = 50;
    constexpr size_t kRingSize = sizeof(PibControllerRingHeader) + kCap * 2 * sizeof(PibAlgoResult);
    std::vector<uint8_t> ring(kRingSize, 0);
    auto* hdr = reinterpret_cast<PibControllerRingHeader*>(ring.data());
    hdr->version = 1;
    hdr->elem_size = static_cast<uint32_t>(2 * sizeof(PibAlgoResult));
    hdr->capacity = static_cast<uint32_t>(kCap);
    hdr->write_index = 40;
    hdr->data_offset = static_cast<uint32_t>(sizeof(PibControllerRingHeader));
    hdr->count = static_cast<uint32_t>(kCap);
    EXPECT_TRUE(pib::ValidateControllerRingHeader(ring.data(), ring.size()));

    // Pre-seed slot #40 RIGHT hand with sentinel bytes to verify physical hand preservation
    PibAlgoResult* slot40 = reinterpret_cast<PibAlgoResult*>(ring.data() + hdr->data_offset + 40 * hdr->elem_size);
    slot40[1].timestamp_ns = 999888777ll;
    slot40[1].x = 123.456;
    slot40[1].lin_vel[0] = 50.0;
    slot40[1].ang_vel[2] = 2.0;
    slot40[1].model_type = 1.0;
    slot40[1].is_6dof_hw = 1;
    slot40[1].confidence = 1;

    // 1. Exact round-trip at dt=0 for both LEFT and RIGHT with arbitrary non-trivial poses & velocities
    const pib::Pose3 want_l{pib::Quat::FromEulerDegYXZ(37.5, -24.0, 18.25), {-0.312, 1.145, -0.528}};
    const pib::Pose3 want_r{pib::Quat::FromEulerDegYXZ(-142.0, 31.5, -63.0), {0.289, 0.987, -0.415}};
    const pib::Vec3 want_lv_l{0.42, -0.18, 0.95};
    const pib::Vec3 want_av_l{1.2, -0.7, 0.5};
    const pib::Vec3 want_lv_r{-0.55, 0.33, -0.21};
    const pib::Vec3 want_av_r{-0.4, 1.8, -0.9};

    PibControllerHand hl{}, hr{};
    hl.connected = 1; hl.tracking_valid = 1;
    auto ql = want_l.q.toWireXYZW();
    std::memcpy(hl.pose_q, ql.data(), sizeof(hl.pose_q));
    hl.pose_p[0] = (float)want_l.p.x; hl.pose_p[1] = (float)want_l.p.y; hl.pose_p[2] = (float)want_l.p.z;
    hl.lin_vel[0] = (float)want_lv_l.x; hl.lin_vel[1] = (float)want_lv_l.y; hl.lin_vel[2] = (float)want_lv_l.z;
    hl.ang_vel[0] = (float)want_av_l.x; hl.ang_vel[1] = (float)want_av_l.y; hl.ang_vel[2] = (float)want_av_l.z;

    hr.connected = 1; hr.tracking_valid = 1;
    auto qr = want_r.q.toWireXYZW();
    std::memcpy(hr.pose_q, qr.data(), sizeof(hr.pose_q));
    hr.pose_p[0] = (float)want_r.p.x; hr.pose_p[1] = (float)want_r.p.y; hr.pose_p[2] = (float)want_r.p.z;
    hr.lin_vel[0] = (float)want_lv_r.x; hr.lin_vel[1] = (float)want_lv_r.y; hr.lin_vel[2] = (float)want_lv_r.z;
    hr.ang_vel[0] = (float)want_av_r.x; hr.ang_vel[1] = (float)want_av_r.y; hr.ang_vel[2] = (float)want_av_r.z;

    const int64_t t0 = 500000000000ll;
    PibAlgoResult enc[2]{};
    pib::EncodeControllerAlgoResult(0, hl, t0, 0, &enc[0]);
    pib::EncodeControllerAlgoResult(1, hr, t0, 79, &enc[1]);
    const double zero_motion[3]{};
    for (const auto& h : enc) {
        EXPECT_TRUE(h.timestamp_ns == t0);
        EXPECT_TRUE(std::memcmp(h.lin_vel, zero_motion, sizeof(zero_motion)) != 0);
        EXPECT_TRUE(std::memcmp(h.ang_vel, zero_motion, sizeof(zero_motion)) != 0);
        EXPECT_TRUE(std::memcmp(h.lin_acc, zero_motion, sizeof(zero_motion)) == 0);
        EXPECT_TRUE(std::memcmp(h.ang_acc, zero_motion, sizeof(zero_motion)) == 0);
    }

    // First test partial publish (only LEFT) -> must advance write_index to 41 AND preserve RIGHT slot #40!
    bool only_left[2] = {true, false};
    EXPECT_TRUE(pib::PublishControllerRingSlot(ring.data(), ring.size(), only_left, enc));
    EXPECT_TRUE(hdr->write_index == 41);
    const PibAlgoResult* slot41 = reinterpret_cast<const PibAlgoResult*>(ring.data() + hdr->data_offset + 41 * hdr->elem_size);
    EXPECT_TRUE(slot41[1].timestamp_ns == 999888777ll);
    EXPECT_NEAR(slot41[1].x, 123.456, 1e-9);
    EXPECT_TRUE(slot41[1].lin_vel[0] == 50.0 && slot41[1].ang_vel[2] == 2.0);
    EXPECT_TRUE(slot41[0].is_6dof_hw == 1 && slot41[1].is_6dof_hw == 1);

    // Now publish BOTH hands -> write_index = 42
    bool both[2] = {true, true};
    EXPECT_TRUE(pib::PublishControllerRingSlot(ring.data(), ring.size(), both, enc));
    EXPECT_TRUE(hdr->write_index == 42);
    const PibAlgoResult* slot42 = reinterpret_cast<const PibAlgoResult*>(ring.data() + hdr->data_offset + 42 * hdr->elem_size);

    const pib::Pose3 recenter{pib::Quat::FromEulerDegYXZ(55.0, 0.0, 0.0), {0.35, -0.10, 0.42}};
    PibAlgoResult gl{}, ll{}, gr{}, lr{};
    simulate_pico_forward(0, slot42[0], t0, recenter, gl, ll);
    simulate_pico_forward(1, slot42[1], t0, recenter, gr, lr);

    // At dt=0 preserve the measured pose and round-trip world motion.
    EXPECT_TRUE(gl.type == 1 && gl.confidence == 1 && gl.error == 0);
    EXPECT_TRUE(gr.type == 1 && gr.confidence == 1 && gr.error == 0);
    EXPECT_NEAR(gl.x / 1000.0, want_l.p.x, 1e-5);
    EXPECT_NEAR(gl.y / 1000.0, want_l.p.y, 1e-5);
    EXPECT_NEAR(gl.z / 1000.0, want_l.p.z, 1e-5);
    EXPECT_NEAR(pib::Quat::AngleRad({gl.rw, gl.rx, gl.ry, gl.rz}, want_l.q), 0.0, 1e-5);
    const auto check_motion = [&](const PibAlgoResult& result, const pib::Pose3& pose,
                                  pib::Vec3 lv, pib::Vec3 av, pib::Vec3 lever_m) {
        const auto expected_v = lv - av.cross(pose.q.rotate(lever_m));
        const pib::Vec3 actual_v{result.lin_vel[0], result.lin_vel[1], result.lin_vel[2]};
        const pib::Vec3 actual_w{result.ang_vel[0], result.ang_vel[1], result.ang_vel[2]};
        EXPECT_NEAR((actual_v / 1000.0 - expected_v).norm(), 0.0, 1e-6);
        EXPECT_NEAR((actual_w - av).norm(), 0.0, 1e-6);
    };
    check_motion(gl, want_l, want_lv_l, want_av_l, {-0.0072606, -0.0164648, 0.0064187});

    EXPECT_NEAR(gr.x / 1000.0, want_r.p.x, 1e-5);
    EXPECT_NEAR(gr.y / 1000.0, want_r.p.y, 1e-5);
    EXPECT_NEAR(gr.z / 1000.0, want_r.p.z, 1e-5);
    EXPECT_NEAR(pib::Quat::AngleRad({gr.rw, gr.rx, gr.ry, gr.rz}, want_r.q), 0.0, 1e-5);
    check_motion(gr, want_r, want_lv_r, want_av_r, {0.0072606, -0.0164648, 0.0064187});

    // Check recentered local pose matches recenter * global!
    pib::Pose3 exp_ll = recenter * want_l;
    EXPECT_NEAR(ll.x / 1000.0, exp_ll.p.x, 1e-5);
    EXPECT_NEAR(ll.y / 1000.0, exp_ll.p.y, 1e-5);
    EXPECT_NEAR(ll.z / 1000.0, exp_ll.p.z, 1e-5);
    EXPECT_NEAR(pib::Quat::AngleRad({ll.rw, ll.rx, ll.ry, ll.rz}, exp_ll.q), 0.0, 1e-5);

    // At 80 ms the keepalive retains the pose and a new QTimer but clears motion.
    const int64_t held_qtimer = t0 + 80 * kNsPerMs;
    const int64_t query_qtimer = held_qtimer + 40 * kNsPerMs;
    PibAlgoResult held{};
    pib::EncodeControllerAlgoResult(0, hl, held_qtimer, 80, &held);
    EXPECT_TRUE(held.timestamp_ns == held_qtimer && held.type == 1 && held.confidence == 1);
    EXPECT_TRUE(std::memcmp(held.lin_vel, zero_motion, sizeof(zero_motion)) == 0);
    EXPECT_TRUE(std::memcmp(held.ang_vel, zero_motion, sizeof(zero_motion)) == 0);
    PibAlgoResult gl40{}, ll40{};
    simulate_pico_forward(0, held, query_qtimer, recenter, gl40, ll40);
    EXPECT_TRUE(gl40.timestamp_ns == query_qtimer && ll40.timestamp_ns == query_qtimer);
    EXPECT_TRUE(gl40.x == gl.x && gl40.y == gl.y && gl40.z == gl.z);
    EXPECT_NEAR(pib::Quat::AngleRad({gl40.rw, gl40.rx, gl40.ry, gl40.rz}, {gl.rw, gl.rx, gl.ry, gl.rz}), 0.0, 1e-6);
    EXPECT_TRUE(ll40.x == ll.x && ll40.y == ll.y && ll40.z == ll.z);

    // Limits are vector magnitudes, not per-axis clamps, and remain above 2 m/s and 2 rad/s.
    PibControllerHand fast = hl;
    fast.lin_vel[0] = 3;
    fast.lin_vel[1] = 4;
    fast.lin_vel[2] = 12;
    fast.ang_vel[0] = 10;
    fast.ang_vel[1] = -10;
    fast.ang_vel[2] = 10;
    PibAlgoResult limited{};
    pib::EncodeControllerAlgoResult(0, fast, t0, 0, &limited);
    const pib::Vec3 lv{limited.lin_vel[0], limited.lin_vel[1], limited.lin_vel[2]};
    const pib::Vec3 av{limited.ang_vel[0], limited.ang_vel[1], limited.ang_vel[2]};
    EXPECT_NEAR(lv.norm(), 4000.0, 1e-9);
    EXPECT_NEAR(av.norm(), 12.0, 1e-9);
    EXPECT_TRUE(std::memcmp(limited.lin_acc, zero_motion, sizeof(zero_motion)) == 0 &&
                std::memcmp(limited.ang_acc, zero_motion, sizeof(zero_motion)) == 0);

    // Check offline encoding keeps is_6dof_hw=1 and sets type=0, confidence=0
    PibControllerHand off_h{};
    PibAlgoResult off_r{};
    pib::EncodeControllerAlgoResult(0, off_h, held_qtimer, 0, &off_r);
    EXPECT_TRUE(off_r.type == 0 && off_r.confidence == 0 && off_r.is_6dof_hw == 1 && off_r.model_type == 1.0);
}

void TestBatteryPackingAimOffsetsAndHandoffHardening() {
    // 1. Exact battery % + charging bitfield packing (zero wire-size break!)
    EXPECT_TRUE(sizeof(PibLiveState) == 64);
    EXPECT_TRUE(pib_unpack_battery_pct(pib_pack_battery(87, 0), 4) == 87);
    EXPECT_TRUE(pib_unpack_battery_charging(pib_pack_battery(87, 0)) == 0);
    EXPECT_TRUE(pib_unpack_battery_pct(pib_pack_battery(42, 1), 2) == 42);
    EXPECT_TRUE(pib_unpack_battery_charging(pib_pack_battery(42, 1)) == 1);
    EXPECT_TRUE(pib_unpack_battery_pct(pib_pack_battery(100, 1), 5) == 100);
    EXPECT_TRUE(pib_unpack_battery_pct(0, 3) == 60); // legacy zero byte -> fallback level * 20

    // Verify MapIndexToPicoHand populates battery_pct_flags
    pib::MountCalibration cal{};
    cal.valid = true;
    cal.hmd_scale = 1.0;
    pib::FollowSlamAligner aligner(cal);
    aligner.Update({}, true, 0.0, {}, true, 0.011);
    pib::LighthouseControllerSample src{};
    src.connected = true;
    src.tracking_valid = true;
    src.battery_percent = 63;
    src.charging = true;
    pib::BridgeConfig def_cfg{};
    EXPECT_TRUE(def_cfg.use_explicit_grip == true);
    pib::IndexHandInputState input_state;
    PibControllerHand lh = pib::MapIndexToPicoHand(src, false, aligner,
                                                     def_cfg.left_aim_offset, def_cfg.left_grip_offset, input_state, 1000);
    EXPECT_TRUE(pib_unpack_battery_pct(lh.battery_pct_flags, lh.battery_level) == 63);
    EXPECT_TRUE(pib_unpack_battery_charging(lh.battery_pct_flags) == 1);

    // 2. Verify default left/right aim_offset composes with XRShell case 6 to match Valve Knuckles tip (<0.05mm, <0.05deg)
    auto verify_tip = [](const pib::HandOffsetConfig& aim_cfg, double side, const pib::Vec3& tip_p, double tip_yaw_deg) {
        pib::Pose3 t_aim = aim_cfg.toPose();
        pib::Pose3 t_case6{
            (pib::Quat::FromAxisAngle({0, 1, 0}, side * 8.0 * 3.14159265358979323846 / 180.0) *
             pib::Quat::FromAxisAngle({1, 0, 0}, -10.0 * 3.14159265358979323846 / 180.0)).normalized(),
            {side * 0.006, 0.0, -0.050}
        };
        pib::Pose3 t_ray = t_aim * t_case6;
        pib::Quat q_tip = (pib::Quat::FromAxisAngle({0, 1, 0}, tip_yaw_deg * 3.14159265358979323846 / 180.0) *
                           pib::Quat::FromAxisAngle({1, 0, 0}, -40.0 * 3.14159265358979323846 / 180.0)).normalized();
        EXPECT_NEAR((t_ray.p - tip_p).norm(), 0.0, 0.00005);
        EXPECT_NEAR(pib::Quat::AngleRad(t_ray.q, q_tip), 0.0, 0.0005);
    };
    verify_tip(def_cfg.left_aim_offset,  -1.0, {+0.006, -0.015, +0.020}, -5.0);
    verify_tip(def_cfg.right_aim_offset, +1.0, {-0.006, -0.015, +0.020}, +5.0);

    // 3. Hardened SteamVR handoff: transient launcher (vrstartup.exe) pauses bridge WITHOUT powering off body trackers;
    //    real vrserver.exe session exit DOES power off ONLY body trackers while keeping head tracker + Knuckles on.
    pib::BridgeConfig pcfg{};
    pcfg.head_tracker_serial = "LHR-00000001";
    pcfg.keep_on_serials = {"LHR-00000001", "LHR-00000002", "LHR-00000003"};
    pcfg.body_tracker_serials = {"LHR-00000004", "LHR-00000005", "LHR-00000006"};
    pcfg.power_off_body_trackers_on_steamvr_exit = true;
    pib::PowerManager pm(pcfg);

    std::vector<pib::PowerDeviceSnapshot> devs = {
        {"LHR-00000002", true,  false, true, false, true, true},
        {"LHR-00000001", false, true,  true, false, true, false},
        {"LHR-00000004", false, true,  true, false, true, false},
    };
    // Launcher appears -> bridge paused immediately
    auto a1 = pm.Evaluate({10.0, false, true, true, true, false, devs});
    EXPECT_TRUE(!a1.want_pico_bridge_active);
    EXPECT_TRUE(a1.power_off_devices.empty());
    // Launcher exits without vrserver ever starting -> NO body tracker power-off!
    auto a2 = pm.Evaluate({11.0, false, false, true, true, false, devs});
    EXPECT_TRUE(a2.want_pico_bridge_active);
    EXPECT_TRUE(a2.power_off_devices.empty());
    // Now real vrserver.exe runs, then exits -> ONLY body tracker powered off!
    auto a3 = pm.Evaluate({12.0, true, true, true, true, false, devs});
    EXPECT_TRUE(!a3.want_pico_bridge_active);
    auto a4 = pm.Evaluate({15.0, false, false, true, true, false, devs});
    EXPECT_TRUE(a4.power_off_devices.size() == 1 && a4.power_off_devices[0].serial == "LHR-00000004");
}

void TestSteamVrProcessViews() {
    auto check = [](std::initializer_list<const wchar_t*> snapshot,
                    std::initializer_list<const wchar_t*> openable,
                    bool server, bool launcher, bool monitor, bool use_openable) {
        auto enumerate = [](const auto& names, const auto& visit) {
            for (const auto* name : names) {
                if (visit(name)) break;
            }
        };
        bool used_openable = false;
        const auto st = pib::detail::QuerySteamVrProcessViews(
            [&](const auto& visit) { enumerate(snapshot, visit); },
            [&](const auto& visit) {
                used_openable = true;
                enumerate(openable, visit);
            });
        EXPECT_TRUE(st.vrserver == server && st.launcher == launcher && st.vrmonitor == monitor);
        EXPECT_TRUE(used_openable == use_openable);
    };
    // A successful snapshot listing unrelated processes must not mean SteamVR is stopped.
    check({L"pib_daemon.exe"}, {L"VRSERVER.EXE", L"vrmonitor.exe"}, true, true, true, true);
    check({L"vrmonitor.exe"}, {L"vrserver.exe"}, true, true, true, true);
    check({L"vrserver.exe"}, {L"VrStartUp.exe"}, true, true, false, true);
    check({L"vrserver.exe", L"vrmonitor.exe"}, {}, true, true, true, false);
    check({L"vrserver.exe", L"vrstartup.exe"}, {L"vrmonitor.exe"}, true, true, true, true);
    check({}, {L"vrstartup.exe", L"vrserver.exe.bak"}, false, true, false, true);
    check({}, {L"not-vrserver.exe", L"vrmonitor-helper.exe"}, false, false, false, true);
}

void TestStatusHttpLoopback() {
    using json = nlohmann::json;
    using Cmd = pib::BaseStationPowerCommand;
    std::atomic<unsigned> command_mask{0};
    pib::StatusApi api({{"Station \"1\"", "02:00:00:00:00:03", 0x123ABCu}, {"Unmanaged", "", 0,
                         pib::BaseStationVersion::V1_HTC, false}},
                       false, R"(C:\pib\expected\pib_config.json)", true);
    std::string error;
    std::atomic<int> reload_mode{0};
    std::string seen_sha;
    std::atomic<bool> hold_ble_scan{false};
    std::atomic<bool> ble_scan_entered{false};
    const bool started = api.Start(0, [&](Cmd cmd) {
        command_mask.fetch_or(cmd == Cmd::Wake ? 1u : 2u);
        return true;
    }, error, [&](std::string_view expected_sha) -> pib::ReloadResult {
        seen_sha = std::string(expected_sha);
        const int mode = reload_mode.load();
        if (mode == 0) return {true, false, false, false, ""};
        if (mode == 1) return {false, true, false, false, "restart required"};
        if (mode == 2) return {false, false, false, false, "invalid config"};
        if (mode == 3) return {false, false, true, false, "config file mismatch"};
        if (mode == 4) return {false, false, false, true, "indeterminate"};
        throw std::runtime_error("simulated reload exception");
    }, [&](std::vector<pib::BaseStationConfig>& out, std::string&) {
        ble_scan_entered.store(true);
        while (hold_ble_scan.load()) std::this_thread::sleep_for(std::chrono::milliseconds(10));
        out = {
            {"LHB-FEEDFACE", "02:00:00:00:00:10", 0u, pib::BaseStationVersion::V2_VALVE, true, "5"},
            {"HTC BS 115678", "02:00:00:00:00:11", 0x12345678u, pib::BaseStationVersion::V1_HTC, true, "B"}
        };
        return true;
    });
    EXPECT_TRUE(started && api.port() != 0);
    if (!started) return;
    const std::string host = "127.0.0.1:" + std::to_string(api.port());
    const auto request = [&](std::string_view method_path, std::string_view headers = {}) {
        const SOCKET client = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (client == INVALID_SOCKET) return std::string{};
        const DWORD timeout_ms = 1500;
        setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout_ms), sizeof(timeout_ms));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = htons(api.port());
        std::string response;
        if (connect(client, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == 0) {
            const auto req = std::string(method_path) + " HTTP/1.1\r\nHost: " + host +
                             "\r\n" + std::string(headers) + "\r\n";
            if (send(client, req.data(), static_cast<int>(req.size()), 0) == req.size()) {
                char buf[1024];
                for (int n; (n = recv(client, buf, sizeof(buf), 0)) > 0;) response.append(buf, n);
            }
        }
        closesocket(client);
        return response;
    };
    const auto body = [](const std::string& response) {
        const auto end = response.find("\r\n\r\n");
        return end == std::string::npos ? json{} : json::parse(response.substr(end + 4), nullptr, false);
    };
    const auto check_keys = [](const json& item, std::initializer_list<const char*> fields) {
        EXPECT_TRUE(item.is_object() && item.size() == fields.size());
        for (const char* field : fields) EXPECT_TRUE(item.contains(field));
    };

    for (unsigned i = 0; i < 85; ++i) api.MainLog("01:02:03 [STAT] line " + std::to_string(i));
    api.BleResult(0, Cmd::Wake, true);
    api.BleResult(0, Cmd::Sleep, false);
    api.BleLog("01:02:04 [BLE] write failed");
    pib::StatusSnapshot snapshot{};
    snapshot.pid = 42;
    snapshot.loop_hz = 120.0;
    snapshot.steamvr = {false, true, true};
    snapshot.openvr_active = true;
    snapshot.observer_active = true;
    snapshot.hand_suppressed = true;
    snapshot.focus_state = "app";
    snapshot.steamvr_takeover = "ClientMenu";
    snapshot.active_source = pib::ControllerSource::SteamVR;
    snapshot.headset_ip = "192.0.2.2";
    snapshot.bs_state = pib::BaseStationState::GraceCountdown;
    snapshot.last_reason = "prewear_input";
    snapshot.devices.push_back({"left", "LHR-L", true, true, 63, false});
    api.Publish(snapshot);

    const auto response = request("GET /api/status");
    EXPECT_TRUE(response.starts_with("HTTP/1.1 200 OK\r\n"));
    EXPECT_TRUE(response.find("\r\nContent-Type: application/json\r\n") != std::string::npos);
    const auto j = body(response);
    check_keys(j, {"service", "pid", "instance_id", "no_ble", "config_path", "config_explicit", "uptime_sec", "loop_hz", "tx_hz",
                   "steamvr_running", "vrserver_running", "vrmonitor_running", "lh_active", "hmd_reachable", "hmd_6dof",
                   "headset_ip", "openvr_active", "observer_active", "hand_suppressed", "focus_state", "steamvr_takeover",
                   "virtual_active", "active_mask", "phys_pico_mask", "active_source", "align", "power", "base_stations", "devices", "logs"});
    EXPECT_TRUE(j.value("service", std::string{}) == "pico_index_bridge" &&
                j.value("instance_id", std::string{}) == api.instance_id() && !j.value("no_ble", true));
    if (j.is_object() && j.contains("align") && j.contains("power") && j.contains("devices") &&
        j.contains("base_stations") && j.contains("logs")) {
        check_keys(j.at("align"), {"locked", "pos_err_mm", "rot_err_deg", "hmd_scale", "mount_valid",
                                    "mount_source", "mount_spacecal_uncalibrated",
                                    "pair_mode", "pair_dt_ms", "reject_count", "relocal_count"});
        check_keys(j.at("power"), {"bs_state", "bs_state_code", "no_pose_sec", "no_pose_grace_sec",
                                    "bs_grace_remaining_sec", "bs_sleep_grace_sec", "last_reason"});
        EXPECT_TRUE(j.value("pid", 0) == 42 && j.value("loop_hz", 0.0) == 120.0);
        EXPECT_TRUE(j.value("active_source", "") == "steamvr");
        EXPECT_TRUE(j.value("openvr_active",false) && j.value("observer_active",false) &&
                    j.value("hand_suppressed",false) && j.value("focus_state","") == "app" &&
                    j.value("steamvr_takeover","") == "ClientMenu");
        EXPECT_TRUE(j.value("steamvr_running", false) && !j.value("vrserver_running", true) &&
                    j.value("vrmonitor_running", false));
        EXPECT_TRUE(j["power"]["bs_state"] == "grace" && j["power"]["bs_state_code"] == 2);
        EXPECT_TRUE(j["power"]["no_pose_grace_sec"] == 60 && j["power"]["bs_sleep_grace_sec"] == 180);
        EXPECT_TRUE(j["devices"].is_array() && j["devices"].size() == 1);
        if (j["devices"].size() == 1) {
            check_keys(j["devices"][0], {"role", "serial", "connected", "tracking", "battery_pct", "charging"});
            EXPECT_TRUE(j["devices"][0]["role"] == "left" && j["devices"][0]["battery_pct"] == 63);
        }
        EXPECT_TRUE(j["base_stations"].is_array() && j["base_stations"].size() == 2);
        if (j["base_stations"].size() == 2) {
            const auto& station = j["base_stations"][0];
            check_keys(station, {"name", "mac", "id_hex", "version", "channel", "managed", "awake", "last_ok"});
            EXPECT_TRUE(station["name"] == "Station \"1\"" && station["mac"] == "02:00:00:00:00:03" &&
                        station["id_hex"] == "00123ABC" && station["version"] == 1);
            EXPECT_TRUE(station["awake"] == true && station["last_ok"] == false);
            EXPECT_TRUE(j["base_stations"][1]["managed"] == false && j["base_stations"][1]["last_ok"].is_null());
        }
        EXPECT_TRUE(j["logs"].size() == 80 && j["logs"].front() == "01:02:03 [STAT] line 6" &&
                    j["logs"].back() == "01:02:04 [BLE] write failed");
    }
    // Hot-updating base stations preserves awake/last_ok for matching stations and supports BleResultByStation
    api.UpdateBaseStations({{"Station \"1\" Renamed", "02:00:00:00:00:03", 0x123ABCu,
                             pib::BaseStationVersion::V1_HTC, false},
                            {"Station 2", "02:00:00:00:00:04", 0xABCDEF01u,
                             pib::BaseStationVersion::V2_VALVE, true}});
    api.BleObservedByStation({"", "02:00:00:00:00:04", 0xABCDEF01u, pib::BaseStationVersion::V2_VALVE, true},
                             pib::ObservedBaseStationPower::Awake);
    const auto updated = body(request("GET /api/status"));
    EXPECT_TRUE(updated["base_stations"].size() == 2 &&
                updated["base_stations"][0]["awake"] == true &&
                updated["base_stations"][0]["managed"] == false &&
                updated["base_stations"][1]["version"] == 2 &&
                updated["base_stations"][1]["awake"] == true);

    // POST /api/reload responses: 200 ok + header, 409 restart_required, 400 error, 412 mismatch, 504 indeterminate, 500 exception, 403 cross-origin
    EXPECT_TRUE(request("POST /api/reload", "Origin: https://example.invalid\r\n").starts_with("HTTP/1.1 403 "));
    const auto reload_ok = request("POST /api/reload", "X-PIB-Config-Sha256: abcdef012345\r\n");
    EXPECT_TRUE(reload_ok.starts_with("HTTP/1.1 200 OK\r\n") && body(reload_ok).value("ok", false) &&
                !body(reload_ok).value("restart_required", true) && seen_sha == "abcdef012345");
    reload_mode.store(1);
    const auto reload_restart = request("POST /api/reload");
    const auto reload_restart_body = body(reload_restart);
    EXPECT_TRUE(reload_restart.starts_with("HTTP/1.1 409 Conflict\r\n") &&
                !reload_restart_body.value("ok", true) && reload_restart_body.value("restart_required", false) &&
                reload_restart_body.value("pid", 0u) > 0u &&
                reload_restart_body.value("instance_id", std::string{}) == api.instance_id() &&
                !reload_restart_body.value("no_ble", true));
    reload_mode.store(2);
    const auto reload_err = request("POST /api/reload");
    EXPECT_TRUE(reload_err.starts_with("HTTP/1.1 400 Bad Request\r\n") &&
                !body(reload_err).value("ok", true) && !body(reload_err).value("restart_required", true));
    reload_mode.store(3);
    const auto reload_mismatch = request("POST /api/reload");
    EXPECT_TRUE(reload_mismatch.starts_with("HTTP/1.1 412 Precondition Failed\r\n") &&
                body(reload_mismatch).value("config_mismatch", false));
    reload_mode.store(4);
    const auto reload_indet = request("POST /api/reload");
    EXPECT_TRUE(reload_indet.starts_with("HTTP/1.1 504 Gateway Timeout\r\n") &&
                body(reload_indet).value("indeterminate", false));
    reload_mode.store(5);
    const auto reload_ex = request("POST /api/reload");
    EXPECT_TRUE(reload_ex.starts_with("HTTP/1.1 500 Internal Server Error\r\n") &&
                !body(reload_ex).value("ok", true));
    // X-PIB-Config-Path mismatch must return 412 Precondition Failed BEFORE invoking reload callback
    reload_mode.store(0);
    const auto wrong_path = request("POST /api/reload", "X-PIB-Config-Path: C%3A%5Cpib%5Cother%5Cpib_config.json\r\n");
    EXPECT_TRUE(wrong_path.starts_with("HTTP/1.1 412 Precondition Failed\r\n") &&
                body(wrong_path).value("config_mismatch", false));
    const auto right_path = request("POST /api/reload", "X-PIB-Config-Path: C%3A%5Cpib%5Cexpected%5Cpib_config.json\r\n");
    EXPECT_TRUE(right_path.starts_with("HTTP/1.1 200 OK\r\n") &&
                body(right_path).value("ok", false) &&
                body(right_path).value("config_explicit", false));
    // X-PIB-Instance-Id mismatch on /api/reload must return 409 without reloading
    const auto wrong_reload_inst = request("POST /api/reload", "X-PIB-Instance-Id: deadbeef0000\r\n");
    EXPECT_TRUE(wrong_reload_inst.starts_with("HTTP/1.1 409 Conflict\r\n") &&
                body(wrong_reload_inst).value("instance_mismatch", false));

    EXPECT_TRUE(request("GET /api/shutdown").starts_with("HTTP/1.1 404 "));
    EXPECT_TRUE(request("POST /api/shutdown", "Origin: https://example.invalid\r\n").starts_with("HTTP/1.1 403 "));
    EXPECT_TRUE(request("POST /api/shutdown", "host: example.invalid\r\n").starts_with("HTTP/1.1 403 "));
    // Instance-specific shutdown route rejects wrong ID with 409 without stopping, and accepts matching ID with 200
    const auto wrong_inst = request("POST /api/shutdown/deadbeef0000");
    EXPECT_TRUE(wrong_inst.starts_with("HTTP/1.1 409 Conflict\r\n") && !api.shutdown_requested());
    const auto wrong_hdr = request("POST /api/shutdown", "X-PIB-Instance-Id: deadbeef0000\r\n");
    EXPECT_TRUE(wrong_hdr.starts_with("HTTP/1.1 409 Conflict\r\n") && !api.shutdown_requested());
    EXPECT_TRUE(!api.shutdown_requested() && command_mask == 0);
    // Instance-specific BLE wake/sleep routes reject wrong IDs with 409 without enqueueing, and accept matching IDs with 200
    EXPECT_TRUE(request("POST /api/ble/wake/deadbeef0000").starts_with("HTTP/1.1 409 Conflict\r\n") && command_mask == 0);
    EXPECT_TRUE(request("POST /api/ble/sleep/deadbeef0000").starts_with("HTTP/1.1 409 Conflict\r\n") && command_mask == 0);
    EXPECT_TRUE(request("POST /api/ble/wake", "X-PIB-Instance-Id: deadbeef0000\r\n").starts_with("HTTP/1.1 409 Conflict\r\n") && command_mask == 0);
    EXPECT_TRUE(body(request("POST /api/ble/wake/" + api.instance_id(), "X-PIB-Instance-Id: " + api.instance_id() + "\r\n")).value("ok", false) && command_mask == 1);
    EXPECT_TRUE(body(request("POST /api/ble/sleep/" + api.instance_id(), "X-PIB-Instance-Id: " + api.instance_id() + "\r\n")).value("ok", false) && command_mask == 3);
    EXPECT_TRUE(request("POST /api/ble/scan/deadbeef0000").starts_with("HTTP/1.1 409 Conflict\r\n"));
    // Verify POST /api/ble/scan runs off the accept loop: /api/status stays responsive and concurrent scan returns 409.
    hold_ble_scan.store(true);
    ble_scan_entered.store(false);
    std::string scan_resp;
    std::thread scan_caller([&]() {
        scan_resp = request("POST /api/ble/scan/" + api.instance_id(), "X-PIB-Instance-Id: " + api.instance_id() + "\r\n");
    });
    for (int i = 0; i < 100 && !ble_scan_entered.load(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    EXPECT_TRUE(ble_scan_entered.load());
    EXPECT_TRUE(request("GET /api/status").starts_with("HTTP/1.1 200 OK\r\n"));
    EXPECT_TRUE(request("POST /api/ble/scan/" + api.instance_id(), "X-PIB-Instance-Id: " + api.instance_id() + "\r\n")
                    .starts_with("HTTP/1.1 409 Conflict\r\n"));
    hold_ble_scan.store(false);
    scan_caller.join();
    const auto scan_json = body(scan_resp);
    EXPECT_TRUE(scan_resp.starts_with("HTTP/1.1 200 OK\r\n") && scan_json.value("ok", false) &&
                scan_json.contains("stations") && scan_json["stations"].size() == 2 &&
                scan_json["stations"][0].value("name", "") == "LHB-FEEDFACE" &&
                scan_json["stations"][0].value("channel", "") == "5" &&
                scan_json["stations"][1].value("id_hex", "") == "12345678" &&
                scan_json["stations"][1].value("channel", "") == "B");
    const auto shutdown = request("POST /api/shutdown/" + api.instance_id(), "X-PIB-Instance-Id: " + api.instance_id() + "\r\n");
    EXPECT_TRUE(shutdown.starts_with("HTTP/1.1 200 OK\r\n") && body(shutdown).value("ok", false));
    EXPECT_TRUE(api.shutdown_requested());
}

void TestHandTrackingDisabledPreventsPutdown() {
    using Source = pib::ControllerSource;
    pib::ControllerArbiter arbiter;
    pib::ArbitrationInputs in{};
    in.headset_reachable = in.alignment_locked = in.knuckles_streaming = true;
    in.headset_hand_tracking_enabled = false;
    in.hands[0] = {"left", true, true, 0};
    in.hands[1] = {"right", true, true, 0};
    in.hands[0].hand_switch.putdown_ready = true;
    in.hands[1].hand_switch.putdown_ready = true;
    auto step = [&](uint64_t t) { in.now_ms = t; return arbiter.Evaluate(in); };
    EXPECT_TRUE(step(1000).source == Source::Knuckles);
    EXPECT_TRUE(step(2500).source == Source::Knuckles); // Hand tracking OFF -> never putdown into head gaze!
    EXPECT_TRUE(step(5000).source == Source::Knuckles);

    // If hand tracking IS enabled, putdown works; turning it OFF recovers immediately to Knuckles.
    in.headset_hand_tracking_enabled = true;
    EXPECT_TRUE(step(5100).source == Source::Knuckles);
    EXPECT_TRUE(step(6200).source == Source::Hand);
    in.headset_hand_tracking_enabled = false;
    EXPECT_TRUE(step(6300).source == Source::Knuckles);

    // Same for SteamVR ClientMenu putdown & suppression.
    pib::SteamVrTakeoverController sv;
    pib::SteamVrTakeoverInputs sin{};
    sin.headset_reachable = sin.hmd_6dof = sin.alignment_locked = true;
    sin.suppress_hand_tracking_cfg = sin.auto_release_for_hand_tracking_cfg = true;
    sin.steamvr_suppress_hand_tracking_cfg = true;
    sin.headset_hand_tracking_enabled = false;
    sin.left.emplace().connected = sin.right.emplace().connected = true;
    sin.left->serial = "L"; sin.right->serial = "R";
    auto sv_tick = [&](uint64_t t) { sin.now_ms = t; return sv.Evaluate(sin); };
    sin.left->trigger_click = true; sin.left->trackpad_force = 0.3f;
    sv_tick(1000);
    sin.left->trigger_click = false;
    auto cm = sv_tick(2320);
    EXPECT_TRUE(cm.mode == pib::SteamVrTakeoverMode::ClientMenu && cm.stream_active && !cm.suppress_hand);
    sin.left->hand_switch.putdown_ready = sin.right->hand_switch.putdown_ready = true;
    EXPECT_TRUE(sv_tick(2400).stream_active);
    EXPECT_TRUE(sv_tick(4000).stream_active); // Must not putdown while headset hand tracking is OFF!
}

void TestVirtualStateHomeOnlyAndSystemUiGating() {
    pib::VirtualControllerState st;
    // 1. PIB_FLAG_HOME_KEY without PIB_FLAG_ACTIVE delivers PXR_VKEY_HOME with ZERO controller connects!
    PibControllerFramePacket home_pkt{};
    home_pkt.hdr.seq = 1;
    home_pkt.flags = PIB_FLAG_HOME_KEY;
    home_pkt.lease_ms = 2000;
    home_pkt.hands[1].system_button = 1;
    auto tr1 = st.ApplyFrame(home_pkt, 1000, 1000 * kNsPerMs, false);
    EXPECT_TRUE(tr1.frame_applied && !tr1.connect_changed[0] && !tr1.connect_changed[1]);
    EXPECT_TRUE(!tr1.active_input_changed && !st.IsAnyVirtualActive(1000));
    EXPECT_TRUE(tr1.key_event_count == 1 && tr1.key_events[0].keycode == PXR_VKEY_HOME && tr1.key_events[0].is_down == 1);

    home_pkt.hdr.seq = 2;
    home_pkt.hands[1].system_button = 0;
    auto tr2 = st.ApplyFrame(home_pkt, 1100, 1100 * kNsPerMs, false);
    EXPECT_TRUE(tr2.key_event_count == 1 && tr2.key_events[0].keycode == PXR_VKEY_HOME && tr2.key_events[0].is_down == 0);
    EXPECT_TRUE(!tr2.connect_changed[0] && !tr2.connect_changed[1] && !st.IsAnyVirtualActive(1100));

    // 2. PIB_FLAG_SYSTEM_UI_ONLY stays invisible while app (VD) has focus, connects on system_ui,
    //    and synchronously disconnects the instant SetFocusState(true, false) is called!
    st.SetFocusState(true, false);
    PibControllerFramePacket ui_pkt{};
    ui_pkt.hdr.seq = 3;
    ui_pkt.flags = PIB_FLAG_ACTIVE | PIB_FLAG_PREFER_VIRTUAL | PIB_FLAG_SYSTEM_UI_ONLY | PIB_FLAG_USE_EXPLICIT_GRIP;
    ui_pkt.lease_ms = 2000;
    ui_pkt.hands[0].connected = ui_pkt.hands[1].connected = 1;
    ui_pkt.hands[0].tracking_valid = ui_pkt.hands[1].tracking_valid = 1;
    ui_pkt.hands[0].pose_q[3] = ui_pkt.hands[1].pose_q[3] = 1.0f;
    ui_pkt.hands[0].grip_q[3] = ui_pkt.hands[1].grip_q[3] = 1.0f;
    auto tr_app = st.ApplyFrame(ui_pkt, 1200, 1200 * kNsPerMs, false);
    EXPECT_TRUE(tr_app.frame_applied && !tr_app.connect_changed[0] && !tr_app.connect_changed[1]);
    EXPECT_TRUE(!st.IsAnyVirtualActive(1200));

    st.SetFocusState(true, true);
    auto tr_enter = st.Tick(1205, false);
    EXPECT_TRUE(st.IsVirtualHandActive(0, 1205) && st.IsVirtualHandActive(1, 1205));
    EXPECT_TRUE(tr_enter.connect_changed[0] && tr_enter.connect_state[0] == 1);
    EXPECT_TRUE(tr_enter.connect_changed[1] && tr_enter.connect_state[1] == 1);

    st.SetFocusState(true, false);
    EXPECT_TRUE(!st.IsAnyVirtualActive(1210)); // Synchronous cut before Tick!
    pxrTracking_ trk{};
    EXPECT_TRUE(!st.FillTrackingData(0, &trk, 1210));
    auto tr_leave = st.Tick(1210, false);
    EXPECT_TRUE(tr_leave.connect_changed[0] && tr_leave.connect_state[0] == 0);
    EXPECT_TRUE(tr_leave.connect_changed[1] && tr_leave.connect_state[1] == 0);
    EXPECT_TRUE(tr_leave.active_input_restore);

    // 3. tracking_valid==0 must NOT fabricate a fake pose!
    st.SetFocusState(true, true);
    ui_pkt.hdr.seq = 4;
    ui_pkt.hands[0].tracking_valid = 0;
    st.ApplyFrame(ui_pkt, 1300, 1300 * kNsPerMs, false);
    pxrPosef_ grip{};
    EXPECT_TRUE(!st.FillTrackingData(0, &trk, 1300));
    EXPECT_TRUE(!st.FillExplicitGripPose(0, &grip, 1300));
    EXPECT_TRUE(st.FillTrackingData(1, &trk, 1300));
}

void TestPowerManagerChargingAndExternalSync() {
    // 1. DecodeValveV2PowerByte mapping
    EXPECT_TRUE(pib::DecodeValveV2PowerByte(0x00) == pib::ObservedBaseStationPower::Asleep);
    EXPECT_TRUE(pib::DecodeValveV2PowerByte(0x02) == pib::ObservedBaseStationPower::Asleep);
    EXPECT_TRUE(pib::DecodeValveV2PowerByte(0x01) == pib::ObservedBaseStationPower::Awake);
    EXPECT_TRUE(pib::DecodeValveV2PowerByte(0x0B) == pib::ObservedBaseStationPower::Awake);

    // 2. Charging -> manual sleep -> charge finishes / cable unplugged:
    //    - Must NOT wake base stations (no spurious prewear_input!)
    //    - Head tracker, body tracker, and controllers MUST auto-power-off even while bs_state_ == UnknownAsleep!
    pib::BridgeConfig cfg{};
    cfg.head_tracker_serial = "head";
    cfg.head_tracker_idle_off_sec = 120;
    cfg.body_tracker_idle_off_sec = 180;
    cfg.controller_idle_off_sec = 300;
    pib::PowerManager pm(cfg);
    pib::PowerInputs in{};
    in.headset_reachable = true;
    in.hmd_pose_valid = false;
    in.devices = {
        {"left", true, false, true, true, false, false},
        {"head", false, true, true, true, false, false},
        {"body1", false, true, true, true, false, false},
    };
    auto step = [&](double t) { in.now_sec = t; return pm.Evaluate(in); };

    // Start while charging & user manually sleeps BS via API
    in.manual_ble_sleep = true;
    auto ms = step(10.0);
    in.manual_ble_sleep = false;
    EXPECT_TRUE(pm.bs_state() == pib::BaseStationState::UnknownAsleep && !ms.wake_base_stations);
    in.manual_ble_sleep_completed = true;
    step(12.0);
    in.manual_ble_sleep_completed = false;

    // Keep charging for a while
    EXPECT_TRUE(!step(50.0).wake_base_stations);

    // Charging finishes / cable unplugged on head tracker & body1 (direct charging: true -> false)
    // and Knuckles unplugs from PC USB (2s disconnect then RF reconnect)!
    in.devices[1].charging = false;
    in.devices[2].charging = false;
    in.devices[0].connected = false;
    auto unplug1 = step(51.0);
    EXPECT_TRUE(!unplug1.wake_base_stations && pm.bs_state() == pib::BaseStationState::UnknownAsleep);
    // Even a cable-tug motion within 3s settle window must not wake bases!
    in.devices[1].any_button_or_motion = true;
    EXPECT_TRUE(!step(52.0).wake_base_stations);
    in.devices[1].any_button_or_motion = false;
    // Knuckles reconnects over RF 2s after USB unplug
    in.devices[0].connected = true;
    in.devices[0].charging = false;
    auto unplug2 = step(53.0);
    EXPECT_TRUE(!unplug2.wake_base_stations && pm.bs_state() == pib::BaseStationState::UnknownAsleep);

    // At 52 + 120 = 172s, head tracker auto-powers-off even though BS stayed UnknownAsleep!
    EXPECT_TRUE(step(171.9).power_off_devices.empty());
    auto head_off = step(172.0);
    EXPECT_TRUE(!head_off.wake_base_stations && head_off.power_off_devices.size() == 1 &&
                head_off.power_off_devices[0].serial == "head" &&
                head_off.power_off_devices[0].reason == "head_tracker_idle");
    in.devices[1].connected = false;

    // At 51 + 180 = 231s, body tracker auto-powers-off even though BS stayed UnknownAsleep!
    EXPECT_TRUE(step(230.9).power_off_devices.empty());
    auto body_off = step(231.0);
    EXPECT_TRUE(body_off.power_off_devices.size() == 1 &&
                body_off.power_off_devices[0].serial == "body1" &&
                body_off.power_off_devices[0].reason == "body_tracker_idle");
    in.devices[2].connected = false;

    // At 53 + 300 = 353s, idle Knuckles auto-powers-off without ever waking bases!
    auto ctl_off = step(353.0);
    EXPECT_TRUE(!ctl_off.wake_base_stations && ctl_off.power_off_devices.size() == 1 &&
                ctl_off.power_off_devices[0].serial == "left" &&
                ctl_off.power_off_devices[0].reason == "controller_idle");

    // 3. External optical wake sync (HTC V1 + Valve V2), and occlusion must NOT cancel BLE sleep!
    in.devices = {{"left", true, false, true, false, true, false, 80, false, true}};
    EXPECT_TRUE(!step(400.0).wake_base_stations); // optical_light_seen starts
    auto opt_wake = step(402.0); // >= 1.5s continuous light -> syncs Awake -> enters GraceCountdown (since idle)
    EXPECT_TRUE(!opt_wake.wake_base_stations && pm.bs_state() == pib::BaseStationState::GraceCountdown);

    // Putting headset/controllers in a case/shelf drops optical_light_seen -> must NOT abort GraceCountdown!
    in.devices[0].optical_light_seen = false;
    in.devices[0].tracking_valid = false;
    step(405.0);
    EXPECT_TRUE(pm.bs_state() == pib::BaseStationState::GraceCountdown);
    EXPECT_TRUE(step(425.0).sleep_base_stations == false && pm.bs_state() == pib::BaseStationState::GraceCountdown);
    auto grace_done = step(582.0); // 402 + 180s -> real BLE SLEEP fires even while occluded!
    EXPECT_TRUE(grace_done.sleep_base_stations && pm.bs_state() == pib::BaseStationState::UnknownAsleep);

    // 4. Manual Sleep while active must power off ALL running non-charging Lighthouse devices
    //    (controllers, head tracker, body trackers — even in keep_on_serials), drop bridge active,
    //    NOT bounce back to immediate BLE WAKE on the same tick or while devices drain, retry once
    //    after 20s if a device stays connected, and allow normal wake once devices are turned back on!
    in.hmd_pose_valid = true;
    in.devices = {
        {"left", true, false, true, false, true, true, 80, true, true},
        {"right", true, false, true, true, false, false, 90, false, false}, // charging: skipped
        {"head", false, true, true, false, true, false, 80, false, true},
        {"body1", false, true, true, false, true, false, 80, false, true},
    };
    EXPECT_TRUE(step(600.0).wake_base_stations && pm.bs_state() == pib::BaseStationState::Awake);
    in.manual_ble_sleep = true;
    auto man_sleep = step(605.0);
    in.manual_ble_sleep = false;
    EXPECT_TRUE(!man_sleep.wake_base_stations && !man_sleep.want_pico_bridge_active &&
                pm.bs_state() == pib::BaseStationState::UnknownAsleep);
    EXPECT_TRUE(man_sleep.power_off_devices.size() == 3);
    auto has_manual_off = [&](const pib::PowerActions& a, const char* s, bool retry) {
        return std::any_of(a.power_off_devices.begin(), a.power_off_devices.end(), [&](const auto& r) {
            return r.serial == s && r.reason == "manual_bs_sleep" && r.retry == retry;
        });
    };
    EXPECT_TRUE(has_manual_off(man_sleep, "left", false) &&
                has_manual_off(man_sleep, "head", false) &&
                has_manual_off(man_sleep, "body1", false));
    // While devices are powering off, nudging a controller must NOT re-wake base stations!
    in.devices[0].any_button_or_motion = false;
    step(605.5);
    in.devices[0].any_button_or_motion = true;
    auto nudge = step(606.0);
    EXPECT_TRUE(!nudge.wake_base_stations && !nudge.want_pico_bridge_active &&
                pm.bs_state() == pib::BaseStationState::UnknownAsleep);
    // While BLE sleep is still in-flight (>15s with optical sweeps), optical sync must NOT clear manual hold!
    EXPECT_TRUE(!step(622.0).wake_base_stations && pm.bs_state() == pib::BaseStationState::UnknownAsleep);
    // Async BLE sleep completion clears BLE-pending and refreshes optical cooldown (15s spin-down protection)
    in.manual_ble_sleep_completed = true;
    step(623.0);
    in.manual_ble_sleep_completed = false;
    for (auto& d : in.devices) d.optical_light_seen = false; // base stations finished spinning down
    EXPECT_TRUE(pm.bs_state() == pib::BaseStationState::UnknownAsleep);
    // Rejecting head's PowerOff retries ONLY head after 2s without consuming body1's 20s retry!
    in.devices[0].connected = false;
    pm.ReportPowerOffRejected("head", 605.0);
    auto head_rej = step(623.5);
    EXPECT_TRUE(head_rej.power_off_devices.size() == 1 && has_manual_off(head_rej, "head", true));
    in.devices[2].connected = false;
    // body1 STILL receives its own 20s retry at t=625.0!
    EXPECT_TRUE(step(624.9).power_off_devices.empty());
    auto man_retry = step(625.0);
    EXPECT_TRUE(man_retry.power_off_devices.size() == 1 && has_manual_off(man_retry, "body1", true));
    // Even if body1 never disconnects, exhausted target retires 5s later (t=630.0) so:
    //  (a) normal idle policy resumes for body1 (t=600+180=780s), and
    //  (b) a newly turned-on controller can wake base stations cleanly!
    step(631.0);
    auto body1_resumed_idle = step(781.0);
    EXPECT_TRUE(std::any_of(body1_resumed_idle.power_off_devices.begin(), body1_resumed_idle.power_off_devices.end(),
                            [](const auto& r) { return r.serial == "body1" && r.reason == "body_tracker_idle"; }));
    in.devices[3].connected = false;
    in.devices[0].connected = true;
    in.devices[0].any_button_or_motion = true;
    auto rewake = step(790.0);
    EXPECT_TRUE(rewake.wake_base_stations && pm.bs_state() == pib::BaseStationState::Awake);
    // Same-tick manual_ble_sleep + manual_ble_sleep_completed clears BLE-pending immediately
    in.manual_ble_sleep = true;
    in.manual_ble_sleep_completed = true;
    auto fast_sleep = step(800.0);
    in.manual_ble_sleep = false;
    in.manual_ble_sleep_completed = false;
    EXPECT_TRUE(pm.bs_state() == pib::BaseStationState::UnknownAsleep && !fast_sleep.wake_base_stations);
    // External optical wake works after 15s cooldown (proves BLE-pending was cleared on the same tick!)
    in.devices = {{"left", true, false, true, false, true, false, 80, false, true}};
    step(816.0);
    step(818.0);
    EXPECT_TRUE(pm.bs_state() == pib::BaseStationState::GraceCountdown);
    // SteamVR exit while manual BLE sleep is still in-flight must preserve hold and NOT auto-wake!
    in.steamvr_running = true;
    step(820.0);
    in.manual_ble_sleep = true;
    step(821.0);
    in.manual_ble_sleep = false;
    in.steamvr_running = false;
    EXPECT_TRUE(!step(822.0).wake_base_stations && pm.bs_state() == pib::BaseStationState::UnknownAsleep);
    in.manual_ble_sleep_completed = true;
    step(825.0);
    in.manual_ble_sleep_completed = false;

    // 5. 100% charge completion while wearing headset must NOT hijack PICO OS / wake bases until touched!
    pib::PowerManager pm2(cfg);
    pib::PowerInputs in2{};
    in2.headset_reachable = true;
    in2.hmd_pose_valid = true;
    in2.devices = {{"left", true, false, true, true, false, false, 99, false, false}};
    in2.now_sec = 10.0;
    EXPECT_TRUE(!pm2.Evaluate(in2).wake_base_stations);
    in2.devices[0].charging = false; // Hits 100% while user watches movie with HMD on
    in2.devices[0].battery_pct = 100;
    in2.now_sec = 11.0;
    auto full_chg = pm2.Evaluate(in2);
    EXPECT_TRUE(!full_chg.want_pico_bridge_active && !full_chg.wake_base_stations);
    // Picking up / pressing controller immediately clears post-charge idle and wakes;
    // releasing within the 10s window must NOT re-insert into post-charge idle!
    in2.devices[0].controller_held = true;
    in2.now_sec = 15.0;
    auto picked_up = pm2.Evaluate(in2);
    EXPECT_TRUE(picked_up.want_pico_bridge_active && picked_up.wake_base_stations);
    in2.devices[0].controller_held = false;
    in2.now_sec = 16.0;
    EXPECT_TRUE(pm2.Evaluate(in2).want_pico_bridge_active);

    // 5b. Body tracker still auto-powers-off during native Knuckles use; rejected head-tracker PowerOff retries after 2s;
    //     coasting pose (tracking_valid=true, optical_light_seen=false) still triggers no_optical_tracking wake retry!
    in2.devices = {
        {"left", true, false, true, false, true, false, 80, true, false},
        {"head", false, true, true, false, true, false, 80, false, false},
        {"body", false, true, true, false, true, false, 80, false, false},
    };
    in2.now_sec = 20.0;
    EXPECT_TRUE(pm2.Evaluate(in2).want_pico_bridge_active);
    in2.now_sec = 55.0; // >30s after wake at t=15 with optical_light_seen=false despite tracking_valid=true
    auto opt_retry = pm2.Evaluate(in2);
    EXPECT_TRUE(opt_retry.wake_base_stations && opt_retry.bs_reason == "no_optical_tracking");
    in2.devices[0].optical_light_seen = true;
    in2.now_sec = 325.0; // body tracker idle >= 300s while Knuckles still active in PICO OS!
    auto native_body_off = pm2.Evaluate(in2);
    EXPECT_TRUE(native_body_off.want_pico_bridge_active && native_body_off.power_off_devices.size() == 1 &&
                native_body_off.power_off_devices[0].serial == "body" &&
                native_body_off.power_off_devices[0].reason == "body_tracker_idle");
    // Rejected head-tracker idle off refunds attempt and retries after 2s
    in2.devices = {{"head", false, true, true, false, false, false, 80, false, false}};
    in2.hmd_pose_valid = false;
    in2.now_sec = 400.0; pm2.Evaluate(in2);
    in2.now_sec = 525.0;
    auto head_try1 = pm2.Evaluate(in2);
    EXPECT_TRUE(head_try1.power_off_devices.size() == 1 && head_try1.power_off_devices[0].serial == "head");
    pm2.ReportPowerOffRejected("head", 525.0);
    in2.now_sec = 526.0; EXPECT_TRUE(pm2.Evaluate(in2).power_off_devices.empty());
    in2.now_sec = 527.5;
    auto head_try2 = pm2.Evaluate(in2);
    EXPECT_TRUE(head_try2.power_off_devices.size() == 1 && head_try2.power_off_devices[0].serial == "head");

    // 6. ble_power_available == false suppresses phantom GraceCountdown / bs_sleep_sync while keeping idle off!
    pib::PowerManager pm3(cfg);
    pib::PowerInputs in3{};
    in3.ble_power_available = false;
    in3.headset_reachable = true;
    in3.hmd_pose_valid = false;
    in3.devices = {{"left", true, false, true, false, true, false, 80, false, true}};
    in3.now_sec = 10.0;
    EXPECT_TRUE(!pm3.Evaluate(in3).wake_base_stations && pm3.bs_state() == pib::BaseStationState::UnknownAsleep);
    in3.now_sec = 200.0;
    EXPECT_TRUE(!pm3.Evaluate(in3).sleep_base_stations && pm3.bs_state() == pib::BaseStationState::UnknownAsleep);
    in3.now_sec = 310.0;
    auto no_ble_off = pm3.Evaluate(in3);
    EXPECT_TRUE(!no_ble_off.sleep_base_stations && no_ble_off.power_off_devices.size() == 1 &&
                no_ble_off.power_off_devices[0].reason == "controller_idle");

    // 7. Deliberate button press reclaims Knuckles from Hand even across delayed optical lock!
    pib::ControllerArbiter arb;
    pib::ArbitrationInputs ain{};
    ain.headset_reachable = ain.alignment_locked = ain.knuckles_streaming = true;
    ain.headset_hand_tracking_enabled = true;
    const pib::HandSwitchActivity resting{.trackpad_known = true, .pose_known = true, .stationary = true, .putdown_ready = true};
    ain.hands[0] = {"left", true, true, 0, resting};
    ain.now_ms = 1000; EXPECT_TRUE(arb.Evaluate(ain).source == pib::ControllerSource::Knuckles);
    ain.now_ms = 1100; EXPECT_TRUE(arb.Evaluate(ain).source == pib::ControllerSource::Knuckles); // arms putdown timer
    ain.now_ms = 2200; EXPECT_TRUE(arb.Evaluate(ain).source == pib::ControllerSource::Hand);
    ain.knuckles_streaming = false;
    // Bases asleep -> tracking_valid=false when button is pressed & released, then optics lock 2s later!
    ain.hands[0].tracking_valid = false;
    ain.hands[0].intent_mask = 1u << 3; // Trigger click edge
    ain.now_ms = 2300;
    auto prewake_dec = arb.Evaluate(ain);
    EXPECT_TRUE(prewake_dec.source == pib::ControllerSource::Hand && prewake_dec.prewake_knuckles);
    ain.hands[0].intent_mask = 0; // User releases button while waiting for bases to wake
    ain.now_ms = 2400;
    EXPECT_TRUE(arb.Evaluate(ain).source == pib::ControllerSource::Hand);
    ain.hands[0].tracking_valid = true; // Base stations spin up & optical tracking locks
    ain.now_ms = 4500;
    auto reclaimed = arb.Evaluate(ain);
    EXPECT_TRUE(reclaimed.source == pib::ControllerSource::Knuckles &&
                std::string_view(reclaimed.reason) == "knuckles_intent");

    // 8. ControllerArbiter::UpdateConfig applies auto_release_for_hand_tracking and knuckles_putdown_sec live.
    pib::BridgeConfig hot_cfg{};
    hot_cfg.auto_release_for_hand_tracking = true;
    hot_cfg.knuckles_putdown_sec = 0.4;
    arb.UpdateConfig(hot_cfg);
    ain.knuckles_streaming = true;
    ain.now_ms = 5000;
    EXPECT_TRUE(arb.Evaluate(ain).source == pib::ControllerSource::Knuckles);
    ain.now_ms = 5450;
    EXPECT_TRUE(arb.Evaluate(ain).source == pib::ControllerSource::Hand);
    hot_cfg.auto_release_for_hand_tracking = false;
    arb.UpdateConfig(hot_cfg);
    ain.now_ms = 5500;
    EXPECT_TRUE(arb.Evaluate(ain).source == pib::ControllerSource::Knuckles);

    // 9. Disabling power_off_body_trackers_on_steamvr_exit cancels an already-armed exit shutdown window,
    //    and a controller serial accidentally listed in body_tracker_serials is never powered off on exit.
    pib::BridgeConfig exit_cfg{};
    exit_cfg.head_tracker_serial = "head";
    exit_cfg.body_tracker_serials = {"body1", "left_ctl"};
    exit_cfg.power_off_body_trackers_on_steamvr_exit = true;
    pib::PowerManager pm_exit(exit_cfg);
    pib::PowerInputs ein{};
    ein.steamvr_running = true;
    ein.now_sec = 10.0;
    pm_exit.Evaluate(ein);
    ein.steamvr_running = false;
    ein.devices = {
        {"left_ctl", true, false, true, false, true, false, 80, false, true},
        {"body1", false, true, true, false, true, false, 80, false, true}
    };
    ein.now_sec = 11.0;
    auto exit_act = pm_exit.Evaluate(ein);
    EXPECT_TRUE(exit_act.power_off_devices.size() == 1 && exit_act.power_off_devices[0].serial == "body1");
    // Now hot-disable power_off_body_trackers_on_steamvr_exit within the 25s window: a newly appearing body2 must NOT power off!
    exit_cfg.power_off_body_trackers_on_steamvr_exit = false;
    pm_exit.UpdateConfig(exit_cfg);
    ein.devices.push_back({"body2", false, true, true, false, true, false, 80, false, true});
    ein.now_sec = 15.0;
    EXPECT_TRUE(pm_exit.Evaluate(ein).power_off_devices.empty());

    // 10. Disabling and re-enabling BLE (or losing/restoring managed stations) during GraceCountdown
    //     without intervening device activity must re-arm a fresh countdown and eventually sleep bases.
    pib::BridgeConfig ble_cfg{};
    ble_cfg.enable_ble_power = true;
    ble_cfg.bs_sleep_grace_sec = 30;
    pib::PowerManager pm_ble(ble_cfg);
    pib::PowerInputs bin{};
    bin.ble_power_available = true;
    bin.steamvr_running = true;
    bin.now_sec = 10.0;
    EXPECT_TRUE(pm_ble.Evaluate(bin).wake_base_stations);
    EXPECT_TRUE(pm_ble.bs_state() == pib::BaseStationState::Awake);
    // Enter GraceCountdown
    bin.steamvr_running = false;
    bin.now_sec = 20.0;
    EXPECT_TRUE(!pm_ble.Evaluate(bin).sleep_base_stations);
    EXPECT_TRUE(pm_ble.bs_state() == pib::BaseStationState::GraceCountdown);
    // Disable BLE power mid-countdown
    ble_cfg.enable_ble_power = false;
    pm_ble.UpdateConfig(ble_cfg);
    bin.now_sec = 25.0;
    EXPECT_TRUE(!pm_ble.Evaluate(bin).sleep_base_stations);
    EXPECT_TRUE(pm_ble.bs_state() == pib::BaseStationState::Awake);
    // Re-enable BLE power while still idle -> must establish a fresh 30s countdown and sleep at t=60
    ble_cfg.enable_ble_power = true;
    pm_ble.UpdateConfig(ble_cfg);
    bin.now_sec = 30.0;
    EXPECT_TRUE(!pm_ble.Evaluate(bin).sleep_base_stations);
    EXPECT_TRUE(pm_ble.bs_state() == pib::BaseStationState::GraceCountdown);
    bin.now_sec = 60.0;
    EXPECT_TRUE(pm_ble.Evaluate(bin).sleep_base_stations);
    EXPECT_TRUE(pm_ble.bs_state() == pib::BaseStationState::UnknownAsleep);
    // Same sequence for removing and restoring the last managed station (ble_power_available false -> true)
    bin.steamvr_running = true;
    bin.now_sec = 100.0;
    EXPECT_TRUE(pm_ble.Evaluate(bin).wake_base_stations);
    bin.steamvr_running = false;
    bin.now_sec = 110.0;
    pm_ble.Evaluate(bin);
    EXPECT_TRUE(pm_ble.bs_state() == pib::BaseStationState::GraceCountdown);
    bin.ble_power_available = false;
    bin.now_sec = 115.0;
    pm_ble.Evaluate(bin);
    EXPECT_TRUE(pm_ble.bs_state() == pib::BaseStationState::Awake);
    bin.ble_power_available = true;
    bin.now_sec = 120.0;
    pm_ble.Evaluate(bin);
    EXPECT_TRUE(pm_ble.bs_state() == pib::BaseStationState::GraceCountdown);
    bin.now_sec = 150.0;
    EXPECT_TRUE(pm_ble.Evaluate(bin).sleep_base_stations);

    // 11. LoadBridgeConfigFromJson parses a single buffer atomically, validates explicit base_stations,
    //     and leaves `out` untouched on failure
    pib::BridgeConfig parsed_buf{};
    parsed_buf.send_hz = 144;
    std::string buf_err;
    EXPECT_TRUE(!pib::LoadBridgeConfigFromJson("{bad json", parsed_buf, &buf_err));
    EXPECT_TRUE(parsed_buf.send_hz == 144);
    EXPECT_TRUE(!pib::LoadBridgeConfigFromJson(
        R"({"base_stations":[{"name":"Future","mac":"02:00:00:00:00:01","id_hex":"11223344","version":3,"managed":true}]})",
        parsed_buf, &buf_err));
    EXPECT_TRUE(!pib::LoadBridgeConfigFromJson(
        R"({"base_stations":[{"name":"BadMac","mac":"not-a-mac","id_hex":"11223344","version":1,"managed":true}]})",
        parsed_buf, &buf_err));
    EXPECT_TRUE(!pib::LoadBridgeConfigFromJson(
        R"({"base_stations":[{"name":"V1ZeroId","mac":"02:00:00:00:00:01","id_hex":"00000000","version":1,"managed":true}]})",
        parsed_buf, &buf_err));
    EXPECT_TRUE(!pib::LoadBridgeConfigFromJson(
        R"({"base_stations":{"name":"Only this one"}})",
        parsed_buf, &buf_err));
    // Duplicate normalized MACs across colon and compact forms must be rejected
    EXPECT_TRUE(!pib::LoadBridgeConfigFromJson(
        R"({"base_stations":[{"name":"A","mac":"02:00:00:00:00:01","version":2,"managed":false},{"name":"B","mac":"020000000001","version":2,"managed":true}]})",
        parsed_buf, &buf_err));
    // Repeated base_stations key (e.g. explicit list followed by empty []) must be rejected instead of falling back to discovery
    EXPECT_TRUE(!pib::LoadBridgeConfigFromJson(
        R"({"base_stations":[{"name":"A","mac":"02:00:00:00:00:01","version":2,"managed":true}],"base_stations":[]})",
        parsed_buf, &buf_err));
    // Large 64-bit ports wrapping to 0 in 16/32-bit int must be rejected
    EXPECT_TRUE(!pib::LoadBridgeConfigFromJson(R"({"status_port":4294967296})", parsed_buf, &buf_err));
    EXPECT_TRUE(!pib::LoadBridgeConfigFromJson(R"({"headset_port":65536})", parsed_buf, &buf_err));
    EXPECT_TRUE(!pib::LoadBridgeConfigFromJson(R"({"headset_port":-1})", parsed_buf, &buf_err));
    // Large 64-bit versions wrapping to 1/2 in 32-bit int must be rejected
    EXPECT_TRUE(!pib::LoadBridgeConfigFromJson(
        R"({"base_stations":[{"name":"Wrap1","mac":"02:00:00:00:00:01","version":4294967297,"managed":true}]})",
        parsed_buf, &buf_err));
    EXPECT_TRUE(!pib::LoadBridgeConfigFromJson(
        R"({"base_stations":[{"name":"Wrap2","mac":"02:00:00:00:00:01","version":18446744073709551615,"managed":true}]})",
        parsed_buf, &buf_err));
    EXPECT_TRUE(!pib::LoadBridgeConfigFromJson(
        R"({"base_stations":[{"name":"BadIdChars","mac":"02:00:00:00:00:01","id_hex":"12zz34","version":2,"managed":true}]})",
        parsed_buf, &buf_err));
    EXPECT_TRUE(!pib::LoadBridgeConfigFromJson(
        R"({"base_stations":[{"name":"V1WhitespaceId","mac":"02:00:00:00:00:01","id_hex":"   ","version":1,"managed":true}]})",
        parsed_buf, &buf_err));
    // Fractional or out-of-range timing/rate values must be rejected (never silently truncated to int)
    EXPECT_TRUE(!pib::LoadBridgeConfigFromJson(R"({"send_hz": 120.9})", parsed_buf, &buf_err));
    EXPECT_TRUE(!pib::LoadBridgeConfigFromJson(R"({"bs_sleep_grace_sec": 0.75})", parsed_buf, &buf_err));
    EXPECT_TRUE(!pib::LoadBridgeConfigFromJson(R"({"no_pose_grace_sec": -1})", parsed_buf, &buf_err));
    EXPECT_TRUE(!pib::LoadBridgeConfigFromJson(R"({"send_hz": 10})", parsed_buf, &buf_err));
    EXPECT_TRUE(!pib::LoadBridgeConfigFromJson(R"({"knuckles_putdown_sec": 0.05})", parsed_buf, &buf_err));
    EXPECT_TRUE(pib::LoadBridgeConfigFromJson(
        R"({"send_hz": 90, "status_port": 29756, "base_stations":[{"name":"V1HexPrefix","mac":"02:00:00:00:00:01","id_hex":"0x12345678","version":1,"managed":true},{"name":"V2WhitespaceId","mac":"02:00:00:00:00:02","id_hex":"   ","version":2,"managed":true},{"name":"V1Unmanaged","mac":"02:00:00:00:00:03","id_hex":"00000000","version":1,"managed":false}]})",
        parsed_buf, &buf_err));
    EXPECT_TRUE(parsed_buf.send_hz == 90 && parsed_buf.base_stations.size() == 3 &&
                parsed_buf.base_stations[0].id == 0x12345678u && parsed_buf.base_stations[1].id == 0u);

    // 12. Selecting a different head tracker never reuses the previous tracker's SpaceSync mount calibration
    const std::string two_profiles = R"([
        {"tracker_serial":"LHR-HEAD-A","hmd_serial":"HMD1","validProfile":true,"hmdScale":1.01,"rel_qw":1,"rel_qx":0,"rel_qy":0,"rel_qz":0,"rel_tx":0.1,"rel_ty":0.2,"rel_tz":0.3},
        {"tracker_serial":"LHR-HEAD-B","hmd_serial":"HMD1","validProfile":true,"hmdScale":1.02,"rel_qw":1,"rel_qx":0,"rel_qy":0,"rel_qz":0,"rel_tx":-0.1,"rel_ty":0.0,"rel_tz":0.05}
    ])";
    pib::MountCalibration matched_b{};
    EXPECT_TRUE(pib::ParseSpaceSyncConfigJson(two_profiles, matched_b, "LHR-HEAD-B"));
    EXPECT_TRUE(matched_b.valid && matched_b.head_tracker_serial == "LHR-HEAD-B" && std::abs(matched_b.rel_t.x + 0.1) < 1e-6);
    pib::MountCalibration unmatched_c{};
    EXPECT_TRUE(!pib::ParseSpaceSyncConfigJson(two_profiles, unmatched_c, "LHR-HEAD-C") && !unmatched_c.valid);
    pib::BridgeConfig other_head{};
    EXPECT_TRUE(pib::LoadBridgeConfigFromJson(R"({"head_tracker_serial":"LHR-UNMATCHED-TEST-999"})", other_head, &buf_err));
    EXPECT_TRUE(other_head.head_tracker_serial == "LHR-UNMATCHED-TEST-999" && !other_head.mount.valid);

    // 13. AsyncBleWorker concurrency:
    //     (a) Older in-flight Wake unwinding after BLE disable must NEVER erase a newer queued Sleep.
    //     (b) Newly managed station added while BLE is disabled is woken on re-enable when Awake.
    struct MockBleRecord {
        std::string mac;
        pib::BaseStationPowerCommand cmd;
    };
    struct BlockingMockBle final : pib::IBaseStationBleController {
        std::mutex m;
        std::condition_variable cv;
        bool hold_first_write = false;
        bool in_first_write = false;
        bool release_first_write = false;
        std::vector<MockBleRecord> calls;

        bool SendCommand(const pib::BaseStationConfig& bs, pib::BaseStationPowerCommand cmd, std::string*) override {
            std::unique_lock<std::mutex> lk(m);
            calls.push_back({bs.mac, cmd});
            if (hold_first_write && calls.size() == 1) {
                in_first_write = true;
                cv.notify_all();
                cv.wait(lk, [&] { return release_first_write; });
            }
            cv.notify_all();
            return true;
        }
        pib::ObservedBaseStationPower QueryPowerState(const pib::BaseStationConfig&, std::string*) override {
            return pib::ObservedBaseStationPower::Unknown;
        }
    };

    const pib::BaseStationConfig st_a{"BS-A", "02:00:00:00:00:01", 0x11111111u, pib::BaseStationVersion::V1_HTC, true};
    const pib::BaseStationConfig st_b{"BS-B", "02:00:00:00:00:02", 0x22222222u, pib::BaseStationVersion::V1_HTC, true};
    {
        auto ctrl_owner = std::make_unique<BlockingMockBle>();
        auto* mock = ctrl_owner.get();
        mock->hold_first_write = true;
        pib::StatusApi st_api({st_a, st_b});
        pib::AsyncBleWorker worker(std::move(ctrl_owner), {st_a, st_b}, true, st_api);
        worker.Enqueue(pib::BaseStationPowerCommand::Wake, "test_wake", 0);
        {
            std::unique_lock<std::mutex> lk(mock->m);
            EXPECT_TRUE(mock->cv.wait_for(lk, std::chrono::seconds(2), [&] { return mock->in_first_write; }));
        }
        // Queue newer Sleep, then disable automatic BLE BEFORE releasing Wake on station A
        worker.Enqueue(pib::BaseStationPowerCommand::Sleep, "test_sleep", 0);
        worker.UpdateConfig({st_a, st_b}, false, pib::BaseStationState::UnknownAsleep, false);
        {
            std::lock_guard<std::mutex> lk(mock->m);
            mock->release_first_write = true;
        }
        mock->cv.notify_all();
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        // Re-enable automatic BLE while UnknownAsleep -> must replay the newer Sleep for BOTH A and B!
        worker.UpdateConfig({st_a, st_b}, true, pib::BaseStationState::UnknownAsleep, false);
        {
            std::unique_lock<std::mutex> lk(mock->m);
            EXPECT_TRUE(mock->cv.wait_for(lk, std::chrono::seconds(2), [&] { return mock->calls.size() >= 3; }));
            int sleep_a = 0, sleep_b = 0;
            for (const auto& c : mock->calls) {
                if (c.cmd == pib::BaseStationPowerCommand::Sleep && c.mac == st_a.mac) ++sleep_a;
                if (c.cmd == pib::BaseStationPowerCommand::Sleep && c.mac == st_b.mac) ++sleep_b;
            }
            EXPECT_TRUE(sleep_a == 1 && sleep_b == 1);
        }
    }
    {
        auto ctrl_owner = std::make_unique<BlockingMockBle>();
        auto* mock = ctrl_owner.get();
        pib::BaseStationConfig st_b_off = st_b;
        st_b_off.managed = false;
        pib::StatusApi st_api({st_a, st_b_off});
        pib::AsyncBleWorker worker(std::move(ctrl_owner), {st_a, st_b_off}, false, st_api);
        // Enable station B while automatic BLE is disabled and bases are Awake
        worker.UpdateConfig({st_a, st_b}, false, pib::BaseStationState::Awake, false);
        std::this_thread::sleep_for(std::chrono::milliseconds(40));
        {
            std::lock_guard<std::mutex> lk(mock->m);
            EXPECT_TRUE(mock->calls.empty());
        }
        // Re-enable automatic BLE without changing station list -> station B must be woken without cycling A
        worker.UpdateConfig({st_a, st_b}, true, pib::BaseStationState::Awake, false);
        {
            std::unique_lock<std::mutex> lk(mock->m);
            EXPECT_TRUE(mock->cv.wait_for(lk, std::chrono::seconds(2), [&] { return mock->calls.size() == 1; }));
            EXPECT_TRUE(mock->calls[0].mac == st_b.mac && mock->calls[0].cmd == pib::BaseStationPowerCommand::Wake);
        }
    }
    // 14. Station enabled during GraceCountdown:
    //     (a) Resuming Awake wakes the newly managed station.
    //     (b) Resolving to UnknownAsleep discards the pending wake.
    {
        auto ctrl_owner = std::make_unique<BlockingMockBle>();
        auto* mock = ctrl_owner.get();
        pib::BaseStationConfig st_b_off = st_b;
        st_b_off.managed = false;
        pib::StatusApi st_api({st_a, st_b_off});
        pib::AsyncBleWorker worker(std::move(ctrl_owner), {st_a, st_b_off}, true, st_api);
        worker.UpdateConfig({st_a, st_b}, true, pib::BaseStationState::GraceCountdown, false);
        std::this_thread::sleep_for(std::chrono::milliseconds(40));
        {
            std::lock_guard<std::mutex> lk(mock->m);
            EXPECT_TRUE(mock->calls.empty());
        }
        worker.OnPowerState(pib::BaseStationState::Awake, false);
        {
            std::unique_lock<std::mutex> lk(mock->m);
            EXPECT_TRUE(mock->cv.wait_for(lk, std::chrono::seconds(2), [&] { return mock->calls.size() == 1; }));
            EXPECT_TRUE(mock->calls[0].mac == st_b.mac && mock->calls[0].cmd == pib::BaseStationPowerCommand::Wake);
        }
    }
    {
        auto ctrl_owner = std::make_unique<BlockingMockBle>();
        auto* mock = ctrl_owner.get();
        pib::BaseStationConfig st_b_off = st_b;
        st_b_off.managed = false;
        pib::StatusApi st_api({st_a, st_b_off});
        pib::AsyncBleWorker worker(std::move(ctrl_owner), {st_a, st_b_off}, true, st_api);
        worker.UpdateConfig({st_a, st_b}, true, pib::BaseStationState::GraceCountdown, false);
        worker.OnPowerState(pib::BaseStationState::UnknownAsleep, false);
        worker.OnPowerState(pib::BaseStationState::Awake, false);
        std::this_thread::sleep_for(std::chrono::milliseconds(40));
        {
            std::lock_guard<std::mutex> lk(mock->m);
            EXPECT_TRUE(mock->calls.empty());
        }
        // Multiline station name in BLE log token must be flattened to single line
        EXPECT_TRUE(pib::SanitizeBleLogToken("Study\nPrivate\rBedroom") == "Study Private Bedroom");
    }
    // 15. Pending v2 power observation interrupted MID-QUERY by SteamVR must invalidate that result and re-run after SteamVR exits
    {
        struct V2QueryMockBle final : pib::IBaseStationBleController {
            std::mutex m;
            std::condition_variable cv;
            int queries = 0;
            bool in_first_query = false;
            bool release_first_query = false;
            bool SendCommand(const pib::BaseStationConfig&, pib::BaseStationPowerCommand, std::string*) override { return true; }
            pib::ObservedBaseStationPower QueryPowerState(const pib::BaseStationConfig&, std::string*) override {
                std::unique_lock<std::mutex> lk(m);
                const int q = ++queries;
                if (q == 1) {
                    in_first_query = true;
                    cv.notify_all();
                    cv.wait(lk, [&] { return release_first_query; });
                }
                cv.notify_all();
                return pib::ObservedBaseStationPower::Awake;
            }
        };
        const pib::BaseStationConfig st_v2{"LHB-TEST", "02:00:00:00:00:09", 0x99999999u, pib::BaseStationVersion::V2_VALVE, true};
        auto ctrl_owner = std::make_unique<V2QueryMockBle>();
        auto* mock = ctrl_owner.get();
        pib::StatusApi st_api({st_v2});
        pib::AsyncBleWorker worker(std::move(ctrl_owner), {st_v2}, true, st_api);
        // Wait until first v2 QueryPowerState is held open in-flight
        {
            std::unique_lock<std::mutex> lk(mock->m);
            EXPECT_TRUE(mock->cv.wait_for(lk, std::chrono::seconds(2), [&] { return mock->in_first_query; }));
        }
        // SteamVR starts while the final v2 query is blocked -> must invalidate that observation and keep poll armed
        worker.SetSteamVrActive(true);
        {
            std::lock_guard<std::mutex> lk(mock->m);
            mock->release_first_query = true;
        }
        mock->cv.notify_all();
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        EXPECT_TRUE(worker.ConsumeObservedPower() == pib::ObservedBaseStationPower::Unknown);
        // Exiting SteamVR must re-run the pending v2 poll and publish ObservedBaseStationPower::Awake
        worker.SetSteamVrActive(false);
        {
            std::unique_lock<std::mutex> lk(mock->m);
            EXPECT_TRUE(mock->cv.wait_for(lk, std::chrono::seconds(2), [&] { return mock->queries == 2; }));
        }
        bool published = false;
        for (int attempt = 0; attempt < 50; ++attempt) {
            if (worker.ConsumeObservedPower() == pib::ObservedBaseStationPower::Awake) {
                published = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        EXPECT_TRUE(published);
    }
    // 16. Constructing AsyncBleWorker while SteamVR is ALREADY active must NOT start any v2 query until SteamVR exits
    {
        struct StartupSteamVrMockBle final : pib::IBaseStationBleController {
            std::mutex m;
            std::condition_variable cv;
            int queries = 0;
            bool SendCommand(const pib::BaseStationConfig&, pib::BaseStationPowerCommand, std::string*) override { return true; }
            pib::ObservedBaseStationPower QueryPowerState(const pib::BaseStationConfig&, std::string*) override {
                std::lock_guard<std::mutex> lk(m);
                ++queries;
                cv.notify_all();
                return pib::ObservedBaseStationPower::Awake;
            }
        };
        const pib::BaseStationConfig st_v2{"LHB-INIT", "02:00:00:00:00:0A", 0xAAAAAAAAu, pib::BaseStationVersion::V2_VALVE, true};
        auto ctrl_owner = std::make_unique<StartupSteamVrMockBle>();
        auto* mock = ctrl_owner.get();
        pib::StatusApi st_api({st_v2});
        pib::AsyncBleWorker worker(std::move(ctrl_owner), {st_v2}, true, st_api, {}, /*initial_steamvr_active=*/true);
        std::this_thread::sleep_for(std::chrono::milliseconds(60));
        {
            std::lock_guard<std::mutex> lk(mock->m);
            EXPECT_TRUE(mock->queries == 0);
        }
        worker.SetSteamVrActive(false);
        {
            std::unique_lock<std::mutex> lk(mock->m);
            EXPECT_TRUE(mock->cv.wait_for(lk, std::chrono::seconds(2), [&] { return mock->queries == 1; }));
        }
        bool published = false;
        for (int attempt = 0; attempt < 50; ++attempt) {
            if (worker.ConsumeObservedPower() == pib::ObservedBaseStationPower::Awake) {
                published = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        EXPECT_TRUE(published);
    }
    // 17. Adding a new managed v2 station via UpdateConfig must install its StatusApi row BEFORE
    //     the worker's first fast v2 observation / wake result runs so StatusApi never discards it.
    {
        struct FastReloadMockBle final : pib::IBaseStationBleController {
            std::mutex m;
            std::condition_variable cv;
            int queries = 0;
            int wakes = 0;
            bool SendCommand(const pib::BaseStationConfig&, pib::BaseStationPowerCommand cmd, std::string*) override {
                std::lock_guard<std::mutex> lk(m);
                if (cmd == pib::BaseStationPowerCommand::Wake) ++wakes;
                cv.notify_all();
                return true;
            }
            pib::ObservedBaseStationPower QueryPowerState(const pib::BaseStationConfig&, std::string*) override {
                std::lock_guard<std::mutex> lk(m);
                ++queries;
                cv.notify_all();
                return pib::ObservedBaseStationPower::Awake;
            }
        };
        const pib::BaseStationConfig st_new{"LHB-NEW", "02:00:00:00:00:0B", 0xBBBBBBBBu, pib::BaseStationVersion::V2_VALVE, true};
        auto ctrl_owner = std::make_unique<FastReloadMockBle>();
        auto* mock = ctrl_owner.get();
        pib::StatusApi st_api({});
        pib::AsyncBleWorker worker(std::move(ctrl_owner), {}, true, st_api);
        worker.UpdateConfig({st_new}, true, pib::BaseStationState::Awake, false);
        {
            std::unique_lock<std::mutex> lk(mock->m);
            EXPECT_TRUE(mock->cv.wait_for(lk, std::chrono::seconds(2), [&] { return mock->queries >= 1 && mock->wakes >= 1; }));
        }
        // Poll StatusApi JSON until the fast result is reflected (wait briefly for BleResultByStation after SendCommand returns)
        bool row_awake_and_ok = false;
        for (int attempt = 0; attempt < 50; ++attempt) {
            auto j = nlohmann::json::parse(st_api.StatusJson());
            if (j.contains("base_stations") && j["base_stations"].is_array() && j["base_stations"].size() == 1 &&
                j["base_stations"][0].value("name", "") == "LHB-NEW" &&
                j["base_stations"][0]["awake"].is_boolean() && j["base_stations"][0]["awake"].get<bool>() &&
                j["base_stations"][0]["last_ok"].is_boolean() && j["base_stations"][0]["last_ok"].get<bool>()) {
                row_awake_and_ok = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        EXPECT_TRUE(row_awake_and_ok);
    }
    // 18. Native BLE base-station name classification, Steam lighthousedb.json V1 ID enrichment, and /api/ble/scan route
    {
        EXPECT_TRUE(pib::FormatBluetoothMac(0x02000000AABBull) == "02:00:00:00:AA:BB");
        pib::BaseStationVersion ver = pib::BaseStationVersion::V1_HTC;
        std::string suf4;
        EXPECT_TRUE(pib::ClassifyBleBaseStationName("LHB-1A2B3C4D", ver, suf4) &&
                    ver == pib::BaseStationVersion::V2_VALVE && suf4.empty());
        EXPECT_TRUE(pib::ClassifyBleBaseStationName("HTC BS 99CD12", ver, suf4) &&
                    ver == pib::BaseStationVersion::V1_HTC && suf4 == "CD12");
        EXPECT_TRUE(!pib::ClassifyBleBaseStationName("Xbox Wireless Controller", ver, suf4));
        EXPECT_TRUE(!pib::ClassifyBleBaseStationName("LHB-", ver, suf4));

        const std::string fake_lhdb = R"({
            "base_stations": [
                {"config": {"modelId": 9, "serialNumber": 305419896},
                 "dynamic_states": [{"time_last_seen": 100, "dynamic_state": {"basestation_mode": 2, "sobChannel": 0}}]},
                {"config": {"modelId": 9, "serialNumber": 2864434397},
                 "dynamic_states": [{"time_last_seen": 100, "dynamic_state": {"basestation_mode": 3, "sobChannel": 0}}]},
                {"config": {"modelId": 10, "serialNumber": 4277009102},
                 "dynamic_states": [{"time_last_seen": 200, "dynamic_state": {"basestation_mode": 0, "sobChannel": 4}}]},
                {"config": {"modelId": 10, "serialNumber": 2576963192},
                 "dynamic_states": [{"time_last_seen": 200, "dynamic_state": {"basestation_mode": 0, "sobChannel": 1}}]}
            ]
        })";
        // Note: 2576963192 == 0x99995678 (a V2 station sharing last 4 hex digits 5678 with V1 0x12345678).
        std::vector<pib::SteamLighthouseDbStation> db_stations;
        EXPECT_TRUE(pib::ParseSteamLighthouseDbStations(fake_lhdb, db_stations) && db_stations.size() == 4 &&
                    db_stations[0].id == 0x12345678u && db_stations[0].channel == "B" &&
                    db_stations[1].id == 0xAABBCCDDu && db_stations[1].channel == "C" &&
                    db_stations[2].id == 0xFEEDFACEu && db_stations[2].channel == "5");
        std::vector<uint32_t> lh_ids;
        EXPECT_TRUE(pib::ParseSteamLighthouseDbBaseIds(fake_lhdb, lh_ids) && lh_ids.size() == 4 &&
                    lh_ids[0] == 0x12345678u && lh_ids[1] == 0xAABBCCDDu);

        std::vector<pib::BaseStationConfig> scanned{
            {"LHB-FEEDFACE", "02:00:00:00:00:10", 0, pib::BaseStationVersion::V2_VALVE, false},
            {"LHB-DEADBEEF", "02:00:00:00:00:13", 0, pib::BaseStationVersion::V2_VALVE, false},
            {"HTC BS 115678", "02:00:00:00:00:11", 0, pib::BaseStationVersion::V1_HTC, false},
            {"HTC BS 99FFFF", "02:00:00:00:00:12", 0, pib::BaseStationVersion::V1_HTC, false},
        };
        pib::EnrichDiscoveredBaseStations(scanned, {}, db_stations);
        pib::EnrichBaseStationChannels(scanned, db_stations);
        // Local V2 matched in lighthousedb.json is auto-managed with channel 5
        EXPECT_TRUE(scanned[0].managed && scanned[0].id == 0u && scanned[0].channel == "5");
        // Nearby foreign V2 absent from OVR and lighthousedb.json is listed but NOT auto-managed
        EXPECT_TRUE(!scanned[1].managed && scanned[1].id == 0u && scanned[1].channel.empty());
        // V1 matched uniquely by last 4 hex digits (5678 -> 0x12345678) ignoring V2 0x99995678 collision
        EXPECT_TRUE(scanned[2].managed && scanned[2].id == 0x12345678u && scanned[2].channel == "B");
        // V1 without matching ID remains discovered but unmanaged until user supplies back-label ID
        EXPECT_TRUE(!scanned[3].managed && scanned[3].id == 0u && scanned[3].channel.empty());

        // MergeDiscoveredBaseStations updates channel/id/managed on fresh scans (including opt-out revocation),
        // while cached merges (apply_managed=false) preserve fresh OVR opt-out state.
        std::vector<pib::BaseStationConfig> live_list{
            {"HTC BS 115678", "02:00:00:00:00:11", 0u, pib::BaseStationVersion::V1_HTC, false, ""},
        };
        EXPECT_TRUE(pib::MergeDiscoveredBaseStations(live_list, {scanned[2], scanned[0]}, true));
        EXPECT_TRUE(live_list.size() == 2 && live_list[0].id == 0x12345678u &&
                    live_list[0].channel == "B" && live_list[0].managed &&
                    live_list[1].name == "LHB-FEEDFACE" && live_list[1].channel == "5");
        EXPECT_TRUE(!pib::MergeDiscoveredBaseStations(live_list, {scanned[2], scanned[0]}, true));
        // Fresh scan reporting OVR opt-out revokes managed=true -> false
        auto revoked = scanned[2];
        revoked.managed = false;
        EXPECT_TRUE(pib::MergeDiscoveredBaseStations(live_list, {revoked}, true) && !live_list[0].managed);
        // Cached merge (apply_managed=false) must NOT re-enable an OVR-disabled station
        EXPECT_TRUE(!pib::MergeDiscoveredBaseStations(live_list, {scanned[2]}, false) && !live_list[0].managed);
    }
}

void TestSpaceCalibratorMountCompat() {
    // 1. Standard mixed-VR SpaceCalibrator profile (reference = HMD/oculus, target = lighthouse tracker)
    // Verify exact Euler XYZ (roll->X, yaw->Y, pitch->Z in radians), meters translation, inversion S^-1, and scale 1/s.
    const double roll = 0.25, yaw = -0.70, pitch = 0.40;
    const pib::Vec3 s_trans{0.03, 0.11, -0.04};
    const double sc_scale = 1.02;
    const std::string sc_std = R"([
      {
        "reference_tracking_system": "oculus",
        "target_tracking_system": "lighthouse",
        "reference_device": { "tracking_system": "oculus", "model": "Quest/PICO", "serial": "WMHD-TEST-01" },
        "target_device": { "tracking_system": "lighthouse", "model": "VIVE Tracker 3.0 MV", "serial": "LHR-SC-HEAD-1" },
        "scale": 1.02,
        "relative_pos_calibrated": true,
        "lock_relative_position": true,
        "relative_transform": {
          "x": 0.03, "y": 0.11, "z": -0.04,
          "roll": 0.25, "yaw": -0.70, "pitch": 0.40
        }
      }
    ])";

    pib::MountCalibration cal;
    bool uncal = true;
    EXPECT_TRUE(pib::ParseSpaceCalibratorConfigJson(sc_std, cal, {}, &uncal));
    EXPECT_TRUE(cal.valid && !uncal && !cal.spacecal_uncalibrated_detected);
    EXPECT_TRUE(cal.source == pib::MountCalibrationSource::SpaceCalibrator);
    EXPECT_TRUE(std::string(pib::MountCalibrationSourceName(cal.source)) == "spacecalibrator");
    EXPECT_TRUE(cal.head_tracker_serial == "LHR-SC-HEAD-1" && cal.hmd_serial == "WMHD-TEST-01");
    EXPECT_NEAR(cal.hmd_scale, 1.0 / sc_scale, 1e-9);

    // End-to-end SE(3) + non-unit scale check:
    // In SpaceCalibrator, target (lighthouse) displacement scales by sc_scale into reference (SLAM):
    //   delta_p_slam = R(C) * (sc_scale * delta_p_lh) = R(C) * delta_p_lh / hmd_scale, where hmd_scale = 1 / sc_scale.
    {
        const pib::Quat q_s = (pib::Quat::FromAxisAngle({1.0, 0.0, 0.0}, roll) *
                               pib::Quat::FromAxisAngle({0.0, 1.0, 0.0}, yaw) *
                               pib::Quat::FromAxisAngle({0.0, 0.0, 1.0}, pitch)).normalized();
        const pib::Pose3 S{q_s, s_trans};
        const pib::Pose3 C{pib::Quat::FromEulerDegYXZ(42.0, -7.0, 5.0), {0.35, -0.18, 0.92}};
        const pib::Pose3 R_hmd_slam{pib::Quat::FromEulerDegYXZ(-15.0, 12.0, -3.0), {0.10, 1.62, -0.25}};
        const pib::Pose3 T_tracker_lh = C.inverse() * R_hmd_slam * S;

        // Rigid unit-scale check
        pib::MountCalibration rigid_cal = cal;
        rigid_cal.hmd_scale = 1.0;
        pib::FollowSlamAligner rigid_aligner(rigid_cal);
        EXPECT_TRUE(rigid_aligner.Update(T_tracker_lh, true, 0.0, R_hmd_slam, true, 0.011));
        const pib::Pose3 knu_lh{pib::Quat::FromEulerDegYXZ(20.0, -30.0, 10.0), {-0.22, 1.10, 0.45}};
        const pib::Pose3 knu_expected = C * knu_lh;
        const pib::Pose3 knu_actual = rigid_aligner.TransformPose(knu_lh, {});
        EXPECT_NEAR((knu_actual.p - knu_expected.p).norm(), 0.0, 1e-9);
        EXPECT_NEAR(pib::Quat::AngleRad(knu_actual.q, knu_expected.q), 0.0, 1e-9);

        // Non-unit scale absolute position check (sensitive to BOTH mount offset and scale direction):
        // p_hmd_lh = (T_tracker_lh * S^-1).p; absolute SLAM pos = R_hmd_slam.p + R(C) * (knu_lh.p - p_hmd_lh) * sc_scale
        pib::FollowSlamAligner scaled_aligner(cal);
        EXPECT_TRUE(scaled_aligner.Update(T_tracker_lh, true, 0.0, R_hmd_slam, true, 0.011));
        const pib::Vec3 p_hmd_lh = (T_tracker_lh * S.inverse()).p;
        const pib::Vec3 expected_scaled_p = R_hmd_slam.p + C.q.rotate(knu_lh.p - p_hmd_lh) * sc_scale;
        const pib::Pose3 slam_a = scaled_aligner.TransformPose(knu_lh, {});
        EXPECT_NEAR((slam_a.p - expected_scaled_p).norm(), 0.0, 1e-9);
        EXPECT_NEAR(pib::Quat::AngleRad(slam_a.q, (C.q * knu_lh.q).normalized()), 0.0, 1e-9);
    }

    // 2. Inverted SpaceCalibrator direction (reference = lighthouse head tracker, target = oculus HMD)
    const std::string sc_inv = R"([
      {
        "reference_device": { "tracking_system": "lighthouse", "model": "Tundra Tracker", "serial": "LHR-SC-INV" },
        "target_device": { "tracking_system": "oculus", "model": "HMD", "serial": "HMD-INV" },
        "scale": 1.03,
        "relative_pos_calibrated": true,
        "relative_transform": {
          "x": -0.02, "y": -0.09, "z": 0.05,
          "roll": -0.15, "yaw": 0.50, "pitch": -0.20
        }
      }
    ])";
    pib::MountCalibration inv_cal;
    EXPECT_TRUE(pib::ParseSpaceCalibratorConfigJson(sc_inv, inv_cal));
    EXPECT_TRUE(inv_cal.valid && inv_cal.source == pib::MountCalibrationSource::SpaceCalibrator);
    EXPECT_TRUE(inv_cal.head_tracker_serial == "LHR-SC-INV" && inv_cal.hmd_serial == "HMD-INV");
    EXPECT_NEAR(inv_cal.hmd_scale, 1.03, 1e-9);
    {
        const pib::Quat q_s = (pib::Quat::FromAxisAngle({1.0, 0.0, 0.0}, -0.15) *
                               pib::Quat::FromAxisAngle({0.0, 1.0, 0.0}, 0.50) *
                               pib::Quat::FromAxisAngle({0.0, 0.0, 1.0}, -0.20)).normalized();
        const pib::Pose3 S{q_s, {-0.02, -0.09, 0.05}};
        const pib::Pose3 C_lh_to_slam{pib::Quat::FromEulerDegYXZ(-25.0, 4.0, -2.0), {-0.4, 0.2, 0.6}};
        const pib::Pose3 T_tracker_lh{pib::Quat::FromEulerDegYXZ(10.0, 8.0, 1.0), {0.15, 1.70, -0.10}};
        // Inverted: R = T_tracker_lh, T = R_hmd_slam, T_hmd_lh = T_tracker_lh * S
        const pib::Pose3 R_hmd_slam = C_lh_to_slam * (T_tracker_lh * S);
        const pib::Pose3 knu_lh{pib::Quat::FromEulerDegYXZ(-12.0, 18.0, 7.0), {0.30, 1.25, -0.35}};

        pib::MountCalibration rigid_inv = inv_cal;
        rigid_inv.hmd_scale = 1.0;
        pib::FollowSlamAligner aligner(rigid_inv);
        EXPECT_TRUE(aligner.Update(T_tracker_lh, true, 0.0, R_hmd_slam, true, 0.011));
        const pib::Pose3 knu_expected = C_lh_to_slam * knu_lh;
        const pib::Pose3 knu_actual = aligner.TransformPose(knu_lh, {});
        EXPECT_NEAR((knu_actual.p - knu_expected.p).norm(), 0.0, 1e-9);
        EXPECT_NEAR(pib::Quat::AngleRad(knu_actual.q, knu_expected.q), 0.0, 1e-9);

        // Non-unit scale absolute position check in inverted direction (hmd_scale = 1.03)
        pib::FollowSlamAligner scaled_inv(inv_cal);
        EXPECT_TRUE(scaled_inv.Update(T_tracker_lh, true, 0.0, R_hmd_slam, true, 0.011));
        const pib::Vec3 p_hmd_lh = (T_tracker_lh * S).p;
        const pib::Vec3 expected_inv_p = R_hmd_slam.p + C_lh_to_slam.q.rotate(knu_lh.p - p_hmd_lh) / 1.03;
        const pib::Pose3 inv_actual = scaled_inv.TransformPose(knu_lh, {});
        EXPECT_NEAR((inv_actual.p - expected_inv_p).norm(), 0.0, 1e-9);
    }

    // 3. Uncalibrated SpaceCalibrator profile (explicit relative_pos_calibrated = false on valid HMD+tracker pair)
    // must NOT become valid, must NOT leak head_tracker_serial, and must set spacecal_uncalibrated_detected = true.
    const std::string sc_uncal = R"([
      {
        "reference_tracking_system": "oculus",
        "target_tracking_system": "lighthouse",
        "reference_device": { "tracking_system": "oculus", "model": "PICO 4 Pro", "serial": "WMHD-1" },
        "target_device": { "tracking_system": "lighthouse", "model": "VIVE Tracker 3.0 MV", "serial": "LHR-UNCAL" },
        "relative_pos_calibrated": false,
        "relative_transform": { "x": 0, "y": 0, "z": 0, "roll": 0, "yaw": 0, "pitch": 0 }
      }
    ])";
    pib::MountCalibration bad_cal;
    uncal = false;
    EXPECT_TRUE(!pib::ParseSpaceCalibratorConfigJson(sc_uncal, bad_cal, {}, &uncal));
    EXPECT_TRUE(!bad_cal.valid && bad_cal.head_tracker_serial.empty() && uncal && bad_cal.spacecal_uncalibrated_detected);

    // Preferred serial mismatch on uncalibrated profile must NOT trigger false uncalibrated warning
    uncal = false;
    EXPECT_TRUE(!pib::ParseSpaceCalibratorConfigJson(sc_uncal, bad_cal, "LHR-OTHER", &uncal));
    EXPECT_TRUE(!bad_cal.valid && !uncal && !bad_cal.spacecal_uncalibrated_detected);

    // 4. Reject same-system, missing transform fields, and >2 m absurd translation
    const std::string sc_same_sys = R"([{
      "reference_device": { "tracking_system": "lighthouse", "serial": "LHR-A" },
      "target_device": { "tracking_system": "lighthouse", "serial": "LHR-B" },
      "relative_pos_calibrated": true,
      "relative_transform": { "x": 0.01, "y": 0.02, "z": 0.03, "roll": 0, "yaw": 0, "pitch": 0 }
    }])";
    EXPECT_TRUE(!pib::ParseSpaceCalibratorConfigJson(sc_same_sys, bad_cal, {}, &uncal) && !uncal);

    const std::string sc_huge_t = R"([{
      "reference_device": { "tracking_system": "oculus", "serial": "HMD" },
      "target_device": { "tracking_system": "lighthouse", "serial": "LHR-HUGE" },
      "relative_pos_calibrated": true,
      "relative_transform": { "x": 5.0, "y": 0.0, "z": 0.0, "roll": 0, "yaw": 0, "pitch": 0 }
    }])";
    EXPECT_TRUE(!pib::ParseSpaceCalibratorConfigJson(sc_huge_t, bad_cal));

    // 5. Auto-selection priority: SpaceSync > SpaceCalibrator; per-tracker fallback works across tools
    const std::string ss_a = R"([{
      "tracker_serial": "LHR-SS-A", "hmd_serial": "HMD-A", "validProfile": true,
      "hmdScale": 1.01, "rel_qw": 1, "rel_qx": 0, "rel_qy": 0, "rel_qz": 0,
      "rel_tx": 0.01, "rel_ty": -0.08, "rel_tz": 0.02
    }])";
    pib::MountCalibration selected;
    EXPECT_TRUE(pib::SelectAutoMountCalibration(ss_a, sc_std, selected));
    EXPECT_TRUE(selected.valid && selected.source == pib::MountCalibrationSource::SpaceSync &&
                selected.head_tracker_serial == "LHR-SS-A");
    // Explicit preferred tracker present only in SpaceCalibrator falls back cleanly to SpaceCalibrator
    EXPECT_TRUE(pib::SelectAutoMountCalibration(ss_a, sc_std, selected, "LHR-SC-HEAD-1"));
    EXPECT_TRUE(selected.valid && selected.source == pib::MountCalibrationSource::SpaceCalibrator &&
                selected.head_tracker_serial == "LHR-SC-HEAD-1");
    // SpaceSync absent + SpaceCalibrator uncalibrated surfaces diagnostic flag
    EXPECT_TRUE(!pib::SelectAutoMountCalibration("", sc_uncal, selected));
    EXPECT_TRUE(!selected.valid && selected.spacecal_uncalibrated_detected);
    // SpaceSync absent + SpaceCalibrator valid selects SpaceCalibrator
    EXPECT_TRUE(pib::SelectAutoMountCalibration("", sc_std, selected));
    EXPECT_TRUE(selected.valid && selected.source == pib::MountCalibrationSource::SpaceCalibrator);

    // 6. SpaceSync profile without saved rel_q*/rel_t* must NOT mask a valid SpaceCalibrator profile!
    const std::string ss_missing_rel = R"([{
      "tracker_serial": "LHR-SC-HEAD-1", "hmd_serial": "HMD-A", "validProfile": true, "hmdScale": 1.01
    }])";
    EXPECT_TRUE(!pib::ParseSpaceSyncConfigJson(ss_missing_rel, bad_cal));
    EXPECT_TRUE(pib::SelectAutoMountCalibration(ss_missing_rel, sc_std, selected));
    EXPECT_TRUE(selected.valid && selected.source == pib::MountCalibrationSource::SpaceCalibrator &&
                selected.head_tracker_serial == "LHR-SC-HEAD-1");

    // 7. SpaceSync active element [0] rule + legacy absent validProfile + malformed entry skip + invalid scale rejection:
    // Auto mode follows upstream SpaceSync element [0] only so an inactive [1] never masks SpaceCalibrator!
    const std::string ss_inactive_zero_with_second = R"([
      {"tracker_serial": "LHR-BAD", "validProfile": "not-a-bool", "rel_qw": 1, "rel_qx": 0, "rel_qy": 0, "rel_qz": 0, "rel_tx": 0, "rel_ty": 0, "rel_tz": 0},
      {"tracker_serial": "LHR-LEGACY", "hmd_serial": "HMD-L", "rel_qw": 1, "rel_qx": 0, "rel_qy": 0, "rel_qz": 0, "rel_tx": 0.01, "rel_ty": -0.05, "rel_tz": 0.02}
    ])";
    EXPECT_TRUE(!pib::ParseSpaceSyncConfigJson(ss_inactive_zero_with_second, bad_cal));
    EXPECT_TRUE(pib::SelectAutoMountCalibration(ss_inactive_zero_with_second, sc_std, selected));
    EXPECT_TRUE(selected.valid && selected.source == pib::MountCalibrationSource::SpaceCalibrator);
    // Explicit preferred serial still skips malformed [0] and finds legacy [1]
    EXPECT_TRUE(pib::ParseSpaceSyncConfigJson(ss_inactive_zero_with_second, selected, "LHR-LEGACY"));
    EXPECT_TRUE(selected.valid && selected.head_tracker_serial == "LHR-LEGACY");
    // Legacy single profile / active [0] without validProfile succeeds
    const std::string ss_legacy_zero = R"([
      {"tracker_serial": "LHR-LEGACY-0", "hmd_serial": "HMD-L", "rel_qw": 1, "rel_qx": 0, "rel_qy": 0, "rel_qz": 0, "rel_tx": 0.01, "rel_ty": -0.05, "rel_tz": 0.02}
    ])";
    EXPECT_TRUE(pib::ParseSpaceSyncConfigJson(ss_legacy_zero, selected) && selected.head_tracker_serial == "LHR-LEGACY-0");
    // Out-of-range hmdScale in SpaceSync must be rejected (never silently coerced to 1.0)
    const std::string ss_bad_scale = R"([
      {"tracker_serial": "LHR-SC", "hmd_serial": "HMD-L", "validProfile": true, "hmdScale": 2.5,
       "rel_qw": 1, "rel_qx": 0, "rel_qy": 0, "rel_qz": 0, "rel_tx": 0.01, "rel_ty": -0.05, "rel_tz": 0.02}
    ])";
    EXPECT_TRUE(!pib::ParseSpaceSyncConfigJson(ss_bad_scale, bad_cal));

    // 8. SpaceCalibrator safety filters: reject controller-to-tracker, empty models in auto mode, empty HMD serial,
    // conflicting system, unsupported scale, bdunderscore format without relative_pos_calibrated, inactive [1], and missing transform
    const std::string sc_omitted_models = R"([{
      "reference_device": { "tracking_system": "oculus", "serial": "HMD-OR-CTRL" },
      "target_device": { "tracking_system": "lighthouse", "serial": "LHR-AMBIG" },
      "relative_pos_calibrated": true,
      "relative_transform": { "x": 0.01, "y": 0.02, "z": 0.03, "roll": 0, "yaw": 0, "pitch": 0 }
    }])";
    EXPECT_TRUE(!pib::ParseSpaceCalibratorConfigJson(sc_omitted_models, bad_cal, {}, &uncal) && !uncal);

    const std::string sc_unknown_model = R"([{
      "reference_device": { "tracking_system": "oculus", "model": "Unknown", "serial": "DEV-UNK" },
      "target_device": { "tracking_system": "lighthouse", "model": "VIVE Tracker 3.0", "serial": "LHR-UNK" },
      "relative_pos_calibrated": true,
      "relative_transform": { "x": 0.01, "y": 0.02, "z": 0.03, "roll": 0, "yaw": 0, "pitch": 0 }
    }])";
    EXPECT_TRUE(!pib::ParseSpaceCalibratorConfigJson(sc_unknown_model, bad_cal, {}, &uncal) && !uncal);
    EXPECT_TRUE(!pib::ParseSpaceCalibratorConfigJson(sc_unknown_model, bad_cal, "LHR-UNK", &uncal) && !uncal);

    const std::string sc_bad_scale = R"([{
      "reference_device": { "tracking_system": "oculus", "model": "PICO 4 Pro", "serial": "HMD-1" },
      "target_device": { "tracking_system": "lighthouse", "model": "VIVE Tracker 3.0", "serial": "LHR-TRK" },
      "scale": 2.1,
      "relative_pos_calibrated": true,
      "relative_transform": { "x": 0.01, "y": 0.02, "z": 0.03, "roll": 0, "yaw": 0, "pitch": 0 }
    }])";
    EXPECT_TRUE(!pib::ParseSpaceCalibratorConfigJson(sc_bad_scale, bad_cal, {}, &uncal) && !uncal);

    const std::string sc_bdunderscore_legacy = R"([{
      "reference_device": { "tracking_system": "oculus", "model": "PICO 4 Pro", "serial": "HMD-1" },
      "target_device": { "tracking_system": "lighthouse", "model": "VIVE Tracker 3.0", "serial": "LHR-BD" },
      "scale": 1.0
    }])";
    EXPECT_TRUE(!pib::ParseSpaceCalibratorConfigJson(sc_bdunderscore_legacy, bad_cal, {}, &uncal) && !uncal);
    const std::string sc_controller_pair = R"([{
      "reference_device": { "tracking_system": "oculus", "model": "Quest Touch Controller", "serial": "CTRL-1" },
      "target_device": { "tracking_system": "lighthouse", "model": "VIVE Tracker 3.0", "serial": "LHR-TRK" },
      "relative_pos_calibrated": true,
      "relative_transform": { "x": 0.01, "y": 0.02, "z": 0.03, "roll": 0, "yaw": 0, "pitch": 0 }
    }])";
    EXPECT_TRUE(!pib::ParseSpaceCalibratorConfigJson(sc_controller_pair, bad_cal, {}, &uncal) && !uncal);

    const std::string sc_knuckles_target = R"([{
      "reference_device": { "tracking_system": "oculus", "model": "PICO 4 Pro", "serial": "HMD-1" },
      "target_device": { "tracking_system": "lighthouse", "model": "Knuckles Right", "serial": "LHR-KNU" },
      "relative_pos_calibrated": true,
      "relative_transform": { "x": 0.01, "y": 0.02, "z": 0.03, "roll": 0, "yaw": 0, "pitch": 0 }
    }])";
    EXPECT_TRUE(!pib::ParseSpaceCalibratorConfigJson(sc_knuckles_target, bad_cal, {}, &uncal) && !uncal);

    const std::string sc_empty_hmd_serial = R"([{
      "reference_device": { "tracking_system": "oculus", "model": "PICO 4 Pro", "serial": "" },
      "target_device": { "tracking_system": "lighthouse", "model": "VIVE Tracker", "serial": "LHR-TRK" },
      "relative_pos_calibrated": true,
      "relative_transform": { "x": 0.01, "y": 0.02, "z": 0.03, "roll": 0, "yaw": 0, "pitch": 0 }
    }])";
    EXPECT_TRUE(!pib::ParseSpaceCalibratorConfigJson(sc_empty_hmd_serial, bad_cal, {}, &uncal));

    const std::string sc_conflict_sys = R"([{
      "reference_tracking_system": "pico",
      "reference_device": { "tracking_system": "oculus", "model": "HMD", "serial": "HMD-1" },
      "target_tracking_system": "lighthouse",
      "target_device": { "tracking_system": "lighthouse", "model": "VIVE Tracker", "serial": "LHR-TRK" },
      "relative_pos_calibrated": true,
      "relative_transform": { "x": 0.01, "y": 0.02, "z": 0.03, "roll": 0, "yaw": 0, "pitch": 0 }
    }])";
    EXPECT_TRUE(!pib::ParseSpaceCalibratorConfigJson(sc_conflict_sys, bad_cal, {}, &uncal));

    const std::string sc_active_zero_only = R"([
      {
        "reference_device": { "tracking_system": "oculus", "model": "HMD", "serial": "HMD-1" },
        "target_device": { "tracking_system": "lighthouse", "model": "VIVE Tracker", "serial": "LHR-INACTIVE-0" },
        "relative_pos_calibrated": false
      },
      {
        "reference_device": { "tracking_system": "oculus", "model": "HMD", "serial": "HMD-1" },
        "target_device": { "tracking_system": "lighthouse", "model": "VIVE Tracker", "serial": "LHR-SECOND-1" },
        "relative_pos_calibrated": true,
        "relative_transform": { "x": 0.01, "y": 0.02, "z": 0.03, "roll": 0, "yaw": 0, "pitch": 0 }
      }
    ])";
    // Default (no preferred serial) follows upstream v1.5.1 active element [0] only
    EXPECT_TRUE(!pib::ParseSpaceCalibratorConfigJson(sc_active_zero_only, bad_cal, {}, &uncal) && uncal);
    // Explicit preferred serial can still match element [1]
    EXPECT_TRUE(pib::ParseSpaceCalibratorConfigJson(sc_active_zero_only, selected, "LHR-SECOND-1") &&
                selected.head_tracker_serial == "LHR-SECOND-1");

    const std::string sc_missing_transform = R"([{
      "reference_device": { "tracking_system": "oculus", "model": "HMD", "serial": "HMD-1" },
      "target_device": { "tracking_system": "lighthouse", "model": "VIVE Tracker", "serial": "LHR-NO-XFORM" },
      "relative_pos_calibrated": true
    }])";
    EXPECT_TRUE(!pib::ParseSpaceCalibratorConfigJson(sc_missing_transform, bad_cal, {}, &uncal) && !uncal);

    // 9. Manual override validation: reject zero/overflow quaternion & huge translation; accept valid identity and roundtrip
    pib::BridgeConfig manual_cfg;
    std::string cfg_err;
    EXPECT_TRUE(!pib::LoadBridgeConfigFromJson(
        R"({"mount":{"override_spacesync":true,"rel_qw":0,"rel_qx":0,"rel_qy":0,"rel_qz":0}})", manual_cfg, &cfg_err));
    EXPECT_TRUE(!pib::LoadBridgeConfigFromJson(
        R"({"mount":{"override_spacesync":true,"rel_qw":1e200,"rel_qx":0,"rel_qy":0,"rel_qz":0}})", manual_cfg, &cfg_err));
    EXPECT_TRUE(!pib::LoadBridgeConfigFromJson(
        R"({"mount":{"override_spacesync":true,"rel_tx":5.0,"rel_ty":0,"rel_tz":0}})", manual_cfg, &cfg_err));
    EXPECT_TRUE(!pib::LoadBridgeConfigFromJson(
        R"({"mount":{"override_spacesync":true,"hmd_scale":3.0}})", manual_cfg, &cfg_err));
    EXPECT_TRUE(!pib::LoadBridgeConfigFromJson(
        R"({"mount":{"override_spacesync":"yes"}})", manual_cfg, &cfg_err));

    const std::string manual_json = R"({
      "head_tracker_serial": "LHR-MANUAL",
      "mount": {
        "override_spacesync": true,
        "hmd_scale": 1.015,
        "rel_qw": 1.0, "rel_qx": 0.0, "rel_qy": 0.0, "rel_qz": 0.0,
        "rel_tx": 0.0, "rel_ty": -0.09, "rel_tz": 0.03
      }
    })";
    EXPECT_TRUE(pib::LoadBridgeConfigFromJson(manual_json, manual_cfg, &cfg_err));
    EXPECT_TRUE(manual_cfg.head_tracker_explicit &&
                manual_cfg.mount.valid &&
                manual_cfg.mount.source == pib::MountCalibrationSource::Manual &&
                !manual_cfg.mount.spacecal_uncalibrated_detected);
    const std::string manual_tmp = (std::filesystem::temp_directory_path() / "pib_manual_mount_roundtrip.json").string();
    EXPECT_TRUE(pib::SaveBridgeConfig(manual_tmp, manual_cfg, &cfg_err));
    pib::BridgeConfig manual_reloaded;
    EXPECT_TRUE(pib::LoadBridgeConfig(manual_tmp, manual_reloaded, &cfg_err));
    EXPECT_TRUE(manual_reloaded.mount.valid && manual_reloaded.mount.source == pib::MountCalibrationSource::Manual &&
                std::abs(manual_reloaded.mount.rel_t.y + 0.09) < 1e-6);
    std::error_code rm_ec;
    std::filesystem::remove(manual_tmp, rm_ec);
}

} // namespace

int main(int argc, char** argv) {
    TestObserverSnapshot();
    TestSuppressionOnlyLease();
    TestSteamVrGameplaySuppression();
#ifdef PIB_TEST_OBSERVER
    TestCaptureStore();
    TestCaptureWrappers();
    TestHandPreference();
#endif
    TestSystemFocusTracker();
    TestOpenVrPose();
    TestSteamVrHmdCoast();
    TestVirtualTrackingAcquisition();
    TestVirtualActiveInputRestore();
    TestSteamVrTakeover();
    TestCryptoAndProtocol();
    TestConfigParsersAndLiveDiscovery();
    TestSpaceCalibratorMountCompat();
    TestFollowSlamAligner();
    TestTrackerHistoryAndTimedAlignment();
    TestBlePackets();
    TestBleDiscoveryAfterCacheMiss();
    TestPowerManagerLifecycle();
    TestNoPoseSleepAndSync();
    TestBaseStationSleepSyncTargets();
    TestControllerPowerActivityAndIdle();
    TestPrewearWakeAndSleep();
    TestBidirectionalControllerArbitration();
    TestArbitrationPrewakeAndAlignment();
    TestKnucklesHandContactAndMotion();
    TestKnucklesHandTrackingArbitration();
    TestPerHandSwitchTimers();
    TestHandTrackingPowerGrace();
    TestVirtualPhysicalHandoff();
    TestHeadsetVirtualStateAndAbi();
    TestDirectPosePassthrough();
    TestLiveInputExtension();
    TestSharedHomeAndMenuRouting();
    TestControllerShmEncoderAndRingBuffer();
    TestIndexToPicoMappingAndConfigRoundTrip();
    TestOpenHousePosePassthrough();
    TestIndexSystemGestures();
    TestIndexPressureHysteresis();
    TestUdpLoopbackEndToEnd();
    TestBatteryPackingAimOffsetsAndHandoffHardening();
    TestSteamVrProcessViews();
    TestStatusHttpLoopback();
    TestHandTrackingDisabledPreventsPutdown();
    TestVirtualStateHomeOnlyAndSystemUiGating();
    TestPowerManagerChargingAndExternalSync();
    if (argc == 2 && std::strcmp(argv[1], "--expect-steamvr") == 0) {
        // Run with the real vrserver and vrmonitor already active on the test PC.
        const auto st = pib::QuerySteamVrProcesses();
        std::cout << "[INFO] Live SteamVR discovery: " << st.vrserver << "/" << st.launcher << "\n";
        EXPECT_TRUE(st.vrserver && st.launcher);
    }

    std::cout << "\n=== PicoIndexBridge PC & Protocol Test Suite ===\n"
              << "Passed: " << g_pass << ", Failed: " << g_fail << std::endl;
    return g_fail == 0 ? 0 : 1;
}
