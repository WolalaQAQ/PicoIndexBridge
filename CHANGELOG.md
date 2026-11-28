# Changelog

**English** | [简体中文](CHANGELOG_zh.md)

## [1.0.0] - 2026-11-29

### Features

- **Native PICO OS Knuckles bridge**: 120 Hz direct Lighthouse 1.0/2.0 tracking via embedded OpenHouse `liblh`, `OpenVR-SpaceSync` Follow-SLAM alignment, articulated 3D Knuckles models with per-hand battery/LED status in XRShell, Unity HOME, and Settings, and unified tracking-service controller pose ring.
- **Read-only SteamVR observer driver (`driver_pib_observer`)**: Captures physical Knuckles raw boolean and scalar inputs inside `vrserver` over shared memory without creating virtual devices or modifying Valve/OpenHouse Lighthouse drivers, keeping all SteamVR shortcuts responsive even while SteamVR Dashboard is open or a game holds input focus.
- **Generic SteamVR system controls**: Streaming-app-agnostic Standing HMD alignment with frozen-HMD coasting, Left Trigger + Trackpad (single client menu / double desktop toggle), Right Trigger + Trackpad (short PICO menu with Knuckles ray / long recenter), and `L3 + R3` performance overlay toggle.
- **Unified Knuckles ↔ optical hand-tracking hot-switching**: Consolidates `PicoHand<->Knuckles` switching into PicoIndexBridge across both PICO native OS and SteamVR gameplay, including Virtual Desktop `HANDL`/`HANDR` hand-selection priority management and fail-safe lease hand-tracking suppression via `pib_companion`.
- **Decoupled Lighthouse BLE power & Windows tray UI**: WinRT BLE wake/sleep for HTC 1.0 and Valve 2.0 base stations, pre-wear wake, selective body-tracker power-off on SteamVR exit, and a .NET 10 WPF tray status panel (`pib_gui.exe`).
- **One-command Windows + headset installer**: `install-pico-index-bridge.ps1` installs PC binaries, registers `driver_pib_observer`, flashes both headset Magisk modules, migrates legacy `picomixedvr` / `pico_mixedvr_standalone`, and syncs the shared HMAC token.

### Design Rationale

- Separate `pico_index_bridge_tracking` from the main Zygisk module so Magisk Magic Mount activates cleanly alongside ReZygisk when built-in Zygisk is disabled.
- Default `suppress_hand_tracking` to `false` in PICO native OS (virtual controllers already suppress hand gestures natively, eliminating the ~7.5 s SNPE cold reload and preventing recenter stalls), while keeping `steamvr_suppress_hand_tracking` enabled (`true`) during SteamVR gameplay where no virtual PICO controllers are injected.
- Restore the underlying `active_input` device when virtual controllers release so `APxrRuntime` transitions cleanly back to optical hands instead of falling back to connected physical PICO controllers.

### Notes & Caveats

- Verified on PICO 4 Pro running PICO OS 5.13.7 (Magisk + ReZygisk, SELinux Enforcing) and Windows 10/11 x64.
- Install both matching Magisk ZIPs (`PicoIndexBridge-magisk-v1.0.0.zip` and `PicoIndexBridge-tracking-magisk-v1.0.0.zip`) before rebooting.
