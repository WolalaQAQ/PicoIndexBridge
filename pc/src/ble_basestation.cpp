#include "pib/ble_basestation.hpp"

#include <atomic>
#include <chrono>
#include <cstring>
#include <future>
#include <sstream>
#include <thread>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <winrt/base.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Devices.Bluetooth.h>
#include <winrt/Windows.Devices.Bluetooth.Advertisement.h>
#include <winrt/Windows.Devices.Bluetooth.GenericAttributeProfile.h>
#include <winrt/Windows.Storage.Streams.h>
#endif

namespace pib {

std::array<uint8_t, 20> BuildHtcV1PowerPacket(BaseStationPowerCommand cmd, uint32_t station_id) {
    // Verified HTC Vive Base Station 1.0 GATT command (service 0xCB00, char 0xCB01):
    //   [0]    = 0x12 (command magic)
    //   [1]    = 0x00 (wake/on) or 0x02 (sleep)
    //   [2..3] = big-endian u16 timeout (0x0000 for indefinite wake, 0x0001 for sleep)
    //   [4..7] = little-endian u32 pair ID (or 0xFFFFFFFF for wake-any)
    //   [8..19]= zero padding
    std::array<uint8_t, 20> pkt{};
    pkt[0] = 0x12;
    uint16_t timeout_be = 0;
    if (cmd == BaseStationPowerCommand::Wake) {
        pkt[1] = 0x00;
        timeout_be = 0x0000;
        if (station_id == 0) station_id = 0xFFFFFFFFu;
    } else {
        pkt[1] = 0x02;
        timeout_be = 0x0001;
    }
    pkt[2] = static_cast<uint8_t>((timeout_be >> 8) & 0xFFu);
    pkt[3] = static_cast<uint8_t>(timeout_be & 0xFFu);
    pkt[4] = static_cast<uint8_t>(station_id & 0xFFu);
    pkt[5] = static_cast<uint8_t>((station_id >> 8) & 0xFFu);
    pkt[6] = static_cast<uint8_t>((station_id >> 16) & 0xFFu);
    pkt[7] = static_cast<uint8_t>((station_id >> 24) & 0xFFu);
    return pkt;
}

uint8_t BuildValveV2PowerByte(BaseStationPowerCommand cmd) {
    switch (cmd) {
        case BaseStationPowerCommand::Wake:    return 0x01;
        case BaseStationPowerCommand::Standby: return 0x02;
        case BaseStationPowerCommand::Sleep:
        default:                               return 0x00;
    }
}

ObservedBaseStationPower DecodeValveV2PowerByte(uint8_t value) {
    switch (value) {
        case 0x00:
        case 0x02:
            return ObservedBaseStationPower::Asleep;
        case 0x01:
        case 0x08:
        case 0x09:
        case 0x0B:
            return ObservedBaseStationPower::Awake;
        default:
            return ObservedBaseStationPower::Unknown;
    }
}

int IBaseStationBleController::SendCommandAll(const std::vector<BaseStationConfig>& stations,
                                              BaseStationPowerCommand cmd,
                                              std::vector<std::string>* logs) {
    int ok_count = 0;
    for (const auto& bs : stations) {
        if (!bs.managed) continue;
        std::string err;
        bool ok = SendCommand(bs, cmd, &err);
        if (ok) {
            ++ok_count;
            if (logs) logs->push_back("BLE OK: " + SanitizeBleLogToken(bs.name) + " (" + SanitizeBleLogToken(bs.mac) + ")");
        } else if (logs) {
            logs->push_back("BLE FAIL: " + SanitizeBleLogToken(bs.name) + " (" + SanitizeBleLogToken(bs.mac) + "): " + SanitizeBleLogToken(err));
        }
    }
    return ok_count;
}

#ifdef _WIN32
namespace {

using namespace winrt::Windows::Devices::Bluetooth;
using namespace winrt::Windows::Devices::Bluetooth::Advertisement;
using namespace winrt::Windows::Devices::Bluetooth::GenericAttributeProfile;
using namespace winrt::Windows::Storage::Streams;

// 0000cb00-0000-1000-8000-00805f9b34fb
constexpr winrt::guid kHtcV1ServiceUuid{0x0000cb00, 0x0000, 0x1000, {0x80, 0x00, 0x00, 0x80, 0x5f, 0x9b, 0x34, 0xfb}};
constexpr winrt::guid kHtcV1PowerCharUuid{0x0000cb01, 0x0000, 0x1000, {0x80, 0x00, 0x00, 0x80, 0x5f, 0x9b, 0x34, 0xfb}};

// 00001523-1212-efde-1523-785feabcd124 / 00001525-...
constexpr winrt::guid kValveV2ServiceUuid{0x00001523, 0x1212, 0xefde, {0x15, 0x23, 0x78, 0x5f, 0xea, 0xbc, 0xd1, 0x24}};
constexpr winrt::guid kValveV2PowerCharUuid{0x00001525, 0x1212, 0xefde, {0x15, 0x23, 0x78, 0x5f, 0xea, 0xbc, 0xd1, 0x24}};

std::optional<BluetoothAddressType> ScanForAddress(uint64_t mac) {
    struct Match {
        std::atomic<bool> received{false};
        std::promise<BluetoothAddressType> type;
    };
    auto match = std::make_shared<Match>();
    auto type = match->type.get_future();
    BluetoothLEAdvertisementWatcher watcher;
    watcher.ScanningMode(BluetoothLEScanningMode::Active);
    auto revoker = watcher.Received(winrt::auto_revoke, [match, mac](auto const&, auto const& event) {
        if (event.BluetoothAddress() == mac && !match->received.exchange(true)) {
            match->type.set_value(event.BluetoothAddressType());
        }
    });
    watcher.Start();
    const bool found = type.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
    watcher.Stop();
    if (!found) return std::nullopt;
    return type.get();
}

class WinRtBleController final : public IBaseStationBleController {
public:
    WinRtBleController() {
        try {
            winrt::init_apartment(winrt::apartment_type::multi_threaded);
        } catch (...) {
            // Apartment may already be initialized on this thread.
        }
    }

    bool SendCommand(const BaseStationConfig& bs,
                     BaseStationPowerCommand cmd,
                     std::string* err) override {
        uint64_t mac_addr = 0;
        if (!ParseBluetoothMac(bs.mac, mac_addr)) {
            if (err) *err = "invalid Bluetooth MAC: " + bs.mac;
            return false;
        }
        if (bs.version == BaseStationVersion::V1_HTC && cmd != BaseStationPowerCommand::Wake && bs.id == 0) {
            if (err) *err = "HTC V1 sleep requires non-zero id_hex";
            return false;
        }
        try {
            bool discovered = false;
            auto dev = detail::OpenBleDevice(
                [&](std::optional<BluetoothAddressType> type) {
                    return type ? BluetoothLEDevice::FromBluetoothAddressAsync(mac_addr, *type).get()
                                : BluetoothLEDevice::FromBluetoothAddressAsync(mac_addr).get();
                },
                [&] {
                    auto type = ScanForAddress(mac_addr);
                    discovered = type.has_value();
                    return type;
                });
            if (!dev) {
                if (err) {
                    *err = !discovered ? "no advertisement received in 5 s"
                                       : "advertisement seen, but Windows could not open the BLE device";
                }
                return false;
            }

            const bool is_v2 = (bs.version == BaseStationVersion::V2_VALVE);
            const winrt::guid svc_uuid = is_v2 ? kValveV2ServiceUuid : kHtcV1ServiceUuid;
            const winrt::guid chr_uuid = is_v2 ? kValveV2PowerCharUuid : kHtcV1PowerCharUuid;

            GattCommunicationStatus service_status{};
            auto svc = detail::DiscoverBleService([&] {
                auto res = dev.GetGattServicesForUuidAsync(svc_uuid, BluetoothCacheMode::Uncached).get();
                service_status = res.Status();
                if (service_status == GattCommunicationStatus::Success && res.Services().Size() != 0) {
                    return res.Services().GetAt(0);
                }
                return GattDeviceService{nullptr};
            }, [] { std::this_thread::sleep_for(std::chrono::milliseconds(500)); });
            if (!svc) {
                dev.Close();
                if (err) {
                    *err = "GATT power service not found after 3 attempts (status="
                         + std::to_string(static_cast<int>(service_status)) + ")";
                }
                return false;
            }
            auto chr_res = svc.GetCharacteristicsForUuidAsync(chr_uuid, BluetoothCacheMode::Uncached).get();
            if (chr_res.Status() != GattCommunicationStatus::Success || chr_res.Characteristics().Size() == 0) {
                svc.Close();
                dev.Close();
                if (err) *err = "GATT power characteristic not found";
                return false;
            }
            auto chr = chr_res.Characteristics().GetAt(0);

            DataWriter writer;
            if (is_v2) {
                writer.WriteByte(BuildValveV2PowerByte(cmd));
            } else {
                auto pkt = BuildHtcV1PowerPacket(cmd, bs.id);
                writer.WriteBytes(winrt::array_view<const uint8_t>(pkt.data(), pkt.data() + pkt.size()));
            }
            IBuffer buf = writer.DetachBuffer();

            GattCommunicationStatus st = chr.WriteValueAsync(buf, GattWriteOption::WriteWithoutResponse).get();
            if (st != GattCommunicationStatus::Success) {
                st = chr.WriteValueAsync(buf, GattWriteOption::WriteWithResponse).get();
            }

            svc.Close();
            dev.Close();

            if (st != GattCommunicationStatus::Success) {
                if (err) *err = "GATT write failed (status=" + std::to_string(static_cast<int>(st)) + ")";
                return false;
            }
            return true;
        } catch (const winrt::hresult_error& e) {
            if (err) {
                std::ostringstream oss;
                oss << "WinRT HRESULT 0x" << std::hex << static_cast<uint32_t>(e.code().value);
                *err = oss.str();
            }
            return false;
        } catch (const std::exception& e) {
            if (err) *err = e.what();
            return false;
        }
    }

    ObservedBaseStationPower QueryPowerState(const BaseStationConfig& bs,
                                             std::string* err) override {
        // HTC Base Station 1.0 (0xCB01) is write-only; never probe GATT on V1.
        if (bs.version != BaseStationVersion::V2_VALVE) {
            return ObservedBaseStationPower::Unknown;
        }
        uint64_t mac_addr = 0;
        if (!ParseBluetoothMac(bs.mac, mac_addr)) {
            if (err) *err = "invalid Bluetooth MAC: " + bs.mac;
            return ObservedBaseStationPower::Unknown;
        }
        try {
            auto dev = detail::OpenBleDevice(
                [&](std::optional<BluetoothAddressType> type) {
                    return type ? BluetoothLEDevice::FromBluetoothAddressAsync(mac_addr, *type).get()
                                : BluetoothLEDevice::FromBluetoothAddressAsync(mac_addr).get();
                },
                [&] { return ScanForAddress(mac_addr); });
            if (!dev) {
                if (err) *err = "BLE device unavailable";
                return ObservedBaseStationPower::Unknown;
            }
            auto svc = detail::DiscoverBleService([&] {
                auto res = dev.GetGattServicesForUuidAsync(kValveV2ServiceUuid, BluetoothCacheMode::Uncached).get();
                if (res.Status() == GattCommunicationStatus::Success && res.Services().Size() != 0) {
                    return res.Services().GetAt(0);
                }
                return GattDeviceService{nullptr};
            }, [] { std::this_thread::sleep_for(std::chrono::milliseconds(300)); });
            if (!svc) {
                dev.Close();
                if (err) *err = "GATT V2 power service not found";
                return ObservedBaseStationPower::Unknown;
            }
            auto chr_res = svc.GetCharacteristicsForUuidAsync(kValveV2PowerCharUuid, BluetoothCacheMode::Uncached).get();
            if (chr_res.Status() != GattCommunicationStatus::Success || chr_res.Characteristics().Size() == 0) {
                svc.Close();
                dev.Close();
                if (err) *err = "GATT V2 power characteristic not found";
                return ObservedBaseStationPower::Unknown;
            }
            auto chr = chr_res.Characteristics().GetAt(0);
            auto read_res = chr.ReadValueAsync(BluetoothCacheMode::Uncached).get();
            ObservedBaseStationPower state = ObservedBaseStationPower::Unknown;
            if (read_res.Status() == GattCommunicationStatus::Success && read_res.Value() && read_res.Value().Length() >= 1) {
                auto reader = DataReader::FromBuffer(read_res.Value());
                state = DecodeValveV2PowerByte(reader.ReadByte());
            } else if (err) {
                *err = "GATT V2 read failed (status=" + std::to_string(static_cast<int>(read_res.Status())) + ")";
            }
            svc.Close();
            dev.Close();
            return state;
        } catch (const winrt::hresult_error& e) {
            if (err) {
                std::ostringstream oss;
                oss << "WinRT HRESULT 0x" << std::hex << static_cast<uint32_t>(e.code().value);
                *err = oss.str();
            }
            return ObservedBaseStationPower::Unknown;
        } catch (const std::exception& e) {
            if (err) *err = e.what();
            return ObservedBaseStationPower::Unknown;
        }
    }
};

} // namespace

std::unique_ptr<IBaseStationBleController> CreateWinRtBleController() {
    return std::make_unique<WinRtBleController>();
}
#else
std::unique_ptr<IBaseStationBleController> CreateWinRtBleController() {
    return nullptr;
}
#endif

} // namespace pib
