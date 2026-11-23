# Changelog / 变更记录

## [1.0.0] - 2026-11-23

### Features

- PC: 120 Hz pose and input forwarding, SteamVR HID handoff, and BLE power control for Lighthouse base stations.
- PC: Pre-wake Lighthouse when a controller or head tracker becomes active, use a 60-second pose-loss grace and 180-second base-station sleep grace, and expose status and controls over loopback HTTP.
- Windows tray: View the bridge, headset, controllers, Lighthouse status, and logs without keeping a window open.
- Headset: Clock-correct controller shared memory, per-hand input sharing, and articulated Knuckles with independent battery and LED states in XRShell and Unity HOME.
- PC 端：以 120 Hz 透传位姿与输入，支持 SteamVR HID 交接与 Lighthouse 基站 BLE 电源控制。
- PC 端：指虎或头戴 Tracker 可在佩戴前预唤醒基站；失去位姿后默认宽限 60 秒，基站休眠另有 180 秒倒计时。状态与控制接口仅监听本机回环。
- Windows 托盘：按需打开面板，查看桥接状态、头显、指虎、基站和日志。
- 头显端：修正控制器共享内存的时钟，分别发布左右手输入；XRShell 和 Unity HOME 显示可动 Knuckles，并分别显示电量与 LED 状态。

### Design Rationale

- Unity HOME uses Valve's diffuse atlas and removes the original controller's Fresnel tint only on the replacement material. Animation reads pre-routing inputs so the right System press moves the right key, not the left one.
- Unity HOME 使用 Valve 漫反射图集，只在替换模型的材质副本上关闭原厂边缘光。动画读取路由前的输入，避免右 System 键带动左侧模型。

### Notes & Caveats

- The headset integration targets PICO OS 5.13.7. Unity HOME retains stock rendering if the expected Unity runtime is unavailable.
- 头显模块针对 PICO OS 5.13.7；Unity 运行时不匹配时保留原厂模型。
