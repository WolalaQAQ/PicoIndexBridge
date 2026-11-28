# 变更记录

[English](CHANGELOG.md) | **简体中文**

## [1.0.0] - 2026-11-29

### 新增功能

- **PICO 原生系统指虎桥接**：内嵌 OpenHouse `liblh` 实现 120 Hz Lighthouse 1.0/2.0 直连解码与 `OpenVR-SpaceSync` Follow-SLAM 对齐；在 XRShell、Unity HOME 与系统设置中呈现可动 3D 指虎模型、分侧电量与 LED 状态，并由追踪服务共享环统一发布位姿。
- **只读 SteamVR 观察驱动（`driver_pib_observer`）**：在 `vrserver` 内通过共享内存直接采集物理指虎原始按键与模拟量输入，不创建虚拟设备，不修改 Valve 原厂或 OpenHouse 驱动；即使 SteamVR Dashboard 打开或游戏占用焦点，快捷键依然随时响应。
- **串流无关的 SteamVR 系统控制**：采用 OpenVR `TrackingUniverseStanding` HMD 对齐与冻结 coast 保护，支持左扳机 + 左触摸板（单击串流菜单 / 双击桌面切换）、右扳机 + 右触摸板（短按呼出 PICO 系统菜单并带指虎射线 / 长按归中）及 `L3 + R3` 性能浮窗。
- **统一的指虎 ⇄ 光学手追热切换**：将原 `VD-PicoEnhance` 的 `PicoHand<->Knuckles` 整合进 PicoIndexBridge，统一覆盖 PICO 原生桌面与 SteamVR 游玩，包含 Virtual Desktop `HANDL`/`HANDR` 手追优先级管理与 `pib_companion` 租约式手追暂停/恢复。
- **独立基站蓝牙电源与托盘控制面板**：通过 Windows WinRT BLE 直接控制 HTC 1.0 / Valve 2.0 基站唤醒与休眠，支持佩戴前预唤醒、退出 SteamVR 时按白名单仅关闭全身 Tracker，以及 .NET 10 WPF 托盘面板（`pib_gui.exe`）。
- **一键安装与迁移脚本**：`install-pico-index-bridge.ps1` 自动安装 PC 端程序、注册 `driver_pib_observer`、刷入两份头显 Magisk 模块、自动迁移清理旧版 `picomixedvr` / `pico_mixedvr_standalone`，并同步共享鉴权密钥。

### 设计说明

- 将追踪 Overlay（`pico_index_bridge_tracking`）与主 Zygisk 模块拆分为两份独立包，确保关闭 Magisk 内置 Zygisk 并使用 ReZygisk 时 Magic Mount 仍可正常挂载。
- PICO 原生桌面默认 `suppress_hand_tracking = false`（虚拟手柄激活本身已抑制手势，省去约 7.5 秒 SNPE 冷重启并避免阻塞视角归中）；SteamVR 游玩期间默认 `steamvr_suppress_hand_tracking = true`，在不注入幽灵手柄的前提下消除游玩时的重影手与误触手势。
- 虚拟手柄释放时主动查询并还原系统底层活跃输入设备，避免切回裸手时误回落到已连接的实体 PICO 手柄。

### 注意事项

- 已在 PICO 4 Pro（PICO OS 5.13.7、Magisk + ReZygisk、SELinux Enforcing）与 Windows 10/11 x64 上实机验证。
- 重启前请确保同一版本的两份头显 Magisk 模块（`PicoIndexBridge-magisk-v1.0.0.zip` 与 `PicoIndexBridge-tracking-magisk-v1.0.0.zip`）均已刷入。
