# 变更记录

[English](CHANGELOG.md) | **简体中文**

## [1.0.6] - 2026-12-05

### 更新与依赖升级

- **OpenHouse `liblh` 升级至 `v1.0.5`**（`third_party/openhouse` 子模块锁定 `efe5f3e186fc6444570b2415c2043b5a37878de4`）：
  - 将随包内置的独立追踪库 `lh.dll` 由 OpenHouse `v1.0.4` 升级至 `v1.0.5`，在脱离 SteamVR 直连时同步获得 OpenHouse 1.0.5 的追踪精度改进、低延迟与降丢包优化、Doorman 10 设备与中继器新固件兼容及 Valve Index 内置 Radio 支持。
  - 已验证与 OpenHouse `v1.0.5` SteamVR 驱动完全兼容。
- **构建与依赖可复现化**：
  - 将内置的 ShadowHook 2.0.1 源码迁移为 `headset/third_party/shadowhook` Git 子模块（`v2.0.1-static.1`），PC 端 C++ 依赖切换为 `pc/vcpkg.json` 清单模式，并在 CMake 配置阶段自动获取锁定版本的 Valve OpenVR SDK 头文件。

### 注意事项

- 头显端原生载荷（各 `.so` 与 Zygisk 加载器）与 `v1.0.5` 完全一致。头显端已安装 `v1.0.5` 的用户可直接执行 `install-pico-index-bridge.ps1 -PcOnly` 仅升级 PC 端（无需重启头显）。

## [1.0.5] - 2026-12-04

### 修复与加固

- **ReZygisk 非 USAP 路径 ABI 兼容（Zygisk 内存暂存重构）**：
  - 将 `headset/zygisk/src/module.cpp` 的载荷暂存由跨特化 FD 传递与 `api->exemptFd()` 重构为内存暂存（`O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK`、普通文件与 16 MiB 上限及精确长度 EOF 校验、立即关闭 FD；`postAppSpecialize` 内经 `mkostemp(..., O_CLOEXEC)` + `fchmod(0700)` + `rename()` 原子落盘并全路径释放）。
  - 修复在 ReZygisk（`v1.0.0` / `515-333d423` 及 `main`）非 USAP 启动路径下，因 ReZygisk `void api_exempt_fd(int)` ABI 差异导致偶数 FD 被误判失败、跳过注入的问题。
- **加载器与打包加固**：
  - 改为先读入局部缓冲并通过完整无截断的 64 位十六进制校验后再发布认证密钥，避免读失败残留半截前缀；超长 `bridge.conf` 直接拒绝不再截断解析。
  - 在 `customize.sh` 与 `service.sh` 中为 `$MODPATH/config/token.txt` 显式设置 `u:object_r:system_file:s0` 标签以兼容 SELinux Enforcing。
  - `killswitch` 遇非 `ENOENT` 查询错误改为 fail-closed；传入超长 `app_data_dir` 直接拒绝不再静默回退至 user 0；`__loader_dlopen` 回退期间保留原始 `dlerror()`；补全 `api_`/`env_`/`is_child_zygote` 守卫，并在 `headset/build_headset.ps1` 打包前强制校验 4 个载荷 `.so` 均不超过 16 MiB。

### 注意事项

- 本次更新涉及头显端 Zygisk 加载器（`zygisk/arm64-v8a.so`），升级头显模块后需重启一次头显使其生效。
- PC 端守护进程、SteamVR 观察驱动与托盘 GUI 功能与 `v1.0.4` 一致。
- 已在 PICO 4 Pro / PICO OS 5.13.7（SELinux Enforcing）与 ReZygisk `v1.0.0 (515-333d423-release)` 上验证：全部 4 个目标进程（`com.pico.xr.openxr_runtime`、`com.picoxr.xrshell`、`com.pvr.vrshell`、`com.picovr.settings`）均正常内存暂存并完成初始化，零 SELinux 拒绝。

## [1.0.4] - 2026-12-04

### 新增功能

- **实验性兼容 `OpenVR-SpaceCalibrator` 头戴安装标定**：
  - 新增只读读取 `HKCU\Software\Classes\Local Settings\Software\OpenVR-SpaceCalibrator`（`Config`）中的连续标定相对变换（兼容 `hyblocker/OpenVR-SpaceCalibrator` v1.5.x 格式），支持标准（`target=lighthouse`）与反向（`reference=lighthouse`）配置及尺度换算。
  - 头戴标定解析优先级统一为 **手动 `mount.override_spacesync: true` → 有效 `SpaceSync` 标定 → 有效 `OpenVR-SpaceCalibrator` 标定**（指定 `head_tracker_serial` 时按精确序列号匹配），并在退出 SteamVR 时自动刷新头戴标定与 SteamVR 设备角色。
  - 状态接口（`align.mount_source`、`align.mount_spacecal_uncalibrated`）、托盘状态面板、设置窗口与脱敏诊断导出同步支持展示标定来源（`SpaceSync` / `SpaceCalibrator` / `手动`），并在检测到 `SpaceCalibrator` 尚未保存相对标定时给出明确引导。
- **OpenHouse Git Submodule 化与许可随包分发**：
  - 将 `YusufOzmen01/openhouse`（`liblh`，锁定 `v1.0.4`）迁入仓库 `third_party/openhouse` Git Submodule，统一本地构建与 GitHub Actions 版本来源，并在发布包 `pc/lh.dll` 同目录随附 `pc/OPENHOUSE-LICENSE.txt`。
  - 在中英文 README 中补充社区开源项目与开发者鸣谢章节。

### 修复与加固

- 拒绝缺少 `rel_q*`/`rel_t*` 的不完整 `SpaceSync` 配置，避免误退化为零偏移单位变换或遮蔽有效的 `SpaceCalibrator` 标定。
- 对 `SpaceCalibrator` 自动识别补充正向头显/定位器模型校验，拒绝非法或越界 `scale` 与异常手动标定参数，并在注册表瞬时读取异常（支持 `ERROR_MORE_DATA` 重试）或目录扫描失败时保留既有有效标定与角色缓存。

### 注意事项

- **`OpenVR-SpaceCalibrator` 兼容支持为实验性功能，尚未经过充分实机测试，日常使用仍推荐优先使用 `OpenVR-SpaceSync`。**
- 头显端原生模块与 `v1.0.2` / `v1.0.3` 一致，已在头显安装 `v1.0.2` 或 `v1.0.3` 的用户可直接运行 `install-pico-index-bridge.ps1 -PcOnly` 仅升级 PC 端（无需重启头显）。

## [1.0.3] - 2026-12-03

### 新增功能

- **原生 Windows 蓝牙基站自动发现与详细信息展示**：
  - 无需安装 `OVRLighthouseManager`，即可通过 Windows WinRT 蓝牙自动发现附近的 Lighthouse 1.0（`HTC BS…`）与 2.0（`LHB-…`）基站，同时继续兼容已有 `OVRLighthouseManager` 配置。
  - 自动从 Steam `lighthousedb.json` 及 `liblh` 实时光学追踪中补齐 1.0 基站的 8 位配对 ID 与通道（1.0 显示 `A`/`B`/`C`，2.0 显示 `1`–`16`），并在状态面板与设置窗口清晰展示基站版本（1.0 / 2.0）、8 位 ID 与通道。
  - 设置窗口新增「扫描附近基站」（`POST /api/ble/scan/<instance_id>`）、命令行新增 `--scan-ble`，并支持在设置页直接编辑 1.0 基站的 8 位 ID；未在本机 SteamVR 中出现过的附近 2.0 基站仅列出供手动勾选，避免误控邻近环境的基站。
- **配置热重载与设备/基站图形化管理**：
  - 设置窗口保存电源倒计时、手追开关、定位器角色及基站管理开关时，通过 `POST /api/reload` 在线热生效而无需中断追踪；仅在修改网络、端口或数据库路径时自动重启守护进程。
  - 设置窗口新增头戴定位器选择（支持自动跟随 SpaceSync）、身体定位器勾选列表及逐台基站管理开关。
- **版本更新检查与一键脱敏诊断导出**：
  - 状态面板与托盘菜单支持检测 GitHub 最新正式版本并一键前往发布页。
  - 状态面板新增「导出诊断包」，自动打包 `summary.txt`、`pib_config.sanitized.json`、`status.sanitized.json`、`daemon_logs.txt`、`pib_gui.log` 及过滤后的 `vrserver_pib.txt`，并对密钥、内网 IP、MAC 地址、硬件序列号与本机用户路径自动脱敏。

### 设计说明

- 将 WinRT 蓝牙广播扫描与带超时保护的已配对设备枚举放在独立扫描线程中执行，使扫描期间 `/api/status` 轮询与退出指令保持即时响应；按基站世代过滤 Steam `lighthousedb.json` 记录可避免 2.0 序列号与 1.0 尾号发生碰撞，并避免自动控制陌生 2.0 基站。
- 将可热重载的运行参数与需要重启的网络/路径参数分离，并结合守护进程实例归属校验与配置文件 SHA-256 核对，使设置修改在不打断当前 VR 会话的前提下安全生效。

### 注意事项

- 头显端原生模块与 `v1.0.2` 一致，已在头显安装 `v1.0.2` 的用户可直接运行 `install-pico-index-bridge.ps1 -PcOnly` 仅升级 PC 端（无需重启头显）。

## [1.0.2] - 2026-12-02

### 新增功能

- **彻底消除 SteamVR 快捷键残影与浮空原厂手柄**：
  - `右扳机 + 右触摸板`（PICO 系统菜单 / 归中）改用独立 Home 按键标志（`PIB_FLAG_HOME_KEY`，兼容旧版头显模块自动回退），按住阶段不再向串流软件注入虚拟手柄，且系统菜单阶段仅对 PICO 系统界面可见（`PIB_FLAG_SYSTEM_UI_ONLY`）。
  - `driver_pib_observer.dll` 新增僵尸手柄清理：当指虎持续在线且 Valve `driver_oculus.dll` 在切换串流菜单（`左触摸板 + 左扳机`）或 `L3 + R3` 后遗留停更超过 500 ms 的悬空手柄时，自动通过其所属 `vrserver` 宿主补发断开位姿。
  - SteamVR 下 `L3 + R3` 性能浮窗快捷键（`steamvr_overlay_pulse`）默认改为关闭，可在设置窗口按需开启，避免游戏内误触。
- **手动休眠基站同步关闭运行中的基站设备**：在托盘菜单或状态面板点击「休眠基站」时，非 SteamVR 状态下会立即向所有在线且未充电的指虎、头戴定位器与身体定位器发送关机指令（含单设备独立 20 秒重试与基站停转冷却保护），同时通过蓝牙休眠受管基站。
- **充电、空闲与外部唤醒电源管理升级**：
  - 充满电或拔掉充电线后不再误唤醒基站或抢占 PICO 系统焦点，直到实际拿起或触碰指虎。
  - 即使基站已休眠或未启用蓝牙管理，头戴定位器、身体定位器与指虎均会按各自空闲时长独立关机；PICO 原生桌面下误开的身体定位器也会自动空闲关机。
  - 新增光学扫频唤醒同步（支持 HTC 1.0 与 Valve 2.0）及 Valve 2.0 蓝牙开机回读，外部唤醒基站时面板与状态机自动对齐，且收纳遮挡设备不会中断休眠倒计时。
- **暖暗色调界面重构与统一指虎图标**：状态面板、设置窗口、托盘图标与多分辨率 `app.ico` 统一为暖暗灰底色搭配陶土橙点缀与高对比度指虎剪影；设置窗口新增 `L3 + R3` 性能浮窗开关，状态面板补充未标定提示。
- **通用兼容性与安装脚本加固**：新生成的配置文件不再固化硬件序列号以保持动态发现；头显端实时读取系统手追开关（未开启或未知时保持关闭，避免未开手追的用户放下指虎后掉入头控模式）；修复 PowerShell 5.1/7 卸载转义、预检顺序与密钥同步问题。

### 设计说明

- Valve 官方 `driver_oculus.dll` 在手柄断开时会先将内部连接标志置为 `false`，再检查 `IsActivated() && IsConnected()`，导致跳过最后一次 `TrackedDevicePoseUpdated` 上报并把手柄冻结在半空中。由于 `vrserver.exe` 会拒绝跨驱动的位姿上报，`driver_pib_observer` 通过挂钩 `vrserver` 自身的 `IVRServerDriverHost` 位姿槽记录真实宿主指针与更新代数，并在指虎在线时对已停更的 `oculus` 手柄原子补发断开位姿。
- 手动唤醒/休眠请求引入单调递增代数与逐设备重试状态，确保连续切换唤醒与休眠时旧的异步蓝牙回执不会覆盖新意图，单个设备关机被拒也不会消耗其他设备的重试机会。

### 注意事项

- 本版本同时更新了 PC 端（`pib_daemon.exe`、`pib_gui.exe`、`driver_pib_observer.dll`）与头显 Magisk 模块（`v1.0.2`）。请先关闭 SteamVR 再运行 `install-pico-index-bridge.ps1` 完成双端更新。
- SteamVR 运行期间 USB 接收器归 SteamVR 独占，此时点击「休眠基站」仅通过蓝牙休眠基站，面板会提示需退出 SteamVR 后才能由 Bridge 关闭指虎与定位器。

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
