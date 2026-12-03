#include <winsock2.h>
#include <windows.h>

#include "pib/status_api.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <filesystem>
#include <random>
#include <nlohmann/json.hpp>

namespace pib {
namespace {

using json = nlohmann::json;
using namespace std::chrono_literals;
constexpr size_t kLogLimit = 80;

bool Reply(SOCKET socket, std::string_view status, std::string_view body) {
    const std::string response = "HTTP/1.1 " + std::string(status) +
        "\r\nContent-Type: application/json\r\nCache-Control: no-store\r\nConnection: close\r\nContent-Length: " +
        std::to_string(body.size()) + "\r\n\r\n" + std::string(body);
    const auto deadline = std::chrono::steady_clock::now() + 1s;
    for (size_t pos = 0; pos < response.size();) {
        if (std::chrono::steady_clock::now() >= deadline) return false;
        const int n = send(socket, response.data() + pos, static_cast<int>(response.size() - pos), 0);
        if (n <= 0) return false;
        pos += n;
    }
    return true;
}

const char* StationStateName(BaseStationState state) {
    switch (state) {
        case BaseStationState::Awake: return "awake";
        case BaseStationState::GraceCountdown: return "grace";
        default: return "asleep";
    }
}

bool SameStation(const BaseStationConfig& a, const BaseStationConfig& b) {
    uint64_t mac_a = 0, mac_b = 0;
    if (!a.mac.empty() && !b.mac.empty() && ParseBluetoothMac(a.mac, mac_a) && ParseBluetoothMac(b.mac, mac_b)) {
        return mac_a == mac_b;
    }
    if (a.id != 0 && b.id != 0) return a.id == b.id;
    return !a.name.empty() && a.name == b.name;
}

std::string GenerateInstanceId() {
    std::random_device rd;
    uint32_t words[4]{rd(), rd(), rd(), rd()};
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out(32, '0');
    for (size_t i = 0; i < 4; ++i) {
        for (size_t j = 0; j < 8; ++j) {
            out[i * 8 + j] = kHex[(words[i] >> ((7 - j) * 4)) & 0xFu];
        }
    }
    return out;
}

std::string UrlDecodeUtf8(std::string_view in) {
    auto hex = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    std::string out;
    out.reserve(in.size());
    for (size_t i = 0; i < in.size(); ++i) {
        if (in[i] == '%' && i + 2 < in.size()) {
            const int hi = hex(in[i + 1]);
            const int lo = hex(in[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        }
        out.push_back(in[i]);
    }
    return out;
}

std::wstring Utf8ToWide(const std::string& utf8) {
    if (utf8.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), out.data(), n);
    return out;
}

bool SameConfigPath(const std::string& a_utf8, const std::string& b_utf8) {
    if (a_utf8.empty() || b_utf8.empty()) return false;
    const std::filesystem::path pa(Utf8ToWide(a_utf8));
    const std::filesystem::path pb(Utf8ToWide(b_utf8));
    std::error_code ec;
    if (std::filesystem::equivalent(pa, pb, ec) && !ec) return true;
    const auto na = pa.lexically_normal().wstring();
    const auto nb = pb.lexically_normal().wstring();
    return !na.empty() && _wcsicmp(na.c_str(), nb.c_str()) == 0;
}

} // namespace

StatusApi::StatusApi(const std::vector<BaseStationConfig>& stations,
                     bool no_ble_override,
                     std::string config_path,
                     bool config_explicit)
    : snapshot_(std::make_shared<Published>()),
      instance_id_(GenerateInstanceId()),
      no_ble_override_(no_ble_override),
      config_path_(std::move(config_path)),
      config_explicit_(config_explicit) {
    for (const auto& station : stations) stations_.push_back({station});
}

StatusApi::~StatusApi() {
    Stop();
}

void StatusApi::Stop() {
    scan_cancel_.store(true, std::memory_order_relaxed);
    if (worker_.joinable()) {
        worker_.request_stop();
        worker_.join();
    }
    {
        std::lock_guard lock(scan_thread_mutex_);
        if (scan_thread_.joinable()) {
            scan_thread_.join();
        }
    }
    if (listener_ != INVALID_SOCKET) {
        closesocket(listener_);
        listener_ = INVALID_SOCKET;
    }
    if (winsock_) {
        WSACleanup();
        winsock_ = false;
    }
}

bool StatusApi::Start(uint16_t port, BleRequest request, std::string& error,
                      ReloadRequest reload_request, BleScanRequest ble_scan_request) {
    const auto fail = [&](const char* op, int code) {
        error = std::string(op) + " failed (Winsock " + std::to_string(code) + ")";
        return false;
    };
    WSADATA data{};
    if (const int rc = WSAStartup(MAKEWORD(2, 2), &data)) return fail("WSAStartup", rc);
    winsock_ = true;
    listener_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listener_ == INVALID_SOCKET) return fail("socket", WSAGetLastError());
    const BOOL exclusive = TRUE;
    if (setsockopt(listener_, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&exclusive),
                   sizeof(exclusive)) == SOCKET_ERROR) return fail("SO_EXCLUSIVEADDRUSE", WSAGetLastError());
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(port);
    if (bind(listener_, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR)
        return fail("bind", WSAGetLastError());
    if (listen(listener_, SOMAXCONN) == SOCKET_ERROR) return fail("listen", WSAGetLastError());
    int addr_size = sizeof(addr);
    if (getsockname(listener_, reinterpret_cast<sockaddr*>(&addr), &addr_size) == SOCKET_ERROR)
        return fail("getsockname", WSAGetLastError());
    port_ = ntohs(addr.sin_port);
    ble_request_ = std::move(request);
    reload_request_ = std::move(reload_request);
    ble_scan_request_ = std::move(ble_scan_request);
    scan_cancel_.store(false, std::memory_order_relaxed);
    worker_ = std::jthread([this](std::stop_token stop) { Run(stop); });
    return true;
}

void StatusApi::Append(LogRing& ring, std::string line) {
    if (ring.size() == kLogLimit) ring.pop_front();
    ring.push_back({std::chrono::steady_clock::now(), std::move(line)});
}

void StatusApi::MainLog(std::string line) {
    Append(main_logs_, std::move(line));
    main_logs_dirty_ = true;
}

void StatusApi::Publish(StatusSnapshot snapshot) {
    if (main_logs_dirty_) {
        main_logs_snapshot_ = std::make_shared<LogRing>(main_logs_);
        main_logs_dirty_ = false;
    }
    std::shared_ptr<const Published> next = std::make_shared<Published>(
        Published{std::move(snapshot), main_logs_snapshot_});
    std::unique_lock lock(snapshot_mutex_, std::try_to_lock);
    if (lock) snapshot_.swap(next);
}

void StatusApi::UpdateBaseStations(const std::vector<BaseStationConfig>& stations) {
    std::lock_guard lock(ble_mutex_);
    std::vector<Station> next;
    next.reserve(stations.size());
    for (const auto& cfg : stations) {
        Station entry{cfg};
        for (const auto& prev : stations_) {
            if (SameStation(prev.config, cfg)) {
                entry.awake = prev.awake;
                entry.last_ok = prev.last_ok;
                entry.last_sleep_ok = prev.last_sleep_ok;
                if (entry.config.channel.empty() && !prev.config.channel.empty()) {
                    entry.config.channel = prev.config.channel;
                }
                break;
            }
        }
        next.push_back(std::move(entry));
    }
    stations_ = std::move(next);
}

void StatusApi::BleLog(std::string line) {
    std::lock_guard lock(ble_mutex_);
    Append(ble_logs_, std::move(line));
}

void StatusApi::BleResult(size_t index, BaseStationPowerCommand cmd, bool ok) {
    std::lock_guard lock(ble_mutex_);
    if (index >= stations_.size()) return;
    auto& station = stations_[index];
    station.last_ok = ok;
    if (ok) {
        station.awake = cmd == BaseStationPowerCommand::Wake;
        station.last_sleep_ok = (cmd == BaseStationPowerCommand::Sleep)
            ? std::chrono::steady_clock::now()
            : std::chrono::steady_clock::time_point{};
    }
}

void StatusApi::BleResultByStation(const BaseStationConfig& target, BaseStationPowerCommand cmd, bool ok) {
    std::lock_guard lock(ble_mutex_);
    for (auto& station : stations_) {
        if (!SameStation(station.config, target)) continue;
        station.last_ok = ok;
        if (ok) {
            station.awake = cmd == BaseStationPowerCommand::Wake;
            station.last_sleep_ok = (cmd == BaseStationPowerCommand::Sleep)
                ? std::chrono::steady_clock::now()
                : std::chrono::steady_clock::time_point{};
        }
        return;
    }
}

void StatusApi::BleObserved(size_t index, ObservedBaseStationPower state) {
    if (state == ObservedBaseStationPower::Unknown) return;
    std::lock_guard lock(ble_mutex_);
    if (index >= stations_.size()) return;
    stations_[index].awake = (state == ObservedBaseStationPower::Awake);
}

void StatusApi::BleObservedByStation(const BaseStationConfig& target, ObservedBaseStationPower state) {
    if (state == ObservedBaseStationPower::Unknown) return;
    std::lock_guard lock(ble_mutex_);
    for (auto& station : stations_) {
        if (!SameStation(station.config, target)) continue;
        station.awake = (state == ObservedBaseStationPower::Awake);
        return;
    }
}

void StatusApi::SyncOpticalBaseStations(const std::vector<uint32_t>& seen_ids, bool mark_all_asleep) {
    if (seen_ids.empty() && !mark_all_asleep) return;
    std::lock_guard lock(ble_mutex_);
    if (mark_all_asleep) {
        for (auto& station : stations_) {
            if (station.config.managed) station.awake = false;
        }
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    for (auto& station : stations_) {
        if (station.last_sleep_ok != std::chrono::steady_clock::time_point{} &&
            now - station.last_sleep_ok < std::chrono::seconds(15)) {
            continue;
        }
        if (station.config.id != 0 &&
            std::find(seen_ids.begin(), seen_ids.end(), station.config.id) != seen_ids.end()) {
            station.awake = true;
        }
    }
}

void StatusApi::SyncOpticalBaseStationChannels(const std::vector<std::pair<uint32_t, std::string>>& channels) {
    if (channels.empty()) return;
    std::lock_guard lock(ble_mutex_);
    for (auto& station : stations_) {
        uint32_t sid = station.config.id;
        if (sid == 0 && station.config.version == BaseStationVersion::V2_VALVE &&
            station.config.name.size() > 4 &&
            _strnicmp(station.config.name.c_str(), "LHB-", 4) == 0) {
            char* end = nullptr;
            unsigned long v = std::strtoul(station.config.name.c_str() + 4, &end, 16);
            if (end && *end == '\0') sid = static_cast<uint32_t>(v);
        }
        if (sid == 0) continue;
        for (const auto& [obs_id, obs_ch] : channels) {
            if (obs_id == sid && !obs_ch.empty()) {
                station.config.channel = obs_ch;
                break;
            }
        }
    }
}

std::string StatusApi::StatusJson() {
    std::shared_ptr<const Published> snap;
    {
        std::lock_guard lock(snapshot_mutex_);
        snap = snapshot_;
    }
    std::vector<Station> stations;
    LogRing logs;
    {
        std::lock_guard lock(ble_mutex_);
        stations = stations_;
        logs = ble_logs_;
    }
    if (snap->logs) logs.insert(logs.end(), snap->logs->begin(), snap->logs->end());
    std::stable_sort(logs.begin(), logs.end(), [](const auto& a, const auto& b) { return a.when < b.when; });
    auto lines = json::array();
    for (auto it = logs.begin() + (logs.size() > kLogLimit ? logs.size() - kLogLimit : 0); it != logs.end(); ++it)
        lines.push_back(it->line);

    auto stations_json = json::array();
    for (const auto& station : stations) {
        char id[9];
        std::snprintf(id, sizeof(id), "%08X", static_cast<unsigned>(station.config.id));
        stations_json.push_back({{"name", station.config.name}, {"mac", station.config.mac}, {"id_hex", id},
                                 {"version", station.config.version == BaseStationVersion::V2_VALVE ? 2 : 1},
                                 {"channel", station.config.channel},
                                 {"managed", station.config.managed}, {"awake", station.awake},
                                 {"last_ok", station.last_ok.has_value() ? json(*station.last_ok) : json(nullptr)}});
    }
    const auto& s = snap->data;
    auto devices_json = json::array();
    for (const auto& d : s.devices) {
        devices_json.push_back({{"role", d.role}, {"serial", d.serial}, {"connected", d.connected},
                                {"tracking", d.tracking}, {"battery_pct", d.battery_pct}, {"charging", d.charging}});
    }
    return json{
        {"service", "pico_index_bridge"},
        {"pid", s.pid}, {"instance_id", instance_id_}, {"no_ble", no_ble_override_},
        {"config_path", config_path_}, {"config_explicit", config_explicit_},
        {"uptime_sec", s.uptime_sec}, {"loop_hz", s.loop_hz}, {"tx_hz", s.tx_hz},
        {"steamvr_running", s.steamvr.any()}, {"vrserver_running", s.steamvr.vrserver},
        {"vrmonitor_running", s.steamvr.vrmonitor}, {"lh_active", s.lh_active},
        {"openvr_active", s.openvr_active}, {"observer_active", s.observer_active},
        {"hand_suppressed", s.hand_suppressed}, {"focus_state", s.focus_state}, {"steamvr_takeover", s.steamvr_takeover},
        {"hmd_reachable", s.hmd_reachable}, {"hmd_6dof", s.hmd_6dof}, {"headset_ip", s.headset_ip},
        {"virtual_active", s.virtual_active}, {"active_mask", s.active_mask}, {"phys_pico_mask", s.phys_pico_mask},
        {"active_source", ControllerSourceName(s.active_source)},
        {"align", {{"locked", s.align_locked}, {"pos_err_mm", s.pos_err_mm}, {"rot_err_deg", s.rot_err_deg},
                   {"hmd_scale", s.hmd_scale}, {"mount_valid", s.mount_valid},
                   {"mount_source", s.mount_source}, {"mount_spacecal_uncalibrated", s.mount_spacecal_uncalibrated},
                   {"pair_mode", s.pair_mode},
                   {"pair_dt_ms", s.pair_dt_ms}, {"reject_count", s.reject_count}, {"relocal_count", s.relocal_count}}},
        {"power", {{"bs_state", StationStateName(s.bs_state)}, {"bs_state_code", static_cast<int>(s.bs_state)},
                   {"no_pose_sec", s.no_pose_sec}, {"no_pose_grace_sec", s.no_pose_grace_sec},
                   {"bs_grace_remaining_sec", s.bs_grace_remaining_sec}, {"bs_sleep_grace_sec", s.bs_sleep_grace_sec},
                   {"last_reason", s.last_reason}}},
        {"base_stations", std::move(stations_json)}, {"devices", std::move(devices_json)}, {"logs", std::move(lines)}
    }.dump(-1, ' ', false, json::error_handler_t::replace);
}

void StatusApi::Run(std::stop_token stop) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    while (!stop.stop_requested()) {
        fd_set ready;
        FD_ZERO(&ready);
        FD_SET(listener_, &ready);
        timeval wait{0, 100'000};
        const int n = select(0, &ready, nullptr, nullptr, &wait);
        if (n == SOCKET_ERROR) break;
        if (n == 0) continue;
        const SOCKET client = accept(listener_, nullptr, nullptr);
        if (client == INVALID_SOCKET) continue;
        const DWORD timeout_ms = 250;
        setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout_ms), sizeof(timeout_ms));
        setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&timeout_ms), sizeof(timeout_ms));
        if (!Serve(client)) {
            shutdown(client, SD_SEND);
            closesocket(client);
        }
    }
}

bool StatusApi::Serve(uintptr_t socket) {
    std::array<char, 8192> buf{};
    const auto deadline = std::chrono::steady_clock::now() + 1s;
    std::string_view req;
    size_t headers_end = std::string_view::npos;
    while (req.size() < buf.size() && std::chrono::steady_clock::now() < deadline) {
        const int n = recv(socket, buf.data() + req.size(), static_cast<int>(buf.size() - req.size()), 0);
        if (n <= 0) return false;
        req = {buf.data(), req.size() + n};
        headers_end = req.find("\r\n\r\n");
        if (headers_end != std::string_view::npos) break;
    }
    if (headers_end == std::string_view::npos) return false;
    const size_t line_end = req.find("\r\n");
    auto line = req.substr(0, line_end);
    if (!line.ends_with(" HTTP/1.1") && !line.ends_with(" HTTP/1.0")) {
        Reply(socket, "400 Bad Request", R"({"ok":false})");
        return false;
    }
    line.remove_suffix(9);

    // No DNS rebinding or cross-origin browser control. Native clients omit Origin.
    const std::string host = "127.0.0.1:" + std::to_string(port_);
    const std::string origin = "http://" + host;
    bool host_seen = false;
    bool allowed = true;
    std::string_view expected_config_sha256;
    std::string_view expected_config_path_encoded;
    std::string_view expected_instance_id;
    for (size_t pos = line_end + 2; pos < headers_end;) {
        const size_t end = req.find("\r\n", pos);
        const auto header = req.substr(pos, end - pos);
        const size_t colon = header.find(':');
        if (colon == std::string_view::npos || colon == 0 || header.find_first_of(" \t") < colon) {
            allowed = false;
            break;
        }
        auto value = header.substr(colon + 1);
        while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) value.remove_prefix(1);
        while (!value.empty() && (value.back() == ' ' || value.back() == '\t')) value.remove_suffix(1);
        if (colon == 4 && _strnicmp(header.data(), "Host", 4) == 0) {
            allowed &= !host_seen && value == host;
            host_seen = true;
        } else if (colon == 6 && _strnicmp(header.data(), "Origin", 6) == 0) {
            allowed &= value == origin;
        } else if (colon == 19 && _strnicmp(header.data(), "X-PIB-Config-Sha256", 19) == 0) {
            expected_config_sha256 = value;
        } else if (colon == 17 && _strnicmp(header.data(), "X-PIB-Config-Path", 17) == 0) {
            expected_config_path_encoded = value;
        } else if (colon == 17 && _strnicmp(header.data(), "X-PIB-Instance-Id", 17) == 0) {
            expected_instance_id = value;
        }
        pos = end + 2;
    }
    if (!host_seen || !allowed) {
        Reply(socket, "403 Forbidden", R"({"ok":false})");
    } else if (line == "GET /api/status") {
        Reply(socket, "200 OK", StatusJson());
    } else if (line == "POST /api/shutdown") {
        if (!expected_instance_id.empty() && expected_instance_id != instance_id_) {
            Reply(socket, "409 Conflict", R"({"ok":false,"instance_mismatch":true,"message":"daemon instance id mismatch"})");
        } else {
            Reply(socket, "200 OK", R"({"ok":true})");
            shutdown_requested_.store(true, std::memory_order_relaxed);
        }
    } else if (line.starts_with("POST /api/shutdown/")) {
        const auto target_id = line.substr(sizeof("POST /api/shutdown/") - 1);
        if (target_id.empty() || target_id != instance_id_ ||
            (!expected_instance_id.empty() && expected_instance_id != instance_id_)) {
            Reply(socket, "409 Conflict", R"({"ok":false,"instance_mismatch":true,"message":"daemon instance id mismatch"})");
        } else {
            Reply(socket, "200 OK", R"({"ok":true})");
            shutdown_requested_.store(true, std::memory_order_relaxed);
        }
    } else if (line == "POST /api/ble/wake" || line == "POST /api/ble/sleep") {
        if (!expected_instance_id.empty() && expected_instance_id != instance_id_) {
            Reply(socket, "409 Conflict", R"({"ok":false,"instance_mismatch":true,"message":"daemon instance id mismatch"})");
        } else {
            const auto cmd = line.ends_with("wake") ? BaseStationPowerCommand::Wake : BaseStationPowerCommand::Sleep;
            if (ble_request_ && ble_request_(cmd)) Reply(socket, "200 OK", R"({"ok":true})");
            else Reply(socket, "503 Service Unavailable", R"({"ok":false})");
        }
    } else if (line.starts_with("POST /api/ble/wake/") || line.starts_with("POST /api/ble/sleep/")) {
        const bool is_wake = line.starts_with("POST /api/ble/wake/");
        const auto target_id = line.substr(is_wake ? sizeof("POST /api/ble/wake/") - 1 : sizeof("POST /api/ble/sleep/") - 1);
        if (target_id.empty() || target_id != instance_id_ ||
            (!expected_instance_id.empty() && expected_instance_id != instance_id_)) {
            Reply(socket, "409 Conflict", R"({"ok":false,"instance_mismatch":true,"message":"daemon instance id mismatch"})");
        } else {
            const auto cmd = is_wake ? BaseStationPowerCommand::Wake : BaseStationPowerCommand::Sleep;
            if (ble_request_ && ble_request_(cmd)) Reply(socket, "200 OK", R"({"ok":true})");
            else Reply(socket, "503 Service Unavailable", R"({"ok":false})");
        }
    } else if (line == "POST /api/ble/scan" || line.starts_with("POST /api/ble/scan/")) {
        bool id_ok = true;
        if (line.starts_with("POST /api/ble/scan/")) {
            const auto target_id = line.substr(sizeof("POST /api/ble/scan/") - 1);
            id_ok = !target_id.empty() && target_id == instance_id_;
        }
        if (!id_ok || (!expected_instance_id.empty() && expected_instance_id != instance_id_)) {
            Reply(socket, "409 Conflict", R"({"ok":false,"instance_mismatch":true,"message":"daemon instance id mismatch"})");
        } else if (!ble_scan_request_ || scan_cancel_.load(std::memory_order_relaxed)) {
            Reply(socket, "503 Service Unavailable", R"({"ok":false,"error":"BLE scan unsupported"})");
        } else {
            bool expected = false;
            if (!scan_active_.compare_exchange_strong(expected, true)) {
                Reply(socket, "409 Conflict", R"({"ok":false,"error":"A Bluetooth scan is already in progress"})");
                return false;
            }
            // Run BLE discovery off the HTTP accept loop so /api/status and /api/shutdown stay responsive.
            try {
                std::lock_guard lock(scan_thread_mutex_);
                if (scan_thread_.joinable()) scan_thread_.join();
                scan_thread_ = std::thread([this, socket]() {
                    struct Cleanup {
                        std::atomic<bool>& active;
                        SOCKET s;
                        ~Cleanup() {
                            shutdown(s, SD_SEND);
                            closesocket(s);
                            active.store(false, std::memory_order_release);
                        }
                    } cleanup{scan_active_, static_cast<SOCKET>(socket)};
                    try {
                        std::vector<BaseStationConfig> found;
                        std::string scan_err;
                        if (ble_scan_request_(found, scan_err)) {
                            auto arr = json::array();
                            for (const auto& bs : found) {
                                char id[9];
                                std::snprintf(id, sizeof(id), "%08X", static_cast<unsigned>(bs.id));
                                arr.push_back({
                                    {"name", bs.name},
                                    {"mac", bs.mac},
                                    {"id_hex", id},
                                    {"version", bs.version == BaseStationVersion::V2_VALVE ? 2 : 1},
                                    {"channel", bs.channel},
                                    {"managed", bs.managed}
                                });
                            }
                            Reply(socket, "200 OK", json{{"ok", true}, {"stations", std::move(arr)}}.dump(-1, ' ', false, json::error_handler_t::replace));
                        } else {
                            Reply(socket, "503 Service Unavailable", json{{"ok", false}, {"error", scan_err.empty() ? "BLE scan failed" : scan_err}}.dump(-1, ' ', false, json::error_handler_t::replace));
                        }
                    } catch (const std::exception& e) {
                        Reply(socket, "500 Internal Server Error", json{{"ok", false}, {"error", e.what()}}.dump(-1, ' ', false, json::error_handler_t::replace));
                    } catch (...) {
                        Reply(socket, "500 Internal Server Error", R"({"ok":false,"error":"BLE scan failed"})");
                    }
                });
                return true;
            } catch (...) {
                scan_active_.store(false, std::memory_order_release);
                Reply(socket, "500 Internal Server Error", R"({"ok":false,"error":"failed to start BLE scan worker"})");
                return false;
            }
        }
    } else if (line == "POST /api/reload") {
        if (!reload_request_) {
            Reply(socket, "503 Service Unavailable", R"({"ok":false,"restart_required":false,"error":"reload unsupported"})");
        } else if (!expected_instance_id.empty() && expected_instance_id != instance_id_) {
            Reply(socket, "409 Conflict", R"({"ok":false,"instance_mismatch":true,"message":"daemon instance id mismatch"})");
        } else {
            try {
                ReloadResult res{};
                if (!expected_config_path_encoded.empty() &&
                    !SameConfigPath(UrlDecodeUtf8(expected_config_path_encoded), config_path_)) {
                    res = {false, false, true, false, "daemon is bound to a different config path"};
                } else {
                    res = reload_request_(expected_config_sha256);
                }
                const std::string payload = json{
                    {"ok", res.ok},
                    {"restart_required", res.restart_required},
                    {"config_mismatch", res.config_mismatch},
                    {"indeterminate", res.indeterminate},
                    {"pid", static_cast<uint32_t>(GetCurrentProcessId())},
                    {"instance_id", instance_id_},
                    {"no_ble", no_ble_override_},
                    {"config_path", config_path_},
                    {"config_explicit", config_explicit_},
                    {"message", res.message}
                }.dump(-1, ' ', false, json::error_handler_t::replace);
                if (res.ok) Reply(socket, "200 OK", payload);
                else if (res.config_mismatch) Reply(socket, "412 Precondition Failed", payload);
                else if (res.indeterminate) Reply(socket, "504 Gateway Timeout", payload);
                else if (res.restart_required) Reply(socket, "409 Conflict", payload);
                else Reply(socket, "400 Bad Request", payload);
            } catch (const std::exception& e) {
                const std::string payload = json{
                    {"ok", false}, {"restart_required", false}, {"config_mismatch", false},
                    {"indeterminate", false}, {"message", e.what()}
                }.dump(-1, ' ', false, json::error_handler_t::replace);
                Reply(socket, "500 Internal Server Error", payload);
            } catch (...) {
                Reply(socket, "500 Internal Server Error", R"({"ok":false,"restart_required":false,"message":"reload failed"})");
            }
        }
    } else {
        Reply(socket, "404 Not Found", R"({"ok":false})");
    }
    return false;
}

} // namespace pib
