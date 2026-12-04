# Third-Party Notices

PicoIndexBridge itself is MIT-licensed (see [LICENSE](LICENSE)). It vendors, links,
or references the following third-party components. Each component remains under its
original license.

---

## OpenHouse (`liblh`)

- Path: `third_party/openhouse/` (Git submodule)
- Upstream: <https://github.com/YusufOzmen01/openhouse> (tag `v1.0.5`, pinned commit `efe5f3e186fc6444570b2415c2043b5a37878de4`)
- License: MIT (redistributed as `OPENHOUSE-LICENSE.txt` beside `lh.dll`)
- Usage: Built from source as `lh.dll` and linked by `pib_daemon.exe` to communicate
  with Lighthouse 1.0/2.0 optical receivers and Valve Index Knuckles when SteamVR is
  not running.
- Transitive C++ dependencies built via vcpkg:
  - **Eigen3** (MPL-2.0)
  - **Ceres Solver** (BSD-3-Clause)
  - **hidapi** (GPL-3.0 / BSD-3-Clause / original hidapi license — used under BSD-3-Clause)
  - **nlohmann/json** (MIT)
  - **zlib** (Zlib License)

## Valve OpenVR SDK Headers

- Upstream: <https://github.com/ValveSoftware/openvr> (pinned commit `91825305130f446f82054c1ec3d416321ace0072`, v2.12.14)
- License: BSD-3-Clause (redistributed as `OPENVR-LICENSE.txt` beside `driver_pib_observer`)
- Usage: Header-only declarations (`openvr_capi.h` and `openvr_driver.h`) used by
  `pib_daemon.exe` (dynamically loading the user's installed `openvr_api.dll` at
  runtime) and `driver_pib_observer.dll` (SteamVR server provider ABI). No Valve
  runtime binaries are redistributed.

## ShadowHook 2.0.1

- Path: `headset/third_party/shadowhook/` (Git submodule)
- Packaging repo: <https://github.com/WolalaQAQ/shadowhook-static> (tag `v2.0.1-static.1`, pinned commit `b9168ca49bcf06b74fac95ee161ba44448cc9632`)
- Upstream: <https://github.com/bytedance/android-inline-hook> (`v2.0.1`)
- License: MIT (see `headset/third_party/shadowhook/LICENSE`)
- Usage: Static/object inline-hooking library for the Android ARM64 payloads.
  Includes `xdl` and `linux_syscall_support` under their original MIT/BSD licenses.

## Zygisk Module API (`zygisk.hpp`)

- Path: `headset/zygisk/src/zygisk.hpp`
- Upstream: <https://github.com/topjohnwu/zygisk-module-sample>
- Author: John "topjohnwu" Wu
- License: Permissive (ISC-style, preserved in file header).

## Controller Model & UI Assets

- Paths: `headset/assets/xrshell_assets/`, `headset/assets/vrshell_assets/`,
  `headset/assets/settings_icons/`
- Derived from Valve Index controller geometry and material reference assets for
  in-headset visual interoperability in PICO XRShell, Unity HOME, and Settings.
  Valve and Valve Index are trademarks of Valve Corporation; PICO is a trademark of
  Pico Interactive. This project is independent and not affiliated with or endorsed
  by Valve Corporation or PICO.
