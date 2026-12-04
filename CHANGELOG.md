# Changelog

**English** | [简体中文](CHANGELOG_zh.md)

## [1.0.6] - 2026-12-05

### Updates & Dependencies

- **OpenHouse `liblh` updated to `v1.0.5`** (`third_party/openhouse` pinned to `efe5f3e186fc6444570b2415c2043b5a37878de4`):
  - Updates the bundled standalone `lh.dll` runtime from OpenHouse `v1.0.4` to `v1.0.5`, bringing OpenHouse's tracking accuracy improvements, reduced latency and packet loss, Doorman 10-device & repeater firmware compatibility, and Valve Index Radio support when running outside SteamVR.
  - Verified full compatibility with the OpenHouse `v1.0.5` SteamVR Lighthouse driver.
- **Reproducible dependency & build pipeline**:
  - Replaces the vendored ShadowHook 2.0.1 tree with the `headset/third_party/shadowhook` Git submodule (`v2.0.1-static.1`), switches PC C++ dependencies to `pc/vcpkg.json` manifest mode, and fetches pinned Valve OpenVR SDK headers automatically during CMake configuration.

### Notes & Caveats

- Headset native payloads (`.so` binaries and Zygisk loader) are unchanged from `v1.0.5`. Users already running `v1.0.5` on the headset only need to update the PC side with `install-pico-index-bridge.ps1 -PcOnly` (no headset reboot required).

## [1.0.5] - 2026-12-04

### Fixes & Hardening

- **ReZygisk non-USAP ABI compatibility (memory-based Zygisk payload staging)**:
  - Replaces cross-specialization payload FD carrying and `api->exemptFd()` in `headset/zygisk/src/module.cpp` with memory-based staging (`O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK`, regular-file & 16 MiB bounds check, exact-size EOF verification, immediate `close()`, and atomic `mkostemp(..., O_CLOEXEC)` + `fchmod(0700)` + `rename()` publication in `postAppSpecialize`).
  - Fixes injection failures under ReZygisk (`v1.0.0` / `515-333d423` and `main`) on non-USAP launches where ReZygisk's `void api_exempt_fd(int)` ABI mismatch caused even FDs to be misclassified as `exemptFd` failures.
- **Loader & packaging hardening**:
  - Reads authentication tokens into a local buffer and publishes to `g_token` only after a complete, non-truncated read passes 64-hex validation; rejects oversized `bridge.conf` files instead of parsing a truncated prefix.
  - Labels `$MODPATH/config/token.txt` with `u:object_r:system_file:s0` in `customize.sh` and `service.sh` for SELinux Enforcing readability.
  - Fails closed on non-`ENOENT` `killswitch` lookup errors, rejects overlong supplied `app_data_dir` values without silently redirecting to user 0, preserves primary `dlerror()` across the `__loader_dlopen` fallback, guards `api_`/`env_`/`is_child_zygote`, and enforces the 16 MiB loader payload bound during `headset/build_headset.ps1` packaging.

### Notes & Caveats

- This update changes the headset Zygisk loader (`zygisk/arm64-v8a.so`). Users upgrading the headset module should reboot the headset once after installing.
- PC daemon, SteamVR observer driver, and tray GUI behavior are unchanged from `v1.0.4`.
- Verified on PICO 4 Pro / PICO OS 5.13.7 (SELinux Enforcing) with ReZygisk `v1.0.0 (515-333d423-release)`: all four target processes (`com.pico.xr.openxr_runtime`, `com.picoxr.xrshell`, `com.pvr.vrshell`, `com.picovr.settings`) stage and initialize cleanly with zero SELinux denials.

## [1.0.4] - 2026-12-04

### Features

- **Experimental `OpenVR-SpaceCalibrator` head-tracker mount compatibility**:
  - Adds read-only discovery of `HKCU\Software\Classes\Local Settings\Software\OpenVR-SpaceCalibrator` (`Config`) for Continuous Calibration profiles with a saved `relative_transform` (`hyblocker/OpenVR-SpaceCalibrator` v1.5.x format), supporting both standard (`target=lighthouse`) and inverted (`reference=lighthouse`) configurations with scale conversion.
  - Resolves head-tracker mount calibration in priority order: **manual `mount.override_spacesync: true` → valid `SpaceSync` mount → valid `OpenVR-SpaceCalibrator` mount** (matching `head_tracker_serial` exactly when specified), and automatically refreshes mount calibration and SteamVR device roles when SteamVR exits.
  - Updates the status API (`align.mount_source`, `align.mount_spacecal_uncalibrated`), tray panel, Settings window, and sanitized diagnostics export to display the active calibration source (`SpaceSync` / `SpaceCalibrator` / `Manual`) and show targeted guidance when a `SpaceCalibrator` profile has not yet converged a relative mount.
- **OpenHouse Git submodule & license bundling**:
  - Migrates `YusufOzmen01/openhouse` (`liblh`, pinned `v1.0.4`) to the `third_party/openhouse` Git submodule for single-source-of-truth builds across local development and GitHub Actions, and bundles `pc/OPENHOUSE-LICENSE.txt` alongside `pc/lh.dll` in release archives.
  - Adds an Acknowledgments section in `README.md` and `README_zh.md` crediting upstream open-source projects and authors.

### Fixes & Hardening

- Rejects incomplete `SpaceSync` profiles missing saved `rel_q*`/`rel_t*` fields so they no longer fall back to a zero-offset identity mount or mask a valid `SpaceCalibrator` calibration.
- Enforces positive HMD/tracker model checks on `SpaceCalibrator` auto-discovery, rejects out-of-range scales and malformed manual mounts, and retries transient Windows registry `ERROR_MORE_DATA` reads while preserving live mounts and SteamVR roles on read/scan failures.

### Notes & Caveats

- **`OpenVR-SpaceCalibrator` support is experimental and has not yet been extensively tested on real hardware; `OpenVR-SpaceSync` remains recommended for daily use.**
- Headset native payloads are unchanged from `v1.0.2` / `v1.0.3`. Users already running `v1.0.2` or `v1.0.3` on the headset can update the PC side directly with `install-pico-index-bridge.ps1 -PcOnly` (no headset reboot required).

## [1.0.3] - 2026-12-03

### Features

- **Native Windows BLE base-station auto-discovery & metadata display**:
  - Automatically discovers nearby Lighthouse 1.0 (`HTC BS…`) and 2.0 (`LHB-…`) base stations via Windows WinRT BLE without requiring `OVRLighthouseManager`, while remaining compatible with `OVRLighthouseManager` settings when present.
  - Resolves HTC 1.0 8-hex pair IDs and base-station channels (`A`/`B`/`C` for 1.0, `1`–`16` for 2.0) from Steam's `lighthousedb.json` and live `liblh` optical observations, and displays version, 8-hex ID, and channel clearly in both the status panel and Settings window.
  - Adds one-click **Scan Nearby** (`POST /api/ble/scan/<instance_id>`), CLI `--scan-ble`, and inline 8-hex ID editing for HTC 1.0 stations in Settings. Nearby unrecognized Valve 2.0 stations are listed for explicit opt-in rather than power-managed automatically.
- **Live configuration hot-reload & device/station management**:
  - Saving Settings now applies power timers, hand-tracking options, tracker roles, and base-station toggles live via `POST /api/reload` without interrupting tracking; daemon restarts happen only when network, port, or database paths change.
  - Adds graphical Settings controls for head-tracker selection (with automatic SpaceSync follow), body-tracker allowlists, and per-station BLE power toggles.
- **Update checker & sanitized diagnostics export**:
  - Adds GitHub Release update notifications in the status panel and tray menu.
  - Adds one-click diagnostics ZIP export (`summary.txt`, `pib_config.sanitized.json`, `status.sanitized.json`, `daemon_logs.txt`, `pib_gui.log`, and filtered `vrserver_pib.txt`) that redacts tokens, private IPs, MAC addresses, hardware serials, and user paths.

### Design Rationale

- Running WinRT BLE scanning and bounded paired-device enumeration off the HTTP accept loop keeps `/api/status` polling and daemon shutdown responsive during manual scans. Filtering Steam `lighthousedb.json` candidates by Lighthouse generation prevents 2.0 serial collisions during HTC 1.0 suffix matching and prevents accidental power control of neighboring setups' 2.0 stations.
- Separating hot-reloadable runtime fields from restart-only network and path settings—paired with per-instance daemon ownership checks and SHA-256 config verification—lets Settings apply changes live without disrupting an active VR session.

### Notes & Caveats

- Headset native payloads are unchanged from `v1.0.2`. Users already running `v1.0.2` on the headset can update the PC side directly with `install-pico-index-bridge.ps1 -PcOnly` (no headset reboot required).

## [1.0.2] - 2026-12-02

### Features

- **Clean SteamVR shortcut handoff without ghost controllers**:
  - `Right Trigger + Right Trackpad` (PICO system menu / recenter) now delivers the Home virtual key directly without connecting virtual controllers during the hold (`PIB_FLAG_HOME_KEY`, with automatic capability fallback for older headset modules), and exposes virtual controllers only to PICO system UI (`PIB_FLAG_SYSTEM_UI_ONLY`).
  - `driver_pib_observer.dll` detects frozen Oculus Touch controller handles left behind by Valve's `driver_oculus.dll` after streaming-client menu toggles (`Left Trigger + Left Trackpad`) or `L3 + R3` pulses, and emits the missing disconnect pose through the owning `vrserver` driver host once updates stop for 500 ms while Knuckles remain live.
  - `steamvr_overlay_pulse` (`L3 + R3`) is now opt-in (default `false`, configurable in Settings) to prevent accidental triggers in games.
- **Manual base-station sleep powers off active Lighthouse devices**: Clicking **Sleep Stations** in the tray menu or status panel immediately powers off all connected, non-charging Lighthouse controllers, head trackers, and body trackers outside SteamVR (with per-device retry and optical spin-down protection) while putting managed base stations to sleep over BLE.
- **Smarter charging, idle, and external-wake power management**:
  - Finishing a charge or unplugging a cable no longer wakes base stations or steals PICO OS focus until you actually touch or pick up the controller.
  - Idle head trackers, body trackers, and controllers now power off independently even when base stations are already asleep or BLE management is disabled, and body trackers left on during native PICO use also auto-power-off when idle.
  - Optical base-station wake detection (HTC 1.0 and Valve 2.0) and one-shot Valve 2.0 BLE power readback keep daemon and GUI state in sync when base stations are woken externally, without aborting sleep countdowns when devices are occluded.
- **Redesigned warm-dark GUI & unified Knuckles silhouette icons**: Updated the status panel, settings window, tray icon, and multi-resolution `app.ico` to a unified warm-dark palette with terracotta accents and high-contrast Knuckles silhouettes, added the `steamvr_overlay_pulse` toggle to Settings, and surfaced uncalibrated-mount guidance.
- **General-user compatibility & installer hardening**: Auto-discovery stays live when new configs omit static hardware serial lists; PICO hand-tracking putdown now queries the live headset hand-tracking setting (failing closed when disabled or unknown) so users with hand tracking turned off are never dropped into head-gaze mode; installer preflight, PowerShell 5.1/7 compatibility, and token sync were hardened.

### Design Rationale

- Valve's `driver_oculus.dll` sets its internal `m_bConnected` flag to `false` before checking `IsActivated() && IsConnected()`, which skips the final `TrackedDevicePoseUpdated` call on disconnect and leaves disconnected controllers frozen in mid-air inside SteamVR. Because `vrserver.exe` rejects cross-driver `TrackedDevicePoseUpdated` calls, `driver_pib_observer` hooks `vrserver`'s `IVRServerDriverHost` pose slot to record the owning host pointer and per-device update generation, then emits the missing disconnect atomically only for verified `oculus` controllers whose updates have stopped while Knuckles are active.
- Separating manual sleep acceptance from asynchronous BLE completion (with monotonic request generations and per-device retry deadlines) ensures rapid Wake/Sleep toggles never let an older BLE write overwrite newer user intent and prevents one rejected RF shutdown from consuming another device's retry.

### Notes & Caveats

- Both the PC package (`pib_daemon.exe`, `pib_gui.exe`, `driver_pib_observer.dll`) and the headset Magisk modules (`v1.0.2`) include updates in this release. Update both sides with `install-pico-index-bridge.ps1` (close SteamVR first so `driver_pib_observer.dll` can be replaced).
- While SteamVR is running and owns the Lighthouse USB dongles, **Sleep Stations** sleeps the base stations over BLE and reports that active Lighthouse devices remain powered until SteamVR exits.

## [1.0.1] - 2026-11-30

### Features

- **Valve Index Knuckles app & tray icons**: Added a multi-resolution 3D Valve Index Knuckles icon (`app.ico`) for `pib_gui.exe`, the status panel, and the Start Menu shortcut, and updated the live system tray icon to a Knuckles silhouette with status-colored ring and lamp.
- **Graphical Settings window**: Added a dark-themed Settings window (`Settings…` in the tray menu and `Settings` in the status panel) covering connection, Start with Windows, hand-tracking suppression, put-down dwell, and base-station/tracker power timers. Saves losslessly without disturbing calibration, mount, or base-station entries in `pib_config.json`, and restarts `pib_daemon` automatically on save.
- **Faster single-click menu response**: Starts the SteamVR Left Trigger + Trackpad menu hold right after a 60 ms connect warm-up in parallel with the double-click window, cutting single-click streaming menu latency by ~470 ms (down to ~1.26 s to open / 1.36 s to ray handoff, matching Virtual Desktop's 1200 ms hold threshold), trimming double-click desktop toggle and menu-close latency, and shortening the PICO native OS menu single-click wait from 320 ms to 220 ms.
- **DHCP IP failover via LAN broadcast**: When a fixed `headset_ip` stays unreachable for 5 seconds (e.g. after router DHCP reassignment), `pib_daemon` periodically sends a fallback LAN broadcast discovery probe and locks onto the headset's new IP once verified by HMAC.
- **Bilingual EN/ZH GUI & richer diagnostics**: Automatically switches the GUI and tray menu between Chinese and English based on the Windows UI language; adds live SteamVR observer driver, takeover mode, XR focus, and hand-suppression status to the Overview card; moves `pib_gui.log` to `%LOCALAPPDATA%\PicoIndexBridge\logs\`.

### Design Rationale

- Overlapping the Virtual Desktop 1200 ms menu hold with the double-click wait eliminates our own 320 ms serialization penalty while keeping a 50 ms release gap when a second click arrives so Virtual Desktop's 500 ms double-click detector stays reliable.
- Editing `pib_config.json` through `JsonObject` preserves all auto-discovered and advanced keys (`mount`, `base_stations`, aim/grip offsets, allowlists) while keeping a one-click `Raw JSON` button for manual tuning.

### Notes & Caveats

- Headset native payloads are unchanged from `v1.0.0`. Users already running `v1.0.0` on the headset can update the PC side directly with `install-pico-index-bridge.ps1 -PcOnly` (no headset reboot required).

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
