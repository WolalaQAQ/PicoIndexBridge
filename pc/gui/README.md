# PicoIndexBridge 托盘界面

在 Windows 上安装 .NET 10 Desktop Runtime 后，双击 `pc\build\pib_gui.exe` 即可驻留托盘。点击图标打开或隐藏状态面板；也可以用 `pib_gui.exe --show` 直接打开。关闭面板不会停止守护进程。托盘菜单把「仅退出托盘界面」和「退出并停止守护进程」分开。

界面读取同目录 `pib_config.json` 的 `status_port`，默认连接 `127.0.0.1:29756`。若守护进程已运行但接口尚未响应，界面会等待，不会另外启动一个。若守护进程未运行，界面会尝试启动同目录的 `pib_daemon.exe`。

在 `PicoIndexBridge` 根目录构建并自测（需要 .NET 10 SDK）：

```powershell
pwsh -NoProfile -File .\pc\gui\build_gui.ps1 -Test
```

脚本只将 GUI 的 EXE、DLL 和两个运行时文件复制到 `pc\build\`。自测使用模拟 HTTP 响应和隐藏窗口，不启动或停止守护进程。
