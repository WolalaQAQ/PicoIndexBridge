<div align="center">

# PicoIndexBridge

**在 PICO 原生系统、SteamVR 系统快捷键与光学手追热切换中无缝使用 Valve Index 指虎控制器。**

[![License: MIT](https://img.shields.io/badge/License-MIT-blue.svg)](LICENSE)
[![Platform: PICO 4 Pro / Windows x64](https://img.shields.io/badge/Platform-PICO%204%20Pro%20%7C%20Windows%20x64-lightgrey)](#使用要求)
[![Latest Release](https://img.shields.io/github/v/release/WolalaQAQ/PicoIndexBridge)](https://github.com/WolalaQAQ/PicoIndexBridge/releases/latest)

[English](README.md) | **简体中文**

[功能一览](#功能一览) · [快速开始](#快速开始) · [按键与热切换](#按键与热切换) · [配置说明](#配置说明) · [架构概览](#架构概览) · [从源码构建](#从源码构建) · [鸣谢](#鸣谢)

</div>

---

PicoIndexBridge 让你无需启动 SteamVR，就能用 Valve Index 指虎（Knuckles）和头戴 Lighthouse 定位器直接操作 PICO 原生系统（主界面、系统设置、原生应用与串流入口）。进入 SteamVR 后，程序自动让出 USB 接收器并通过极薄的只读观察驱动继续提供通用快捷键与指虎 ⇄ 光学手追热切换，适配 Virtual Desktop、PICO Connect、ALVR 等任意串流软件，同时独立管理 Lighthouse 1.0/2.0 基站蓝牙电源。

已在 **PICO 4 Pro**（PICO OS 5.13.7、Android 10、Magisk + ReZygisk、SELinux Enforcing）与 **Windows 10/11 x64**（`YusufOzmen01/openhouse` `liblh`、Valve 原厂与 OpenHouse SteamVR 驱动、HTC 1.0 基站、`OpenVR-SpaceSync`）上完成实机验证。

## 功能一览

### PICO 原生系统直连（无需 SteamVR）
- **Lighthouse 独立解码**：`pib_daemon.exe` 内嵌 OpenHouse `liblh`，在 SteamVR 关闭时直接通过 USB HID 以 120 Hz 解码指虎和头戴 Tracker 位姿与输入。
- **Follow-SLAM 空间对齐**：只读读取本机 `OpenVR-SpaceSync`（**推荐**）或 `OpenVR-SpaceCalibrator`（连续标定，实验性兼容，尚未经过充分实机测试）的头戴安装标定参数，结合头显 SLAM 实时对齐指虎空间。
- **头显端完整指虎模型与电量显示**：在 XRShell、Unity HOME 和系统设置中显示可动 Valve Index 指虎模型（扳机、握持、摇杆、按键联动）、分侧电量百分比及 LED 状态。
- **原装 PICO 手柄共存**：拿起实体 PICO 手柄时自动礼让，不会出现双幽灵手柄。

### SteamVR 协同与通用系统快捷键
- **无缝 USB 交接**：检测到 `vrserver.exe` 启动立即释放 USB 接收器与虚拟手柄；SteamVR 退出后自动接回，并按白名单仅关闭腰腿等全身 Tracker，保留头戴 Tracker 与双指虎继续操作 PICO 系统。
- **只读 SteamVR 观察驱动（`driver_pib_observer`）**：在 `vrserver` 内部只读采集真指虎原始按键与摇杆/触摸板状态，不创建虚拟设备，不修改 Valve 原厂或 OpenHouse 驱动。即使 SteamVR Dashboard 打开或 VR 游戏占用输入焦点，所有快捷键依然稳定响应。
- **串流无关的 Standing HMD 对齐**：在 SteamVR 中呼出 PICO 系统菜单或串流客户端菜单时，基于标准 OpenVR `TrackingUniverseStanding` HMD 位姿（含 HMD 冻结 coast 保护）对齐射线，不耦合 Virtual Desktop 或 SpaceSync 私有接口。

### 指虎 ⇄ 光学手追自动热切换
- **PICO 桌面与 SteamVR 统一接管**：原 `VD-PicoEnhance` 中的独立 `PicoHand<->Knuckles` 模块已整合至此，不再需要维护第二套头显模块与 SteamVR 驱动。
- **自动拿起与放下**：
  - **拿起**：移动指虎的同时触碰同一只指虎的触摸板。
  - **放下**：所有在线指虎松开触摸板并保持静止 **1 秒**（`knuckles_putdown_sec`）。
- **SteamVR 光学手追优先切换**：指虎在线时，`driver_pib_observer` 自动抬高 Virtual Desktop 光学手追虚拟手柄（`HANDL`/`HANDR`）的手部选择优先级；游玩时由 `pib_companion` 按租约暂停系统手追以消除重影手和误触手势，放下指虎 1 秒、断连或租约到期时自动恢复光学手追。

### 基站蓝牙电源与托盘控制面板
- **WinRT BLE 基站自动发现与电源管理**：内置 Windows 蓝牙自动扫描发现附近的 HTC 1.0（`HTC BS*`，结合 Steam `lighthousedb.json` 自动补齐 8 位配对 ID，缺失时可在设置页填写）与 Valve 2.0（`LHB-*`）基站，**无需安装第三方软件**（同时保持兼容 `OVRLighthouseManager`），支持戴头显前拿起指虎自动预唤醒与离开自动休眠。
- **Windows 托盘面板（`pib_gui.exe`）**：通过本机回环 HTTP（`127.0.0.1:29756`）查看桥接、头显 6DoF、指虎电量与位姿、基站状态、手动唤醒/休眠（非 SteamVR 状态下手动休眠会一并关闭运行中的指虎与定位器）、免重启配置热生效、设备角色与基站管理开关、GitHub 版本更新检查、一键导出脱敏诊断包及实时日志。

## 使用要求

- **头显**：已 root 且开启 Zygisk（已验证 ReZygisk）的 **PICO 4 Pro**，系统为 **PICO OS 5.13.7**（SELinux Enforcing）。
- **电脑**：Windows 10/11 x64，配备蓝牙（用于基站电源管理，可选）、SteamVR、Valve Index 指虎，以及已在 `OpenVR-SpaceSync`（**推荐**）或 `OpenVR-SpaceCalibrator`（连续标定并保存相对安装变换；实验性兼容，尚未经过充分实机测试）中标定好的头戴 Lighthouse Tracker。
- **托盘 GUI（可选）**：[`pib_gui.exe`](https://dotnet.microsoft.com/download/dotnet/10.0) 需要 .NET 10 Desktop Runtime (x64)；`pib_daemon.exe` 和 `driver_pib_observer.dll` 为原生程序，无外部运行时依赖。
- **ADB**：电脑具备可用的 `adb.exe`，并已在头显上授权 USB 或无线调试及 root 权限。

## 快速开始

1. 从 [Releases](https://github.com/WolalaQAQ/PicoIndexBridge/releases/latest) 下载并解压 `PicoIndexBridge-v<版本号>.zip`。
2. 彻底关闭 **SteamVR**，通过 USB 或无线 ADB 连接头显。
3. 在解压目录打开 PowerShell 并运行：

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\install-pico-index-bridge.ps1
```

安装脚本会自动完成以下步骤：
- 将 `pib_daemon.exe`、`lh.dll`、`pib_gui.exe` 安装到 `%LOCALAPPDATA%\PicoIndexBridge\app\`（保留已有的 `pib_config.json`）。
- 将 `driver_pib_observer` 安装到 `%LOCALAPPDATA%\PicoIndexBridge\driver_pib_observer\` 并通过 `vrpathreg.exe` 注册到 SteamVR（如检测到旧版 `picomixedvr` 会自动注销迁移）。
- 刷入两份头显 Magisk 模块（`PicoIndexBridge-magisk-v*.zip` 与 `PicoIndexBridge-tracking-magisk-v*.zip`），如存在旧版 `pico_mixedvr_standalone` 自动标记移除，自动同步 64 位共享密钥到 `pib_config.json`，并重启一次头显。
- 在开始菜单创建 **PicoIndexBridge** 快捷方式。

头显重启完成后，从开始菜单启动 **PicoIndexBridge**（或运行 `%LOCALAPPDATA%\PicoIndexBridge\app\pib_gui.exe`）即可使用。

### 常用安装参数

| 参数 | 说明 |
|---|---|
| `-Action Status` | 查看 PC 安装状态、SteamVR 观察驱动注册状态及头显模块状态 |
| `-Action Uninstall` | 注销 `driver_pib_observer`、移除 PC 程序（默认保留 `pib_config.json`，加 `-PurgeConfig` 一并清除）并标记卸载头显模块 |
| `-PcOnly` / `-HeadsetOnly` | 仅更新 PC 端或仅刷入头显 Magisk 模块 |
| `-NoReboot` | 刷入头显模块后跳过自动重启 |
| `-Adb <路径>` / `-Serial <设备>` | 手动指定 `adb.exe` 或多设备时的目标序列号 / 无线地址 |
| `-HeadsetIp <IP>` | 首次生成 `pib_config.json` 时手动指定头显局域网 IP |
| `-StartGui` | 安装完成后自动启动托盘控制面板 |

> [!TIP]
> 若希望退出 SteamVR 后无缝回到 PICO 原生桌面操作，请在 SteamVR 中关闭「退出 SteamVR 时关闭控制器」（`power.powerOffOnExit: false`，OpenHouse 也可设置环境变量 `LH_NO_POWER_OFF_ON_EXIT=1`），让 `pib_daemon` 按白名单只关闭全身 Tracker，保留头戴 Tracker 与双指虎。

## 按键与热切换

### PICO 原生系统（SteamVR 未运行）

| Valve Index 按键 | PICO 原生功能 |
|---|---|
| 扳机 / 握持 / 摇杆 / A、B | 直接映射为 PICO 手柄对应按键、轴与触摸 |
| 左手或右手 System（单击） | PICO 左菜单键（三横线） |
| 左手或右手 System（双击） | PICO Home 键（短按） |
| **左扳机 + 左触摸板** | PICO 左菜单键 |
| **右扳机 + 右触摸板**（短按 / 长按） | PICO 主菜单 / 视角归中 |
| 拿起指虎（触碰触摸板并移动，或按下任意按键） | 从光学手追或原装手柄切换至指虎 |
| 放下指虎（松开触摸板并静止 1 秒） | 自动释放虚拟手柄切回 PICO 光学手追（仅在头显已开启手势追踪时生效） |

### SteamVR 中

| Valve Index 组合键 | 作用 |
|---|---|
| **右扳机 + 右触摸板**（短按） | 呼出 PICO 系统菜单，并用指虎射线直接操作 |
| **右扳机 + 右触摸板**（长按 ≥ 0.7 秒） | PICO 视角归中（Recenter） |
| **左扳机 + 左触摸板**（单击） | 触发 Virtual Desktop 长按左菜单键，并用指虎操控其面板 |
| **左扳机 + 左触摸板**（双击） | 切换 Virtual Desktop 的 VR 画面 ⇄ PC 桌面 |
| **左右同时 扳机 + 触摸板** | 立即退出客户端菜单的手柄接管 |
| **左摇杆按下 + 右摇杆按下**（`L3 + R3`，需开启 `steamvr_overlay_pulse`） | 开关 Virtual Desktop 性能监控浮窗 |

> [!NOTE]
> - 在 SteamVR 中开机每只指虎后，请轻触并完全松开一次触摸板，让观察驱动确认松开状态，之后放下静止 1 秒即可自动切回光学手追。
> - 如需在 PICO 设置中配对原装手柄或查看原装手柄电量，请先放下或关闭指虎。

## 配置说明

配置文件位于 `%LOCALAPPDATA%\PicoIndexBridge\app\pib_config.json`（与 `pib_daemon.exe` 同目录），缺省字段会自动从本机 `OVRLighthouseManager`、头戴安装标定与 Steam Lighthouse 配置读取合并。头戴标定解析优先级为 **手动 `mount.override_spacesync: true` → 有效 `SpaceSync` 标定 → 有效 `OpenVR-SpaceCalibrator` 标定**（指定 `head_tracker_serial` 时按精确序列号匹配），并在退出 SteamVR 或热重载配置时自动刷新。

> [!NOTE]
> `OpenVR-SpaceCalibrator` 兼容支持尚未经过充分实机测试，日常使用**推荐优先使用 `OpenVR-SpaceSync`**。

| 配置项 | 默认值 | 说明 |
|---|---|---|
| `token_hex` | *(自动同步)* | 与头显 `/data/adb/pico_index_bridge/token.txt` 一致的 64 位十六进制 HMAC-SHA256 密钥 |
| `headset_ip` | `""` | 头显局域网 IP；留空自动进行多网卡局域网广播发现 |
| `headset_port` | `29755` | 头显端鉴权 UDP 端口（须与头显 `bridge.conf` 一致） |
| `status_port` | `29756` | 本机回环 HTTP 状态接口端口（供 `pib_gui.exe` 使用） |
| `suppress_hand_tracking` | `false` | PICO 原生桌面虚拟手柄激活时是否停掉 `pvrtracking` |
| `steamvr_suppress_hand_tracking` | `true` | SteamVR 游玩拿起指虎时暂停系统手追，放下后自动恢复 |
| `steamvr_overlay_pulse` | `false` | 是否启用 SteamVR 下的 `L3 + R3` 性能浮窗快捷键（仅 Virtual Desktop；残留浮空原厂手柄会自动清理） |
| `auto_release_for_hand_tracking` | `true` | 头显开启手追时，放下指虎静止自动释放虚拟手柄切回裸手 |
| `knuckles_putdown_sec` | `1.0` | 松开触摸板且静止多少秒后切换回手追 |
| `default_main_hand_right` | `true` | 双指虎同时在线时的默认主手 |
| `enable_ble_power` | `true` | 通过 Windows 蓝牙自动唤醒与休眠已管理的 HTC 1.0 / Valve 2.0 基站 |
| `no_pose_grace_sec` | `60` | 丢失头显 6DoF 后的基站需求宽限时长（秒） |
| `bs_sleep_grace_sec` | `180` | 所有 VR 需求结束后延迟多少秒休眠基站 |
| `head_tracker_idle_off_sec` | `120` | 头戴 Tracker 空闲自动关机时长（秒，`0` 关闭） |
| `body_tracker_idle_off_sec` | `300` | 身体 Tracker 在 SteamVR 外的空闲自动关机时长（如充满电后，秒，`0` 关闭） |
| `controller_idle_off_sec` | `300` | 指虎空闲自动关机时长（秒，`0` 关闭） |
| `power_off_body_trackers_on_steamvr_exit` | `true` | 退出 SteamVR 后立即关闭全身 Tracker |
| `auto_power_off_unknown_trackers_on_exit` | `true` | 配置了头戴 Tracker 时，将白名单外的定位器按身体 Tracker 自动关闭 |
| `send_hz` | `120` | PC 向头显推送手柄数据的频率（30–250 Hz） |

## 架构概览

```mermaid
flowchart LR
    subgraph PC["Windows x64 PC"]
        GUI["pib_gui.exe<br/>.NET 10 托盘面板"]
        DAEMON["pib_daemon.exe + lh.dll<br/>liblh · Follow-SLAM · BLE · OpenVR 中继"]
        OBS["driver_pib_observer.dll<br/>只读 SteamVR 观察驱动"]
        GUI <-->|"HTTP 127.0.0.1:29756"| DAEMON
        OBS -->|"共享内存<br/>SteamVrInput.v1"| DAEMON
    end

    subgraph Headset["PICO 4 Pro（Magisk + ReZygisk，SELinux Enforcing）"]
        HOOK["libpib_hook.so<br/>openxr_runtime 二层 Hook"]
        TP["libpib_tracking_proxy.so<br/>追踪 Overlay 共享环"]
        UI["libpib_xrshell / vrshell / settings<br/>3D 指虎模型与电量界面"]
        COMP["pib_companion (root)<br/>127.0.0.1:29756 · 3 秒租约"]
        HOOK --> TP
        HOOK --> UI
        HOOK <-->|"回环 UDP"| COMP
    end

    DAEMON <-->|"HMAC-SHA256 局域网 UDP :29755"| HOOK
```

- **双 Magisk 模块设计**：主模块 `pico_index_bridge` 包含 Zygisk 注入器、运行时载荷、3D 模型资源与 `pib_companion`；追踪 Overlay 模块 `pico_index_bridge_tracking` 不含 `zygisk/` 目录，确保关闭 Magisk 内置 Zygisk 并使用 ReZygisk 时仍能由 Magic Mount 正常挂载 `libpvrtrackingservice.so`。模块内置启动防砖计数，校验失败自动回退原厂文件。
- **租约兜底**：手柄接管与系统手追暂停均带有 2–3 秒短租约，关闭 PC 程序或 Wi-Fi 断开后头显会自动释放虚拟手柄并恢复原有手追状态。

## 从源码构建

### 构建环境
- Visual Studio 2022（MSVC x64 C++20）、CMake 3.22+、Ninja
- [vcpkg](https://github.com/microsoft/vcpkg)（设置 `VCPKG_ROOT`；C++ 依赖通过 `pc/vcpkg.json` 清单模式自动按 OpenHouse 的 `x64-windows-static-avx2` triplet 安装）
- Git Submodule（请使用 `git clone --recursive` 克隆，或运行 `git submodule update --init`）：
  - `third_party/openhouse`（[`YusufOzmen01/openhouse`](https://github.com/YusufOzmen01/openhouse)；支持通过环境变量 `OPENHOUSE_DIR` 覆盖）
  - `headset/third_party/shadowhook`（[`WolalaQAQ/shadowhook-static`](https://github.com/WolalaQAQ/shadowhook-static)，ByteDance ShadowHook `v2.0.1` 静态构建封装）
- [`ValveSoftware/openvr`](https://github.com/ValveSoftware/openvr) 头文件（`v2.12.14`）— CMake 自动按固定 SHA-256 下载校验（可选通过 `PIB_OPENVR_DIR` 或 `OPENVR_ROOT` 指定本地离线目录）
- .NET 10 SDK（构建 `pib_gui.exe`）
- JDK 17 + Android SDK（`ndk;26.1.10909125`、`cmake;3.22.1`、`platforms;android-35`、`build-tools;35.0.0`）

### 构建命令

```powershell
# 1. 构建并测试 PC 守护进程、driver_pib_observer 与单元测试
cmd /c pc\build_pc.cmd

# 2. 构建并自检 Windows 托盘 GUI
pwsh -NoProfile -File pc\gui\build_gui.ps1 -Test

# 3. 构建头显 ARM64 Magisk 模块
pwsh -NoProfile -File headset\build_headset.ps1

# 4. 打包正式 Release 压缩包与校验文件
pwsh -NoProfile -File tools\pack-release.ps1 -OutputPath artifacts\release
```

## 鸣谢

PicoIndexBridge 离不开众多开源 VR 与 Android 社区开发者的贡献，特别感谢以下项目与作者：

- [**OpenHouse**](https://github.com/YusufOzmen01/openhouse)（作者 [Yusuf Ozmen](https://github.com/YusufOzmen01)）：提供开源的 Lighthouse 1.0/2.0 光学追踪与 Valve Index 指虎解码库（`liblh`），使 PICO 原生系统无需 SteamVR 即可直连指虎。
- [**OpenVR-SpaceSync**](https://github.com/shinyflvre/OpenVR-SpaceSync)（作者 [shinyflvre](https://github.com/shinyflvre)）：提供 Follow-SLAM 混合 VR 空间对齐方案及头戴定位器标定配置兼容。
- [**OpenVR-SpaceCalibrator**](https://github.com/pushrax/OpenVR-SpaceCalibrator)（原作者 [pushrax](https://github.com/pushrax)）以及连续标定分支维护者 [bdunderscore](https://github.com/bdunderscore/OpenVR-SpaceCalibrator) 与 [hyblocker](https://github.com/hyblocker/OpenVR-SpaceCalibrator)：开创混合 VR 空间标定生态并提供可复用的头戴相对安装变换格式。
- [**OVR Lighthouse Manager**](https://github.com/kurotu/OVR-Lighthouse-Manager)（作者 [kurotu](https://github.com/kurotu)）：为 Lighthouse 蓝牙基站电源管理提供参考与配置兼容基础。
- [**ShadowHook**](https://github.com/bytedance/android-inline-hook)（字节跳动）、[**Magisk / Zygisk**](https://github.com/topjohnwu/Magisk)（[topjohnwu](https://github.com/topjohnwu)）与 [**Valve OpenVR SDK**](https://github.com/ValveSoftware/openvr)：提供 Android ARM64 inline hook、Zygisk 模块机制及 SteamVR 驱动接口基础。

## 许可与声明

本项目基于 [MIT License](LICENSE) 开源。OpenHouse（`liblh`）、Valve OpenVR SDK 头文件、ShadowHook、Zygisk API 及手柄模型资源的许可说明见 [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)。
