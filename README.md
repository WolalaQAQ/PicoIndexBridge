# PicoIndexBridge

使用 Valve Index 指虎控制器与 Lighthouse 头戴 Tracker 直接操作 PICO 4 Pro 原生系统（主界面、系统设置、原生应用及 Virtual Desktop 入口），无需启动 SteamVR 或 Virtual Desktop 串流，并支持与 SteamVR、HTC 1.0/Valve 2.0 基站电源和全身追踪器的无缝协同。

已在 PICO 4 Pro（PICO OS 5.13.7、Android 10、Magisk + ReZygisk、SELinux Enforcing）与 Windows PC（`YusufOzmen01/openhouse` `liblh`、HTC Base Station 1.0、`OpenVR-SpaceSync` 标定配置）上验证手柄位姿和头显 6DoF。

## 工作原理

系统由 PC 守护程序与头显 Magisk/Zygisk 模块两部分组成，通过带 HMAC-SHA256 鉴权的局域网 UDP 通信：

1. **PC 侧（`pib_daemon.exe`）**
   - 内嵌 `openhouse` 的 `liblh` 运行时，在不启动 SteamVR 的情况下直接解码 Lighthouse 1.0/2.0 光电与 2.4 GHz 指虎输入。
   - 只读读取本机 `OpenVR-SpaceSync` 注册表中的头戴刚体偏移（`rel_q`、`rel_t`、`hmdScale`），结合头显回传的 HMD SLAM 位姿运行独立 `Follow SLAM` 空间对齐，并将指虎位姿与按键实时映射到 PICO 4 Pro 坐标系。
   - 通过 Windows 原生 WinRT BLE 直接控制 HTC Base Station 1.0（服务 `0xCB00` / 特征 `0xCB01`）与 Valve Base Station 2.0（特征 `0x1525`）唤醒和休眠，将基站电源与 SteamVR 生命周期解耦。
   - 监测 `vrserver.exe`（SteamVR）启停：SteamVR 启动时立即释放 USB HID 并暂停头显虚拟手柄，将控制权交给原版 `openhouse` + `SpaceSync`；SteamVR 退出后自动接回控制权，按白名单只关闭腰腿等身体 Tracker，保留头戴 Tracker 与双指虎继续操作 PICO 系统，待使用结束进入宽限倒计时后再关闭头戴 Tracker 并休眠基站。

2. **头显侧（主模块与追踪 Overlay）**
   - Zygisk 加载器只在 OpenXR Runtime、XRShell、系统设置和 Unity HOME 进程中加载对应模块。OpenXR Runtime 接入连接、按键、追踪数据、Grip 位姿、主射线手和震动接口。
   - 通过 `libtrackingclient.pxr.so` 读取头显 SLAM 位姿回传 PC，通过 `libvirtualinputclient.so`（`pvrVirtualInputSendkey`）触发原生 Home 短按呼出菜单与长按重置视角。
   - 根权限伴随进程 `pib_companion` 仅监听本机回环 `127.0.0.1:29756`，在指虎接管期间通过 `app_process` 临时暂停 `pvrtracking` 手势追踪，并在退出或 2 秒租约到期后自动恢复基线。
   - 安装追踪 Overlay 后，由 `pvrtrackingservice` 统一向应用发布原装 PICO 和指虎位姿。OpenXR Runtime 将指虎位姿交给追踪服务，不再写应用侧共享环。主动操作原装 PICO 手柄会释放指虎租约，并切回原装位姿。
   - XRShell 和 Unity HOME 会为接管的手显示 Knuckles。Unity HOME 使用原版 Valve 漫反射和带枢轴的分件网格；左右手分别更新扳机、摇杆、按键、电量条和 LED。输入超过 100 ms 未刷新时，活动部件归位。

## 目录结构

- `protocol/`：PC 与头显共享的 UDP 协议、HMAC-SHA256 鉴权和头显共享状态布局。
- `pc/`：Windows PC 守护程序源码、CMake 配置与单元测试（`pib_daemon.exe`、`pib_tests.exe`）。
- `headset/`：ARM64 Zygisk 加载器、Layer 2 Hook、伴随进程 `pib_companion`、Binder 助手与 Magisk 打包脚本。
- `tools/`：统一构建脚本 `build_all.ps1` 与只读预检脚本 `phase0_preflight.ps1`。

## 构建与离线测试

```powershell
# 一键编译头显 ARM64 Magisk 模块 + PC 守护程序，并运行全部单元测试与回环集成测试
pwsh -NoProfile -File .\tools\build_all.ps1
```

产物位置：
- 头显主模块：`headset\dist\PicoIndexBridge-magisk-v1.0.0.zip`
- 追踪 Overlay：`headset\dist\PicoIndexBridge-tracking-magisk-v1.0.0.zip`
- PC 守护程序：`pc\build\pib_daemon.exe`（同目录自动复制 `lh.dll`）
- PC 测试程序：`pc\build\pib_tests.exe`

只构建和测试 PC 端可用 `.\pc\build_pc.cmd`。如果旧版 daemon 正在运行，传入独立的构建目录，例如 `.\pc\build_pc.cmd "$env:TEMP\pib-build"`，不会覆盖正在运行的程序。

## 首次实机部署与测试流程

### 1. 只读预检（不修改任何设备状态）

连接头显 ADB 后执行：

```powershell
pwsh -NoProfile -File .\tools\phase0_preflight.ps1
```

核对头显版本为 PICO OS 5.13.7、SELinux 为 `Enforcing`、`com.pico.xr.openxr_runtime` 已映射 `libpxrinputmanager.so`，以及 PC 自动识别出 2 个基站、头戴 Tracker 与 3 个身体 Tracker。

### 2. 安装头显 Magisk 模块

1. 确认 USB ADB 可用。在 Magisk 中依次安装同一构建产出的主模块和追踪 Overlay，再重启一次。Overlay 单独安装，以便 Magisk 在使用 ReZygisk 时也能挂载系统追踪库。
2. 安装脚本会在头显 `/data/adb/pico_index_bridge/token.txt` 生成 32 字节的共享密钥，以 64 个十六进制字符保存。用 ADB 读取该密钥和头显局域网 IP：

```powershell
adb shell "su -c 'cat /data/adb/pico_index_bridge/token.txt'"
adb shell "ip -4 addr show wlan0"
```

### 3. 生成 PC 配置并填入密钥

```powershell
.\pc\build\pib_daemon.exe --init-config .\pib_config.json
```

打开生成的 `pib_config.json`，填入 `token_hex`（与头显 `token.txt` 一致）；若局域网路由器隔离广播，可同时填写 `headset_ip`。

### 4. 配置 SteamVR 退出行为（用于无缝交接）

为了在退出 SteamVR 时由 `pib_daemon` 选择性只关闭腰腿 Tracker 而不把头戴 Tracker 和指虎一并关机，请在 SteamVR 设置中关闭「退出 SteamVR 时关闭控制器」（或为 `openhouse` 设置环境变量 `LH_NO_POWER_OFF_ON_EXIT=1`），并在 `OVR Lighthouse Manager` 中暂停自动休眠，将基站电源统一交由 `pib_daemon` 的引用计数状态机管理。

### 5. 启动守护程序与按阶段验证

```powershell
# 第一阶段可先加 --no-ble 手动确认追踪与按键，稳定后去掉 --no-ble 启用全自动基站唤醒/休眠
.\pc\build\pib_daemon.exe --config .\pib_config.json
```

推荐按顺序验证：
1. **常驻待机**：不打开指虎，确认基站保持休眠，头显手势追踪与原装 PICO 手柄完全不受影响。
2. **开机接管**：打开双 Index 指虎与头戴 Tracker，观察基站自动唤醒、对齐残差收敛至毫米级，并确认系统射线及下表中的按键响应正常。
3. **无双影进入 SteamVR**：用指虎打开 Virtual Desktop 并启动 SteamVR，确认 `pib_daemon` 日志打印释放 HID，SteamVR 内正常进入 `openhouse` + `SpaceSync` 且无双控制器冲突。
4. **退出 SteamVR 返回原生系统**：关闭 SteamVR，确认腰腿身体 Tracker 自动关机，头戴 Tracker 与指虎保持在线并恢复 PICO 系统操控。
5. **先开设备再戴头显**：指虎或头戴 Tracker 新上线，或已在线设备产生新的按键或动作时，可以预唤醒基站。头显尚未取得位姿时，预唤醒不会启用虚拟手柄；若没有新的活动，基站在 `bs_sleep_grace_sec`（默认 180 秒）后休眠。
6. **结束后自动收尾**：SteamVR 未运行时，头显连续无有效位姿达到 `no_pose_grace_sec`（默认 60 秒）后，基站进入 180 秒休眠倒计时，头戴 Tracker 进入自己的倒计时（默认 120 秒）。指虎独立按 `controller_idle_off_sec`（默认 300 秒）判断空闲。`[PWR]` 记录倒计时原因，`[BLE]` 记录逐站写入结果。

守护进程的状态接口只监听本机回环地址。默认用 `GET http://127.0.0.1:29756/api/status` 查看状态；`pib_config.json` 中的 `status_port` 可更改端口，设为 `0` 可禁用接口。

### Windows 托盘状态面板

启动 `pc\build\pib_gui.exe` 后，从系统托盘打开面板即可查看头显、指虎、基站和最近的日志。关闭面板只会隐藏窗口，不会停止守护进程。安装与构建方法见[托盘界面说明](pc/gui/README.md)。

### 键位映射与常用调优

以下映射需要 PC 守护程序和头显模块都更新。

| Valve Index 指虎 | PICO 4 Pro 原生系统映射 |
| --- | --- |
| 扳机（模拟 + 点击） | 确认 / 射线点击 |
| 握持压力（Grip） | 侧键握持；仅使用背部压力，不靠手指弯曲 |
| 摇杆（X/Y + 按下） | 页面滚动 / 摇杆点击 |
| A / B（左为 X / Y） | 确认 / 返回等常规按键 |
| 单独按压或轻触触控板 | 不触发 Home |
| 同一只手握紧 Grip 并用力按住触控板 | 约 200 ms 后开始持续按住 Home；保持到原生重置视角圆环完成 |
| 左、右 System 键 | 单击打开三横线菜单（松开后等 320 ms），双击打开 Home，长按保留给指虎关机；不绑定截图键 |

如需微调激光射线俯仰角或握持偏移，直接修改 `pib_config.json` 中的 `left_aim_offset`、`right_aim_offset`（默认 `pitch_deg: -35.0`）并重启 `pib_daemon.exe`。

### 紧急回退

追踪服务未通过启动健康检查时，下次启动会跳过 Overlay，使用原厂追踪库。若要手动恢复原厂追踪库，在 Magisk 禁用 **PicoIndexBridge Tracking Overlay** 后重启。若要同时停用 OpenXR Runtime 和 Shell 注入，则两个模块都禁用：

```sh
adb shell "su -c 'touch /data/adb/modules/pico_index_bridge_tracking/disable /data/adb/modules/pico_index_bridge/disable'"
```
