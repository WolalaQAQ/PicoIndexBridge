# 变更记录

[English](CHANGELOG.md) | **简体中文**

## [1.0.1] - 2026-11-30

### 新增功能

- **Valve Index 指虎应用与托盘图标**：为 `pib_gui.exe`、状态面板与开始菜单快捷方式新增多分辨率 3D Valve Index 指虎图标（`app.ico`），并将右下角动态托盘图标替换为带状态灯与外圈的指虎剪影。
- **图形化设置界面**：托盘菜单新增「设置…」、状态面板新增「设置」按钮，可在图形窗口直接配置开机自启、头显 IP/端口、配对密钥、SteamVR 与原生手追压制、放下静止时长及基站/定位器电源倒计时；保存时无损保留 `pib_config.json` 中的标定与基站配置，并自动重启守护进程即时生效。
- **单次点击菜单提速**：SteamVR 左扳机 + 左触摸板在 60 ms 预热后立即开始按住菜单键并与双击窗口并行计时，单击打开串流菜单缩短约 470 ms（约 1.26 秒弹出、1.36 秒接管射线，贴近 Virtual Desktop 1200 ms 长按底线），同时加快双击切桌面与单击关闭菜单响应，并将 PICO 原生桌面菜单键单击等待从 320 ms 降至 220 ms。
- **固定 IP 失联自动广播找回**：配置了固定 `headset_ip` 且连续失联 5 秒以上（例如路由器重分配 DHCP 地址）时，守护进程会定期补发局域网广播探测，收到通过 HMAC 校验的头显回包后自动切换到新 IP。
- **中英文双语 GUI 与诊断状态补全**：托盘菜单、状态面板与设置窗口按 Windows 系统语言自动切换中/英文；「运行总览」新增观察驱动在线状态、SteamVR 接管模式、头显焦点与手追压制显示；托盘日志移至 `%LOCALAPPDATA%\PicoIndexBridge\logs\`。

### 设计说明

- 将菜单长按计时与双击等待窗口重叠，在不牺牲双击切桌面识别的前提下消除了 320 ms 串行等待；检测到双击时插入 50 ms 释放间隔，确保第二次按下稳定落在 Virtual Desktop 的 500 ms 双击判定窗口内。
- 设置窗口以 `JsonObject` 局部更新 `pib_config.json`，避免覆盖空间标定、基站 MAC 与手柄偏移等高级字段，并在底部保留「高级 JSON」入口。

### 注意事项

- 头显端原生模块代码与 `v1.0.0` 一致；头显已安装 `v1.0.0` 的用户可直接执行 `install-pico-index-bridge.ps1 -PcOnly` 仅升级 PC 端，无需重启头显。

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
