#pragma once
// Native Windows WinRT BLE controller for HTC Base Station 1.0 and Valve Base Station 2.0.
// Supports mockable transport injection for offline unit tests.

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>
#include "pib/config.hpp"

namespace pib {

enum class BaseStationPowerCommand { Wake, Sleep, Standby };
enum class ObservedBaseStationPower { Unknown, Asleep, Awake };

// Pure packet builders (verified against HTC BS 1.0 0xCB00/0xCB01 & LH 2.0 0x1523/0x1525 specs)
std::array<uint8_t, 20> BuildHtcV1PowerPacket(BaseStationPowerCommand cmd, uint32_t station_id);
uint8_t BuildValveV2PowerByte(BaseStationPowerCommand cmd);
ObservedBaseStationPower DecodeValveV2PowerByte(uint8_t value);

// Flatten CR/LF inside station names or BLE error strings so every BLE log record stays single-line.
inline std::string SanitizeBleLogToken(std::string_view input) {
    std::string out;
    out.reserve(input.size());
    for (char c : input) {
        if (c == '\r' || c == '\n') out.push_back(' ');
        else out.push_back(c);
    }
    return out;
}

namespace detail {

// An unpaired device may be absent from the WinRT cache until an advertisement is received.
template <typename Open, typename Scan>
auto OpenBleDevice(Open open, Scan scan) {
    auto cached = open(std::nullopt);
    if (cached) return cached;
    auto address_type = scan();
    return address_type ? open(address_type) : cached;
}

template <typename Discover, typename Wait>
auto DiscoverBleService(Discover discover, Wait wait) {
    auto service = discover();
    for (int attempt = 1; !service && attempt < 3; ++attempt) {
        wait();
        service = discover();
    }
    return service;
}

} // namespace detail

// Abstract transport so PowerManager and BLE logic are 100% unit-testable without real hardware
class IBaseStationBleController {
public:
    virtual ~IBaseStationBleController() = default;
    virtual bool SendCommand(const BaseStationConfig& bs,
                             BaseStationPowerCommand cmd,
                             std::string* err = nullptr) = 0;
    virtual ObservedBaseStationPower QueryPowerState(const BaseStationConfig& bs,
                                                     std::string* err = nullptr) {
        (void)bs;
        (void)err;
        return ObservedBaseStationPower::Unknown;
    }
    virtual bool ScanNearby(int duration_ms,
                            std::vector<BaseStationConfig>& out,
                            std::string* err = nullptr,
                            const std::atomic<bool>* cancel = nullptr) {
        (void)duration_ms;
        (void)cancel;
        out.clear();
        if (err) *err = "BLE scan unavailable";
        return false;
    }
    virtual int SendCommandAll(const std::vector<BaseStationConfig>& stations,
                               BaseStationPowerCommand cmd,
                               std::vector<std::string>* logs = nullptr);
};

// Native Windows C++/WinRT BLE GATT implementation (Windows 10/11 Bluetooth stack)
std::unique_ptr<IBaseStationBleController> CreateWinRtBleController();

// Full one-shot BLE discovery: scans nearby LHB-* / HTC BS* advertisements + paired BLE devices,
// then enriches HTC 1.0 IDs from OVRLighthouseManager (if installed) and Steam lighthousedb.json.
bool DiscoverBleBaseStations(int duration_ms,
                             const std::string& extra_steam_db_path,
                             const std::string& extra_steam_config_dir,
                             std::vector<BaseStationConfig>& out,
                             std::string* err = nullptr,
                             const std::atomic<bool>* cancel = nullptr);

} // namespace pib
