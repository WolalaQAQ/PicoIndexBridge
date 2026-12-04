<div align="center">

# PicoIndexBridge

**Use Valve Index Controllers (Knuckles) natively across PICO OS, SteamVR system controls, and automatic hand-tracking hot-switching.**

[![License: MIT](https://img.shields.io/badge/License-MIT-blue.svg)](LICENSE)
[![Platform: PICO 4 Pro / Windows x64](https://img.shields.io/badge/Platform-PICO%204%20Pro%20%7C%20Windows%20x64-lightgrey)](#requirements)
[![Latest Release](https://img.shields.io/github/v/release/WolalaQAQ/PicoIndexBridge)](https://github.com/WolalaQAQ/PicoIndexBridge/releases/latest)

**English** | [简体中文](README_zh.md)

[Features](#features) · [Quick Start](#quick-start) · [Controls & Hot-Switching](#controls--hot-switching) · [Configuration](#configuration) · [Architecture](#architecture) · [Build from Source](#build-from-source) · [Acknowledgments](#acknowledgments)

</div>

---

PicoIndexBridge lets you use Valve Index Controllers (Knuckles) with a head-mounted Lighthouse tracker directly inside the PICO native OS—home screen, Settings, native apps, and streaming launchers—without starting SteamVR. Once SteamVR starts, PicoIndexBridge yields USB HID cleanly to SteamVR, runs a read-only observer driver so Index shortcuts and Knuckles ↔ optical hand-tracking hot-switching keep working across any streaming app (Virtual Desktop, PICO Connect, ALVR, etc.), and manages Lighthouse 1.0/2.0 base-station BLE power independently of SteamVR.

Verified on **PICO 4 Pro** (PICO OS 5.13.7, Android 10, Magisk + ReZygisk, SELinux Enforcing) and **Windows 10/11 x64** with `YusufOzmen01/openhouse` (`liblh`), Valve stock and OpenHouse SteamVR Lighthouse drivers, HTC Base Station 1.0, and `OpenVR-SpaceSync`.

## Features

### Native PICO OS Control (No SteamVR Needed)
- **Direct Lighthouse decoding**: `pib_daemon.exe` embeds OpenHouse `liblh` to track the head-mounted Lighthouse tracker and both Knuckles directly over USB HID at 120 Hz.
- **Follow-SLAM alignment**: Reads your existing `OpenVR-SpaceSync` (**recommended**) or `OpenVR-SpaceCalibrator` (Continuous Calibration, experimental / not yet extensively tested on hardware) head-tracker mount calibration in read-only mode and aligns Knuckles to PICO SLAM continuously.
- **Articulated Knuckles visuals**: Displays articulated Valve Index controller models with live trigger, grip, thumbstick, and button animation, per-hand battery percentage, and LED indicators in XRShell, Unity HOME, and PICO Settings.
- **Native PICO controller coexistence**: Physical PICO controllers remain available; picking up a PICO controller automatically hands control back without ghost double controllers.

### SteamVR Integration & Generic System Shortcuts
- **Seamless USB HID handoff**: Automatically releases Lighthouse USB dongles when `vrserver.exe` launches, and reclaims them after SteamVR exits while powering off only body trackers (keeping the head tracker and Knuckles awake for PICO OS).
- **Read-only SteamVR observer (`driver_pib_observer`)**: Captures physical Knuckles raw inputs inside `vrserver` without creating virtual devices and without modifying Valve or OpenHouse Lighthouse drivers. Shortcuts work even while the SteamVR Dashboard is open or a game holds input focus.
- **Streaming-app-agnostic Standing HMD alignment**: Uses OpenVR `TrackingUniverseStanding` HMD pose with frozen-HMD coasting when bringing up PICO system menus or streaming client overlays inside SteamVR—no coupling to Virtual Desktop or SpaceSync internals.

### Knuckles ↔ Optical Hand-Tracking Hot-Switching
- **Unified across PICO OS and SteamVR**: Replaces the standalone `PicoHand<->Knuckles` module previously shipped with `VD-PicoEnhance`.
- **Automatic pickup and putdown**:
  - **Pick up**: Touch a Knuckles trackpad while moving that same controller.
  - **Put down**: Release the trackpad on all connected Knuckles and keep them still for **1 second** (`knuckles_putdown_sec`).
- **Clean SteamVR hand priority**: While Knuckles are online in SteamVR, `driver_pib_observer` raises Virtual Desktop optical hand controller (`HANDL`/`HANDR`) selection priority so putting Knuckles down hands SteamVR focus to optical hands immediately, while `pib_companion` pauses PICO system hand tracking during active Knuckles gameplay and restores it automatically on putdown, disconnect, or lease expiry.

### Decoupled Base-Station Power & Tray Panel
- **WinRT BLE power management & built-in auto-discovery**: Automatically discovers nearby HTC Base Station 1.0 (`HTC BS*`, auto-resolving 8-hex pair IDs from Steam `lighthousedb.json` when available) and Valve Base Station 2.0 (`LHB-*`) directly over Windows Bluetooth LE — no third-party manager required (while still remaining compatible with `OVRLighthouseManager`). Wakes and sleeps stations directly from Windows Bluetooth, including pre-wake on controller/tracker activity before putting on the headset.
- **Windows tray UI (`pib_gui.exe`)**: Shows bridge health, headset SLAM, Knuckles battery/pose, Lighthouse base-station status, manual wake/sleep controls (manual sleep also powers off active Lighthouse controllers and trackers outside SteamVR), hot-reload settings without restarting the daemon, visual device-role & base-station management, GitHub update checks, one-click sanitized diagnostics export, and live logs over loopback HTTP (`127.0.0.1:29756`).

## Requirements

- **Headset**: Rooted **PICO 4 Pro** running **PICO OS 5.13.7** with Magisk + Zygisk (verified with ReZygisk) and SELinux Enforcing.
- **PC**: Windows 10/11 x64 with Bluetooth LE (for optional base-station power control), SteamVR, Valve Index Knuckles, and a head-mounted Lighthouse tracker calibrated in `OpenVR-SpaceSync` (**recommended**) or `OpenVR-SpaceCalibrator` (Continuous Calibration with saved relative transform; experimental, not yet extensively tested on hardware).
- **Desktop GUI (optional)**: [.NET 10 Desktop Runtime (x64)](https://dotnet.microsoft.com/download/dotnet/10.0) for `pib_gui.exe`. `pib_daemon.exe` and `driver_pib_observer.dll` are native binaries with no external runtime dependencies.
- **ADB**: Android platform-tools (`adb.exe`) with USB or wireless ADB authorized on the headset.

## Quick Start

1. Download and extract `PicoIndexBridge-v<version>.zip` from [Releases](https://github.com/WolalaQAQ/PicoIndexBridge/releases/latest).
2. Close **SteamVR**, and connect your headset over USB or wireless ADB.
3. Open PowerShell in the extracted folder and run:

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\install-pico-index-bridge.ps1
```

The installer:
- Copies `pib_daemon.exe`, `lh.dll`, and `pib_gui.exe` to `%LOCALAPPDATA%\PicoIndexBridge\app\` (preserving any existing `pib_config.json`).
- Installs and registers `driver_pib_observer` with SteamVR via `vrpathreg.exe` (and automatically retires legacy `driver_picomixedvr` if present).
- Flashes both headset Magisk modules (`PicoIndexBridge-magisk-v*.zip` and `PicoIndexBridge-tracking-magisk-v*.zip`), retires legacy `pico_mixedvr_standalone` if present, syncs the 64-hex shared key into `pib_config.json`, and reboots the headset once.
- Creates a **PicoIndexBridge** Start Menu shortcut.

After the headset reboots, launch **PicoIndexBridge** from the Start Menu (or run `%LOCALAPPDATA%\PicoIndexBridge\app\pib_gui.exe`).

### Installer Options

| Parameter | Purpose |
|---|---|
| `-Action Status` | Show PC install status, SteamVR observer registration, and headset module state |
| `-Action Uninstall` | Unregister `driver_pib_observer`, remove PC binaries (keeps `pib_config.json` unless `-PurgeConfig`), and mark headset modules for removal |
| `-PcOnly` / `-HeadsetOnly` | Update only the PC side or only the headset Magisk modules |
| `-NoReboot` | Skip the automatic headset reboot after flashing |
| `-Adb <path>` / `-Serial <id>` | Specify `adb.exe` or target device when multiple ADB transports are connected |
| `-HeadsetIp <ip>` | Override the headset LAN IP stored in a newly generated `pib_config.json` |
| `-StartGui` | Launch `pib_gui.exe` right after installation finishes |

> [!TIP]
> For seamless SteamVR → PICO OS handoff, disable SteamVR's **"Turn off controllers when SteamVR exits"** setting (`power.powerOffOnExit: false`, or `LH_NO_POWER_OFF_ON_EXIT=1` with OpenHouse). `pib_daemon` will then power off only body trackers on SteamVR exit while keeping your head tracker and Knuckles awake.

## Controls & Hot-Switching

### In PICO Native OS (SteamVR Stopped)

| Valve Index Input | PICO Native Action |
|---|---|
| Trigger / Grip / Thumbstick / A, B | Mapped directly to PICO controller buttons, axes, and touches |
| Left or Right System (single press) | PICO Left Menu (three-line button) |
| Left or Right System (double press) | PICO Home menu (short press) |
| **Left Trigger + Left Trackpad** | PICO Left Menu |
| **Right Trigger + Right Trackpad** (short / hold) | PICO Home menu / Recenter |
| Pick up Knuckles (touch trackpad + move, or press a button) | Switch from hand tracking or PICO controllers to Knuckles |
| Put down Knuckles (release trackpad + still 1 s) | Release virtual Knuckles for instant PICO hand tracking (only when headset hand tracking is enabled) |

### In SteamVR

| Valve Index Shortcut | Action |
|---|---|
| **Right Trigger + Right Trackpad** (short press) | Open PICO system menu with live Knuckles laser pointer |
| **Right Trigger + Right Trackpad** (hold ≥ 0.7 s) | PICO Home recenter |
| **Left Trigger + Left Trackpad** (single press) | Virtual Desktop long-press Left Menu (opens client menu & hands over Knuckles pointer) |
| **Left Trigger + Left Trackpad** (double press) | Toggle Virtual Desktop VR ↔ Desktop view |
| **Both Left & Right Trigger + Trackpad** | Exit client-menu controller takeover immediately |
| **Left + Right Thumbstick Click** (`L3 + R3`, opt-in via `steamvr_overlay_pulse`) | Toggle Virtual Desktop performance overlay |

> [!NOTE]
> - After powering on each Knuckles controller in SteamVR, touch and release its trackpad once so the observer confirms the released state before the 1-second putdown timer can switch to optical hand tracking.
> - To pair or check the real battery of physical PICO controllers in PICO Settings, put down or turn off Knuckles first.

## Configuration

`pib_config.json` sits next to `pib_daemon.exe` (`%LOCALAPPDATA%\PicoIndexBridge\app\pib_config.json`) and automatically merges discovered `OVRLighthouseManager` base stations, head-tracker mount calibration, and Steam Lighthouse device roles when those fields are omitted. Head-mount resolution follows **manual `mount.override_spacesync: true` → valid `SpaceSync` mount → valid `OpenVR-SpaceCalibrator` mount** (matching `head_tracker_serial` exactly when specified) and refreshes automatically on SteamVR exit or config reload.

> [!NOTE]
> `OpenVR-SpaceCalibrator` support has not yet been extensively tested on real hardware. **`OpenVR-SpaceSync` is recommended** for daily use.

| Key | Default | Description |
|---|---|---|
| `token_hex` | *(synced)* | 64-character hex HMAC-SHA256 key matching `/data/adb/pico_index_bridge/token.txt` |
| `headset_ip` | `""` | Target headset IP; empty uses multi-interface LAN broadcast |
| `headset_port` | `29755` | Authenticated UDP port on the headset (must match headset `bridge.conf`) |
| `status_port` | `29756` | Loopback HTTP status API port used by `pib_gui.exe` |
| `suppress_hand_tracking` | `false` | Pause `pvrtracking` while virtual controllers are active in PICO native OS |
| `steamvr_suppress_hand_tracking` | `true` | Pause `pvrtracking` during active Knuckles gameplay in SteamVR and restore after putdown |
| `steamvr_overlay_pulse` | `false` | Enable `L3 + R3` performance-overlay pulse in SteamVR (Virtual Desktop only; any stale PICO controllers are cleared automatically) |
| `auto_release_for_hand_tracking` | `true` | Release virtual Knuckles on putdown when headset hand tracking is enabled |
| `knuckles_putdown_sec` | `1.0` | Stationary untouched duration (seconds) before switching to hand tracking |
| `default_main_hand_right` | `true` | Initial primary pointer hand when both Knuckles are connected |
| `enable_ble_power` | `true` | Automatically wake/sleep managed HTC 1.0 / Valve 2.0 base stations via Windows BLE |
| `no_pose_grace_sec` | `60` | Grace period after losing HMD 6DoF before dropping PICO base-station demand |
| `bs_sleep_grace_sec` | `180` | Delay before sleeping base stations after all VR consumers stop |
| `head_tracker_idle_off_sec` | `120` | Idle timeout before powering off the head-mounted tracker (`0` disables) |
| `body_tracker_idle_off_sec` | `300` | Idle timeout before powering off body trackers outside SteamVR, e.g. after charging finishes (`0` disables) |
| `controller_idle_off_sec` | `300` | Idle timeout before powering off Knuckles (`0` disables) |
| `power_off_body_trackers_on_steamvr_exit` | `true` | Power off body trackers immediately when SteamVR exits |
| `auto_power_off_unknown_trackers_on_exit` | `true` | Treat non-allowlisted trackers as body trackers when `head_tracker_serial` is configured |
| `send_hz` | `120` | PC → headset controller frame rate (30–250 Hz) |

## Architecture

```mermaid
flowchart LR
    subgraph PC["Windows x64 PC"]
        GUI["pib_gui.exe<br/>.NET 10 Tray Panel"]
        DAEMON["pib_daemon.exe + lh.dll<br/>liblh · Follow-SLAM · BLE · OpenVR Relay"]
        OBS["driver_pib_observer.dll<br/>Read-only SteamVR Observer"]
        GUI <-->|"HTTP 127.0.0.1:29756"| DAEMON
        OBS -->|"Shared Memory<br/>SteamVrInput.v1"| DAEMON
    end

    subgraph Headset["PICO 4 Pro (Magisk + ReZygisk, SELinux Enforcing)"]
        HOOK["libpib_hook.so<br/>openxr_runtime Layer-2 Hook"]
        TP["libpib_tracking_proxy.so<br/>Tracking Overlay Ring"]
        UI["libpib_xrshell / vrshell / settings<br/>3D Knuckles & Battery UI"]
        COMP["pib_companion (root)<br/>127.0.0.1:29756 · 3 s lease"]
        HOOK --> TP
        HOOK --> UI
        HOOK <-->|"Loopback UDP"| COMP
    end

    DAEMON <-->|"HMAC-SHA256 LAN UDP :29755"| HOOK
```

- **Two Magisk modules**: `pico_index_bridge` carries the Zygisk injector, runtime payloads, 3D assets, and `pib_companion`; `pico_index_bridge_tracking` is a Zygisk-free Magic Mount overlay for `libpvrtrackingservice.so` so Magisk mounts it reliably even when ReZygisk is used with built-in Zygisk disabled. Both modules include fail-safe boot guards that fall back to stock if a startup check fails.
- **Strict fail-safe leases**: Controller injection uses a 2-second lease and hand-tracking suppression uses a 2–3 second lease. Stopping the PC daemon or losing Wi-Fi disconnects virtual controllers and restores hand tracking automatically.

## Build from Source

### Prerequisites
- Visual Studio 2022 (MSVC x64 C++20), CMake 3.22+, Ninja
- [vcpkg](https://github.com/microsoft/vcpkg) (`VCPKG_ROOT`; C++ dependencies are installed automatically via `pc/vcpkg.json` manifest mode using OpenHouse's `x64-windows-static-avx2` overlay triplet)
- Git submodules (`git clone --recursive` or `git submodule update --init`):
  - `third_party/openhouse` ([`YusufOzmen01/openhouse`](https://github.com/YusufOzmen01/openhouse); optional override via `OPENHOUSE_DIR`)
  - `headset/third_party/shadowhook` ([`WolalaQAQ/shadowhook-static`](https://github.com/WolalaQAQ/shadowhook-static), static packaging of ByteDance ShadowHook `v2.0.1`)
- [`ValveSoftware/openvr`](https://github.com/ValveSoftware/openvr) headers (`v2.12.14`) — fetched and SHA-256 verified automatically by CMake (optional offline override via `PIB_OPENVR_DIR` or `OPENVR_ROOT`)
- .NET 10 SDK (for `pib_gui.exe`)
- JDK 17 + Android SDK (`ndk;26.1.10909125`, `cmake;3.22.1`, `platforms;android-35`, `build-tools;35.0.0`)

### Commands

```powershell
# 1. Build & test PC daemon, driver_pib_observer, and unit tests
cmd /c pc\build_pc.cmd

# 2. Build & self-test PC tray GUI
pwsh -NoProfile -File pc\gui\build_gui.ps1 -Test

# 3. Build headset ARM64 Magisk modules
pwsh -NoProfile -File headset\build_headset.ps1

# 4. Pack release ZIP + SHA256SUMS.txt
pwsh -NoProfile -File tools\pack-release.ps1 -OutputPath artifacts\release
```

## Acknowledgments

PicoIndexBridge builds upon and interoperates with the work of many open-source VR and Android developers. Special thanks to:

- [**OpenHouse**](https://github.com/YusufOzmen01/openhouse) by [Yusuf Ozmen](https://github.com/YusufOzmen01) — for the open-source Lighthouse 1.0/2.0 optical tracking and Valve Index controller decoding runtime (`liblh`) loaded as `lh.dll` by `pib_daemon`.
- [**OpenVR-SpaceSync**](https://github.com/shinyflvre/OpenVR-SpaceSync) by [shinyflvre](https://github.com/shinyflvre) — for Follow-SLAM mixed-VR alignment and head-tracker mount calibration compatibility.
- [**OpenVR-SpaceCalibrator**](https://github.com/pushrax/OpenVR-SpaceCalibrator) by [pushrax](https://github.com/pushrax), along with the Continuous Calibration forks by [bdunderscore](https://github.com/bdunderscore/OpenVR-SpaceCalibrator) and [hyblocker](https://github.com/hyblocker/OpenVR-SpaceCalibrator) — for pioneering mixed-VR playspace calibration and relative mount transform persistence.
- [**OVR Lighthouse Manager**](https://github.com/kurotu/OVR-Lighthouse-Manager) by [kurotu](https://github.com/kurotu) — for inspiring and remaining configuration-compatible with Lighthouse BLE base-station power management.
- [**ShadowHook**](https://github.com/bytedance/android-inline-hook) (ByteDance), [**Magisk / Zygisk**](https://github.com/topjohnwu/Magisk) ([topjohnwu](https://github.com/topjohnwu)), and [**Valve OpenVR SDK**](https://github.com/ValveSoftware/openvr) — for the Android ARM64 inline-hooking, Zygisk module, and SteamVR driver ABI foundations.

## License & Notices

Released under the [MIT License](LICENSE). See [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) for licenses and attributions of OpenHouse (`liblh`), OpenVR SDK headers, ShadowHook, Zygisk API, and controller assets.
