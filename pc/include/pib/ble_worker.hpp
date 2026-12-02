#pragma once
// Asynchronous BLE base-station worker so 1-3 s WinRT GATT connects never stall the tracking loop.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "pib/ble_basestation.hpp"
#include "pib/config.hpp"
#include "pib/power_manager.hpp"
#include "pib/status_api.hpp"

namespace pib {

inline bool SameBaseStationIdentity(const BaseStationConfig& a, const BaseStationConfig& b) {
    uint64_t mac_a = 0, mac_b = 0;
    if (!a.mac.empty() && !b.mac.empty() && ParseBluetoothMac(a.mac, mac_a) && ParseBluetoothMac(b.mac, mac_b)) {
        return mac_a == mac_b;
    }
    if (a.id != 0 && b.id != 0) return a.id == b.id;
    return !a.name.empty() && a.name == b.name;
}

inline bool BaseStationsListEqual(const std::vector<BaseStationConfig>& a, const std::vector<BaseStationConfig>& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (a[i].name != b[i].name || a[i].mac != b[i].mac || a[i].id != b[i].id ||
            a[i].version != b[i].version || a[i].managed != b[i].managed) {
            return false;
        }
    }
    return true;
}

inline bool ManagedV2StationSetEqual(const std::vector<BaseStationConfig>& a, const std::vector<BaseStationConfig>& b) {
    auto is_v2 = [](const BaseStationConfig& s) {
        return s.managed && s.version == BaseStationVersion::V2_VALVE;
    };
    size_t count_a = 0, count_b = 0;
    for (const auto& s : a) {
        if (!is_v2(s)) continue;
        ++count_a;
        const bool found = std::any_of(b.begin(), b.end(), [&](const auto& o) { return is_v2(o) && SameBaseStationIdentity(s, o); });
        if (!found) return false;
    }
    for (const auto& s : b) {
        if (is_v2(s)) ++count_b;
    }
    return count_a == count_b;
}

class AsyncBleWorker {
public:
    using LogCallback = std::function<void(std::string)>;

    AsyncBleWorker(std::unique_ptr<IBaseStationBleController> ctrl,
                   std::vector<BaseStationConfig> stations,
                   bool auto_ble_enabled,
                   StatusApi& status,
                   LogCallback log_cb = {},
                   bool initial_steamvr_active = false)
        : ctrl_(std::move(ctrl)),
          stations_(std::move(stations)),
          status_(status),
          log_cb_(std::move(log_cb)),
          managed_(std::count_if(stations_.begin(), stations_.end(), [](const auto& s) { return s.managed; })),
          has_v2_(std::any_of(stations_.begin(), stations_.end(),
                              [](const auto& s) { return s.managed && s.version == BaseStationVersion::V2_VALVE; })),
          v2_poll_needed_(has_v2_),
          auto_ble_enabled_(auto_ble_enabled),
          steamvr_active_hint_(initial_steamvr_active) {
        worker_ = std::thread([this]() { Run(); });
    }

    ~AsyncBleWorker() {
        {
            std::lock_guard<std::mutex> lk(mtx_);
            stopping_ = true;
        }
        cv_.notify_all();
        if (worker_.joinable()) worker_.join();
    }

    void Enqueue(BaseStationPowerCommand cmd, std::string_view reason, uint64_t expected_manual_gen) {
        {
            std::lock_guard<std::mutex> lk(mtx_);
            if (!auto_ble_enabled_ || expected_manual_gen != manual_gen_) return;
            const uint64_t gen = ++auto_cmd_gen_;
            latest_full_auto_gen_ = gen;
            deferred_auto_targets_.clear();
            pending_reconcile_wake_targets_.clear();
            pending_reconcile_sleep_targets_.clear();
            pending_ = Request{cmd, reason, false, expected_manual_gen, gen, {}};
        }
        cv_.notify_one();
    }

    bool EnqueueManual(BaseStationPowerCommand cmd) {
        if (!ctrl_) return false;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            if (managed_ == 0) return false;
            const uint64_t gen = ++manual_gen_;
            ++auto_cmd_gen_;
            latest_full_auto_gen_ = auto_cmd_gen_;
            pending_manual_ = Request{cmd, "manual", true, gen, auto_cmd_gen_, {}};
            pending_.reset();
            pending_reconcile_wake_targets_.clear();
            pending_reconcile_sleep_targets_.clear();
            deferred_auto_targets_.clear();
            accepted_manual_cmd_ = cmd;
            manual_sleep_completed_ = false;
        }
        cv_.notify_one();
        return true;
    }

    void UpdateConfig(std::vector<BaseStationConfig> stations,
                      bool auto_ble_enabled,
                      BaseStationState bs_state,
                      bool manual_sleep_hold) {
        // Install updated station rows in StatusApi BEFORE publishing the new config to the worker thread,
        // so a fast BLE command result or v2 observation for a newly added station is never discarded.
        status_.UpdateBaseStations(stations);
        bool notify = false;
        const bool should_wake_now = auto_ble_enabled && !manual_sleep_hold && bs_state == BaseStationState::Awake;
        const bool should_sleep_now = auto_ble_enabled && !manual_sleep_hold && bs_state == BaseStationState::UnknownAsleep;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            const bool was_auto_enabled = auto_ble_enabled_;
            auto_ble_enabled_ = auto_ble_enabled;

            if (was_auto_enabled && !auto_ble_enabled_) {
                // Preserve any queued automatic command with its generation so an older in-flight
                // command cannot overwrite a newer desired state when it unwinds.
                if (pending_) {
                    for (const auto& s : stations_) {
                        if (s.managed) RecordDeferred(s, pending_->cmd, pending_->auto_gen);
                    }
                }
                for (const auto& t : pending_reconcile_wake_targets_) {
                    RecordDeferred(t.station, BaseStationPowerCommand::Wake, t.gen);
                }
                for (const auto& t : pending_reconcile_sleep_targets_) {
                    RecordDeferred(t.station, BaseStationPowerCommand::Sleep, t.gen);
                }
                pending_.reset();
                pending_reconcile_wake_targets_.clear();
                pending_reconcile_sleep_targets_.clear();
            } else if (!auto_ble_enabled_) {
                pending_.reset();
                pending_reconcile_wake_targets_.clear();
                pending_reconcile_sleep_targets_.clear();
            }

            const bool stations_changed = !BaseStationsListEqual(stations_, stations);
            if (stations_changed) {
                const bool v2_set_changed = !ManagedV2StationSetEqual(stations_, stations);
                std::vector<BaseStationConfig> newly_managed;
                for (const auto& s : stations) {
                    if (!s.managed) continue;
                    auto it = std::find_if(stations_.begin(), stations_.end(),
                                           [&](const auto& prev) { return SameBaseStationIdentity(prev, s); });
                    if (it == stations_.end() || !it->managed) {
                        newly_managed.push_back(s);
                    }
                }
                stations_ = std::move(stations);
                managed_ = std::count_if(stations_.begin(), stations_.end(), [](const auto& s) { return s.managed; });
                has_v2_ = std::any_of(stations_.begin(), stations_.end(),
                                      [](const auto& s) { return s.managed && s.version == BaseStationVersion::V2_VALVE; });
                ++stations_gen_;

                PruneGenTargets(pending_reconcile_wake_targets_);
                PruneGenTargets(pending_reconcile_sleep_targets_);
                PruneDeferredTargets();

                if (!newly_managed.empty()) {
                    const uint64_t gen = ++auto_cmd_gen_;
                    for (const auto& s : newly_managed) {
                        if (should_wake_now) {
                            AddUniqueGenTarget(pending_reconcile_wake_targets_, s, gen);
                        } else if (!auto_ble_enabled_ || (!manual_sleep_hold && bs_state == BaseStationState::GraceCountdown)) {
                            // Retain newly managed stations while BLE is disabled OR during GraceCountdown
                            // so returning to Awake wakes them cleanly, while resolving to Sleep discards the wake.
                            RecordDeferred(s, BaseStationPowerCommand::Wake, gen);
                        }
                    }
                }

                if (v2_set_changed) {
                    ++v2_gen_;
                    observed_v2_power_ = ObservedBaseStationPower::Unknown;
                    observed_v2_gen_ = v2_gen_;
                    v2_poll_needed_ = has_v2_;
                }
            }

            if (auto_ble_enabled_ && !deferred_auto_targets_.empty()) {
                ReconcileDeferredLocked(bs_state, manual_sleep_hold);
            }

            if ((auto_ble_enabled_ && (!pending_reconcile_wake_targets_.empty() || !pending_reconcile_sleep_targets_.empty())) ||
                (has_v2_ && v2_poll_needed_)) {
                notify = true;
            }
        }
        if (notify) cv_.notify_one();
    }

    void OnPowerState(BaseStationState bs_state, bool manual_sleep_hold) {
        bool notify = false;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            if (!auto_ble_enabled_ || deferred_auto_targets_.empty()) return;
            ReconcileDeferredLocked(bs_state, manual_sleep_hold);
            notify = !pending_reconcile_wake_targets_.empty() || !pending_reconcile_sleep_targets_.empty();
        }
        if (notify) cv_.notify_one();
    }

    void ConsumeManualEvent(bool& wake, bool& sleep, bool& sleep_completed, uint64_t& manual_gen) {
        std::lock_guard<std::mutex> lk(mtx_);
        manual_gen = manual_gen_;
        wake = accepted_manual_cmd_.has_value() && *accepted_manual_cmd_ == BaseStationPowerCommand::Wake;
        sleep = accepted_manual_cmd_.has_value() && *accepted_manual_cmd_ == BaseStationPowerCommand::Sleep;
        accepted_manual_cmd_.reset();
        sleep_completed = std::exchange(manual_sleep_completed_, false);
    }

    void SetSteamVrActive(bool active) {
        const bool was_active = steamvr_active_hint_.exchange(active, std::memory_order_acq_rel);
        if (was_active != active) {
            steamvr_epoch_.fetch_add(1, std::memory_order_acq_rel);
            if (!active) {
                bool notify = false;
                {
                    std::lock_guard<std::mutex> lk(mtx_);
                    notify = has_v2_ && v2_poll_needed_;
                }
                if (notify) cv_.notify_one();
            }
        }
    }

    ObservedBaseStationPower ConsumeObservedPower() {
        std::lock_guard<std::mutex> lk(mtx_);
        if (observed_v2_gen_ != v2_gen_) {
            observed_v2_power_ = ObservedBaseStationPower::Unknown;
            return ObservedBaseStationPower::Unknown;
        }
        return std::exchange(observed_v2_power_, ObservedBaseStationPower::Unknown);
    }

private:
    struct GenTarget {
        BaseStationConfig station;
        uint64_t gen = 0;
    };

    struct DeferredTarget {
        BaseStationConfig station;
        BaseStationPowerCommand cmd = BaseStationPowerCommand::Wake;
        uint64_t gen = 0;
    };

    struct Request {
        BaseStationPowerCommand cmd = BaseStationPowerCommand::Wake;
        std::string_view reason;
        bool is_manual = false;
        uint64_t manual_gen = 0;
        uint64_t auto_gen = 0;
        std::vector<BaseStationConfig> target_override;
    };

    static void AddUniqueGenTarget(std::vector<GenTarget>& dst, const BaseStationConfig& s, uint64_t gen) {
        auto it = std::find_if(dst.begin(), dst.end(), [&](const auto& cur) { return SameBaseStationIdentity(cur.station, s); });
        if (it == dst.end()) dst.push_back({s, gen});
        else if (gen >= it->gen) *it = {s, gen};
    }

    void RecordDeferred(const BaseStationConfig& s, BaseStationPowerCommand cmd, uint64_t gen) {
        auto it = std::find_if(deferred_auto_targets_.begin(), deferred_auto_targets_.end(),
                               [&](const auto& cur) { return SameBaseStationIdentity(cur.station, s); });
        if (it == deferred_auto_targets_.end()) {
            deferred_auto_targets_.push_back({s, cmd, gen});
        } else if (gen >= it->gen) {
            it->station = s;
            it->cmd = cmd;
            it->gen = gen;
        }
    }

    void PruneGenTargets(std::vector<GenTarget>& list) const {
        std::vector<GenTarget> kept;
        for (const auto& t : list) {
            auto it = std::find_if(stations_.begin(), stations_.end(),
                                   [&](const auto& cur) { return SameBaseStationIdentity(cur, t.station); });
            if (it != stations_.end() && it->managed) kept.push_back({*it, t.gen});
        }
        list = std::move(kept);
    }

    void PruneDeferredTargets() {
        std::vector<DeferredTarget> kept;
        for (const auto& t : deferred_auto_targets_) {
            auto it = std::find_if(stations_.begin(), stations_.end(),
                                   [&](const auto& cur) { return SameBaseStationIdentity(cur, t.station); });
            if (it != stations_.end() && it->managed) kept.push_back({*it, t.cmd, t.gen});
        }
        deferred_auto_targets_ = std::move(kept);
    }

    void ReconcileDeferredLocked(BaseStationState bs_state, bool manual_sleep_hold) {
        PruneDeferredTargets();
        if (manual_sleep_hold) {
            deferred_auto_targets_.clear();
            return;
        }
        if (bs_state == BaseStationState::Awake) {
            for (const auto& d : deferred_auto_targets_) {
                if (d.cmd == BaseStationPowerCommand::Wake) {
                    AddUniqueGenTarget(pending_reconcile_wake_targets_, d.station, d.gen);
                }
            }
            deferred_auto_targets_.clear();
        } else if (bs_state == BaseStationState::UnknownAsleep) {
            for (const auto& d : deferred_auto_targets_) {
                if (d.cmd == BaseStationPowerCommand::Sleep) {
                    AddUniqueGenTarget(pending_reconcile_sleep_targets_, d.station, d.gen);
                }
            }
            deferred_auto_targets_.clear();
        } else if (bs_state == BaseStationState::GraceCountdown) {
            // Retain pending Wake entries until GraceCountdown resolves to Awake (wake) or UnknownAsleep (discard).
            std::vector<DeferredTarget> kept;
            for (const auto& d : deferred_auto_targets_) {
                if (d.cmd == BaseStationPowerCommand::Wake) kept.push_back(d);
            }
            deferred_auto_targets_ = std::move(kept);
        }
    }

    void Log(std::string message) {
        if (log_cb_) log_cb_(std::move(message));
        else status_.BleLog("[BLE] " + message);
    }

    void PollV2PowerStatesOnce(const std::vector<BaseStationConfig>& stations_copy, uint64_t v2_gen_copy) {
        const uint64_t start_steamvr_epoch = steamvr_epoch_.load(std::memory_order_acquire);
        if (!ctrl_ || steamvr_active_hint_.load(std::memory_order_acquire)) return;
        bool any_awake = false;
        bool any_asleep = false;
        for (const auto& station : stations_copy) {
            if (steamvr_active_hint_.load(std::memory_order_acquire) ||
                steamvr_epoch_.load(std::memory_order_acquire) != start_steamvr_epoch) return;
            {
                std::lock_guard<std::mutex> lk(mtx_);
                if (stopping_ || v2_gen_ != v2_gen_copy) return;
            }
            if (!station.managed || station.version != BaseStationVersion::V2_VALVE) continue;
            const auto st = ctrl_->QueryPowerState(station);
            if (steamvr_active_hint_.load(std::memory_order_acquire) ||
                steamvr_epoch_.load(std::memory_order_acquire) != start_steamvr_epoch) return;
            {
                std::lock_guard<std::mutex> lk(mtx_);
                if (stopping_ || v2_gen_ != v2_gen_copy) return;
            }
            status_.BleObservedByStation(station, st);
            if (st == ObservedBaseStationPower::Awake) any_awake = true;
            else if (st == ObservedBaseStationPower::Asleep) any_asleep = true;
        }
        std::lock_guard<std::mutex> lk(mtx_);
        if (stopping_ || v2_gen_ != v2_gen_copy ||
            steamvr_active_hint_.load(std::memory_order_acquire) ||
            steamvr_epoch_.load(std::memory_order_acquire) != start_steamvr_epoch) return;
        v2_poll_needed_ = false;
        observed_v2_gen_ = v2_gen_copy;
        if (any_awake) observed_v2_power_ = ObservedBaseStationPower::Awake;
        else if (any_asleep) observed_v2_power_ = ObservedBaseStationPower::Asleep;
        else observed_v2_power_ = ObservedBaseStationPower::Unknown;
    }

    void Run() {
        for (;;) {
            Request req{};
            bool do_poll = false;
            std::vector<BaseStationConfig> targets;
            size_t managed_copy = 0;
            uint64_t v2_gen_copy = 0;
            {
                std::unique_lock<std::mutex> lk(mtx_);
                cv_.wait_for(lk, std::chrono::milliseconds(100), [&]() {
                    return stopping_ || pending_manual_.has_value() ||
                           (auto_ble_enabled_ && (pending_.has_value() ||
                                                  !pending_reconcile_wake_targets_.empty() ||
                                                  !pending_reconcile_sleep_targets_.empty())) ||
                           (has_v2_ && v2_poll_needed_ && !steamvr_active_hint_.load(std::memory_order_relaxed));
                });
                if (stopping_) break;
                if (pending_manual_) {
                    req = std::move(*pending_manual_);
                    pending_manual_.reset();
                    pending_reconcile_wake_targets_.clear();
                    pending_reconcile_sleep_targets_.clear();
                } else if (auto_ble_enabled_ && pending_) {
                    req = std::move(*pending_);
                    pending_.reset();
                    pending_reconcile_wake_targets_.clear();
                    pending_reconcile_sleep_targets_.clear();
                } else if (auto_ble_enabled_ && !pending_reconcile_wake_targets_.empty()) {
                    uint64_t max_gen = 0;
                    std::vector<BaseStationConfig> list;
                    for (auto& t : pending_reconcile_wake_targets_) {
                        max_gen = std::max(max_gen, t.gen);
                        list.push_back(std::move(t.station));
                    }
                    req = Request{BaseStationPowerCommand::Wake, "config_reload_reconcile", false, manual_gen_, max_gen, std::move(list)};
                    pending_reconcile_wake_targets_.clear();
                    pending_reconcile_sleep_targets_.clear();
                } else if (auto_ble_enabled_ && !pending_reconcile_sleep_targets_.empty()) {
                    uint64_t max_gen = 0;
                    std::vector<BaseStationConfig> list;
                    for (auto& t : pending_reconcile_sleep_targets_) {
                        max_gen = std::max(max_gen, t.gen);
                        list.push_back(std::move(t.station));
                    }
                    req = Request{BaseStationPowerCommand::Sleep, "config_reload_reconcile", false, manual_gen_, max_gen, std::move(list)};
                    pending_reconcile_sleep_targets_.clear();
                } else if (has_v2_ && v2_poll_needed_ && !steamvr_active_hint_.load(std::memory_order_relaxed)) {
                    do_poll = true;
                } else {
                    continue;
                }
                if (!req.target_override.empty()) {
                    targets = req.target_override;
                    managed_copy = std::count_if(targets.begin(), targets.end(), [](const auto& s) { return s.managed; });
                } else {
                    targets = stations_;
                    managed_copy = managed_;
                }
                v2_gen_copy = v2_gen_;
            }
            if (!ctrl_ || managed_copy == 0) {
                if (req.is_manual && req.cmd == BaseStationPowerCommand::Sleep) {
                    std::lock_guard<std::mutex> lk(mtx_);
                    if (req.manual_gen == manual_gen_) manual_sleep_completed_ = true;
                }
                continue;
            }
            if (do_poll) {
                PollV2PowerStatesOnce(targets, v2_gen_copy);
                continue;
            }
            const std::string label = (req.cmd == BaseStationPowerCommand::Wake) ? "WAKE" : "SLEEP";
            const std::string reason = " reason=" + std::string(req.reason);
            Log("Sending " + label + " to " + std::to_string(managed_copy) + " base station(s)" + reason);
            int ok_count = 0;
            bool superseded = false;
            for (size_t idx = 0; idx < targets.size(); ++idx) {
                const auto& station = targets[idx];
                BaseStationConfig resolved = station;
                bool still_managed = false;
                {
                    std::lock_guard<std::mutex> lk(mtx_);
                    if (stopping_ || req.manual_gen != manual_gen_) {
                        superseded = true;
                        break;
                    }
                    if (!req.is_manual && req.auto_gen < latest_full_auto_gen_) {
                        superseded = true;
                        break;
                    }
                    if (!req.is_manual && !auto_ble_enabled_) {
                        for (size_t rem = idx; rem < targets.size(); ++rem) {
                            auto rem_it = std::find_if(stations_.begin(), stations_.end(),
                                                       [&](const auto& cur) { return SameBaseStationIdentity(cur, targets[rem]); });
                            if (rem_it != stations_.end() && rem_it->managed) {
                                // Only records if no newer generation already recorded a desired command for this station.
                                RecordDeferred(*rem_it, req.cmd, req.auto_gen);
                            }
                        }
                        superseded = true;
                        break;
                    }
                    auto it = std::find_if(stations_.begin(), stations_.end(),
                                           [&](const auto& cur) { return SameBaseStationIdentity(cur, station); });
                    if (it != stations_.end() && it->managed) {
                        resolved = *it;
                        still_managed = true;
                    }
                }
                if (!still_managed) continue;
                std::string err;
                const bool ok = ctrl_->SendCommand(resolved, req.cmd, &err);
                status_.BleResultByStation(resolved, req.cmd, ok);
                ok_count += ok;
                Log(std::string(ok ? "  BLE OK: " : "  BLE FAIL: ") + SanitizeBleLogToken(resolved.name) +
                    " (" + SanitizeBleLogToken(resolved.mac) + ")" + (ok ? "" : ": " + SanitizeBleLogToken(err)));
            }
            if (req.is_manual && req.cmd == BaseStationPowerCommand::Sleep) {
                std::lock_guard<std::mutex> lk(mtx_);
                if (req.manual_gen == manual_gen_) manual_sleep_completed_ = true;
            }
            Log(label + (superseded ? " superseded (" : " completed (") + std::to_string(ok_count) + "/" +
                std::to_string(managed_copy) + " succeeded)" + reason);
        }
    }

    std::unique_ptr<IBaseStationBleController> ctrl_;
    std::vector<BaseStationConfig> stations_;
    StatusApi& status_;
    LogCallback log_cb_;
    size_t managed_;
    bool has_v2_ = false;
    bool v2_poll_needed_ = false;
    bool auto_ble_enabled_ = true;
    uint64_t stations_gen_ = 0;
    uint64_t v2_gen_ = 0;
    uint64_t auto_cmd_gen_ = 0;
    uint64_t latest_full_auto_gen_ = 0;
    std::mutex mtx_;
    std::condition_variable cv_;
    std::optional<Request> pending_;
    std::optional<Request> pending_manual_;
    std::vector<GenTarget> pending_reconcile_wake_targets_;
    std::vector<GenTarget> pending_reconcile_sleep_targets_;
    std::vector<DeferredTarget> deferred_auto_targets_;
    uint64_t manual_gen_ = 0;
    std::optional<BaseStationPowerCommand> accepted_manual_cmd_;
    bool manual_sleep_completed_ = false;
    ObservedBaseStationPower observed_v2_power_ = ObservedBaseStationPower::Unknown;
    uint64_t observed_v2_gen_ = 0;
    std::atomic<bool> steamvr_active_hint_{false};
    std::atomic<uint64_t> steamvr_epoch_{0};
    bool stopping_ = false;
    std::thread worker_;
};

} // namespace pib
