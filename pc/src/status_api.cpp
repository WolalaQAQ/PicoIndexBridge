#include <winsock2.h>
#include <windows.h>

#include "pib/status_api.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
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

} // namespace

StatusApi::StatusApi(const std::vector<BaseStationConfig>& stations)
    : snapshot_(std::make_shared<Published>()) {
    for (const auto& station : stations) stations_.push_back({station});
}

StatusApi::~StatusApi() {
    Stop();
}

void StatusApi::Stop() {
    if (worker_.joinable()) {
        worker_.request_stop();
        worker_.join();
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

bool StatusApi::Start(uint16_t port, BleRequest request, std::string& error) {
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

void StatusApi::BleLog(std::string line) {
    std::lock_guard lock(ble_mutex_);
    Append(ble_logs_, std::move(line));
}

void StatusApi::BleResult(size_t index, BaseStationPowerCommand cmd, bool ok) {
    std::lock_guard lock(ble_mutex_);
    auto& station = stations_[index];
    station.last_ok = ok;
    if (ok) {
        station.awake = cmd == BaseStationPowerCommand::Wake;
        station.last_sleep_ok = (cmd == BaseStationPowerCommand::Sleep)
            ? std::chrono::steady_clock::now()
            : std::chrono::steady_clock::time_point{};
    }
}

void StatusApi::BleObserved(size_t index, ObservedBaseStationPower state) {
    if (state == ObservedBaseStationPower::Unknown) return;
    std::lock_guard lock(ble_mutex_);
    if (index >= stations_.size()) return;
    stations_[index].awake = (state == ObservedBaseStationPower::Awake);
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
        stations_json.push_back({{"name", station.config.name}, {"id_hex", id}, {"managed", station.config.managed},
                                 {"awake", station.awake},
                                 {"last_ok", station.last_ok.has_value() ? json(*station.last_ok) : json(nullptr)}});
    }
    const auto& s = snap->data;
    auto devices_json = json::array();
    for (const auto& d : s.devices) {
        devices_json.push_back({{"role", d.role}, {"serial", d.serial}, {"connected", d.connected},
                                {"tracking", d.tracking}, {"battery_pct", d.battery_pct}, {"charging", d.charging}});
    }
    return json{
        {"pid", s.pid}, {"uptime_sec", s.uptime_sec}, {"loop_hz", s.loop_hz}, {"tx_hz", s.tx_hz},
        {"steamvr_running", s.steamvr.any()}, {"vrserver_running", s.steamvr.vrserver},
        {"vrmonitor_running", s.steamvr.vrmonitor}, {"lh_active", s.lh_active},
        {"openvr_active", s.openvr_active}, {"observer_active", s.observer_active},
        {"hand_suppressed", s.hand_suppressed}, {"focus_state", s.focus_state}, {"steamvr_takeover", s.steamvr_takeover},
        {"hmd_reachable", s.hmd_reachable}, {"hmd_6dof", s.hmd_6dof}, {"headset_ip", s.headset_ip},
        {"virtual_active", s.virtual_active}, {"active_mask", s.active_mask}, {"phys_pico_mask", s.phys_pico_mask},
        {"active_source", ControllerSourceName(s.active_source)},
        {"align", {{"locked", s.align_locked}, {"pos_err_mm", s.pos_err_mm}, {"rot_err_deg", s.rot_err_deg},
                   {"hmd_scale", s.hmd_scale}, {"mount_valid", s.mount_valid}, {"pair_mode", s.pair_mode},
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
        Serve(client);
        shutdown(client, SD_SEND);
        closesocket(client);
    }
}

void StatusApi::Serve(uintptr_t socket) {
    std::array<char, 8192> buf{};
    const auto deadline = std::chrono::steady_clock::now() + 1s;
    std::string_view req;
    size_t headers_end = std::string_view::npos;
    while (req.size() < buf.size() && std::chrono::steady_clock::now() < deadline) {
        const int n = recv(socket, buf.data() + req.size(), static_cast<int>(buf.size() - req.size()), 0);
        if (n <= 0) return;
        req = {buf.data(), req.size() + n};
        headers_end = req.find("\r\n\r\n");
        if (headers_end != std::string_view::npos) break;
    }
    if (headers_end == std::string_view::npos) return;
    const size_t line_end = req.find("\r\n");
    auto line = req.substr(0, line_end);
    if (!line.ends_with(" HTTP/1.1") && !line.ends_with(" HTTP/1.0")) {
        Reply(socket, "400 Bad Request", R"({"ok":false})");
        return;
    }
    line.remove_suffix(9);

    // No DNS rebinding or cross-origin browser control. Native clients omit Origin.
    const std::string host = "127.0.0.1:" + std::to_string(port_);
    const std::string origin = "http://" + host;
    bool host_seen = false;
    bool allowed = true;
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
        }
        pos = end + 2;
    }
    if (!host_seen || !allowed) {
        Reply(socket, "403 Forbidden", R"({"ok":false})");
    } else if (line == "GET /api/status") {
        Reply(socket, "200 OK", StatusJson());
    } else if (line == "POST /api/shutdown") {
        Reply(socket, "200 OK", R"({"ok":true})");
        shutdown_requested_.store(true, std::memory_order_relaxed);
    } else if (line == "POST /api/ble/wake" || line == "POST /api/ble/sleep") {
        const auto cmd = line.ends_with("wake") ? BaseStationPowerCommand::Wake : BaseStationPowerCommand::Sleep;
        if (ble_request_ && ble_request_(cmd)) Reply(socket, "200 OK", R"({"ok":true})");
        else Reply(socket, "503 Service Unavailable", R"({"ok":false})");
    } else {
        Reply(socket, "404 Not Found", R"({"ok":false})");
    }
}

} // namespace pib
