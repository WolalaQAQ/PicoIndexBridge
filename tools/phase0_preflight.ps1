param(
    [string]$AdbPath = ""
)
$ErrorActionPreference = "Continue"

if (-not $AdbPath) {
    $cmd = Get-Command adb.exe -ErrorAction SilentlyContinue
    if ($cmd) {
        $AdbPath = $cmd.Source
    } else {
        $AdbPath = Join-Path $env:USERPROFILE ".cache\pico-android\sdk\platform-tools\adb.exe"
    }
}

$Root = Split-Path -Parent (Split-Path -Parent $MyInvocation.MyCommand.Path)
$DaemonExe = "$Root\pc\build\pib_daemon.exe"

Write-Host "=========================================================="
Write-Host "  PicoIndexBridge Phase 0 Read-Only Preflight Check"
Write-Host "=========================================================="

Write-Host "`n[1/3] PC Auto-Discovery & Live Environment (Read-Only)"
if (Test-Path $DaemonExe) {
    & $DaemonExe --status-only
} else {
    Write-Warning "pib_daemon.exe not built yet ($DaemonExe). Run tools\build_all.ps1 first."
}

Write-Host "`n[2/3] SteamVR powerOffOnExit Check (Read-Only)"
$steamPath = (Get-ItemProperty -Path 'HKCU:\Software\Valve\Steam' -Name 'SteamPath' -ErrorAction SilentlyContinue).SteamPath
$steamCandidates = @()
if ($steamPath) { $steamCandidates += (Join-Path $steamPath 'config\steamvr.vrsettings') }
$steamCandidates += 'C:\Program Files (x86)\Steam\config\steamvr.vrsettings'
$steamCandidates += 'C:\Program Files\Steam\config\steamvr.vrsettings'
$steamCfg = $steamCandidates | Where-Object { Test-Path $_ } | Select-Object -First 1
if ($steamCfg) {
    $j = Get-Content $steamCfg -Raw | ConvertFrom-Json
    $po = $null
    if ($j.PSObject.Properties['power'] -and $j.power -and $j.power.PSObject.Properties['powerOffOnExit']) {
        $po = $j.power.powerOffOnExit
    }
    if ($null -eq $po) {
        Write-Host "  steamvr.vrsettings power.powerOffOnExit = <unset> (SteamVR/OpenHouse v1.0.4 default: true)"
    } else {
        Write-Host "  steamvr.vrsettings power.powerOffOnExit = $po"
    }
    if ($null -eq $po -or $po -eq $true) {
        Write-Host "  [NOTE] OpenHouse v1.0.4 powers off all Lighthouse devices in EnterStandby() unless power.powerOffOnExit=false or LH_NO_POWER_OFF_ON_EXIT=1."
        Write-Host "         For seamless SteamVR -> PICO OS handoff, disable SteamVR 'Turn off controllers when SteamVR exits' (or set LH_NO_POWER_OFF_ON_EXIT=1) so pib_daemon selectively powers off only body trackers."
    }
}

Write-Host "`n[3/3] Headset ADB Read-Only Runtime Inspection"
if (-not (Test-Path $AdbPath)) {
    Write-Warning "adb.exe not found at $AdbPath"
    exit 0
}
$devs = & $AdbPath devices | Select-String "\tdevice$"
if (-not $devs) {
    Write-Host "  No ADB headset currently connected. Connect PICO 4 Pro over USB/Wi-Fi ADB and rerun this script."
    exit 0
}

Write-Host "  Device connected:" $devs.Line
$osVer = (& $AdbPath shell getprop ro.pui.version 2>$null).Trim()
$fp = (& $AdbPath shell getprop ro.build.fingerprint 2>$null).Trim()
$selinux = (& $AdbPath shell getenforce 2>$null).Trim()
$diffHome = (& $AdbPath shell getprop persist.pico.diffhomekey 2>$null).Trim()
$ipLine = (& $AdbPath shell ip -4 addr show wlan0 2>$null | Select-String "inet ")

Write-Host "  PICO OS Version : $osVer"
Write-Host "  Fingerprint     : $fp"
Write-Host "  SELinux         : $selinux"
Write-Host "  diffhomekey     : $diffHome"
Write-Host "  Headset Wi-Fi   : $($ipLine.Line.Trim())"

$rtPs = & $AdbPath shell "su -c 'ps -A -Z | grep openxr_runtime'" 2>$null
Write-Host "  openxr_runtime  : $rtPs"

$rtPid = (& $AdbPath shell "su -c 'pidof com.pico.xr.openxr_runtime'" 2>$null).Trim()
if ($rtPid) {
    Write-Host "  Mapped PXR libs (PID $rtPid):"
    $mapsCmd = "grep -E 'libpxrinputmanager|libpxrruntime|libtrackingclient|libvirtualinputclient|libpxr_xrsdk_native|libpxrcontroller' /proc/$rtPid/maps | awk '{print `$6}' | sort -u"
    & $AdbPath shell "su -c `"$mapsCmd`"" 2>$null | ForEach-Object {
        Write-Host "    $_"
    }
}

$tokenPresent = (& $AdbPath shell "su -c 'test -s /data/adb/pico_index_bridge/token.txt && echo YES || echo NO'" 2>$null).Trim()
Write-Host "  Bridge token    : $tokenPresent (/data/adb/pico_index_bridge/token.txt)"
$modInstalled = (& $AdbPath shell "su -c 'test -d /data/adb/modules/pico_index_bridge && echo YES || echo NO'" 2>$null).Trim()
Write-Host "  Magisk module   : $modInstalled"
