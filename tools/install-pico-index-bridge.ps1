<#
.SYNOPSIS
    Install, inspect, or uninstall PicoIndexBridge on Windows PC and PICO 4 Pro.
.DESCRIPTION
    Installs the PC daemon, tray GUI, and read-only SteamVR observer driver
    (driver_pib_observer), flashes both headset Magisk modules over ADB,
    retires the legacy pico_mixedvr_standalone / driver_picomixedvr package if
    present, and syncs the shared authentication token into pib_config.json.
#>
param(
    [ValidateSet('Install', 'Status', 'Uninstall')]
    [string]$Action = 'Install',
    [string]$InstallDir = (Join-Path $env:LOCALAPPDATA 'PicoIndexBridge\app'),
    [string]$DriverDir = (Join-Path $env:LOCALAPPDATA 'PicoIndexBridge\driver_pib_observer'),
    [string]$Adb,
    [string]$Serial,
    [string]$HeadsetIp,
    [switch]$PcOnly,
    [switch]$HeadsetOnly,
    [switch]$NoReboot,
    [switch]$PurgeConfig,
    [switch]$StartGui
)
$ErrorActionPreference = 'Stop'

function Write-Step([string]$Message) {
    Write-Host "`n==> $Message" -ForegroundColor Cyan
}

function Find-Adb {
    if ($Adb) {
        if (-not (Test-Path -LiteralPath $Adb -PathType Leaf)) { throw "Specified adb.exe not found: $Adb" }
        return (Resolve-Path -LiteralPath $Adb).Path
    }
    $cmd = Get-Command adb.exe -ErrorAction SilentlyContinue
    if ($cmd) { return $cmd.Source }
    foreach ($base in @($env:ANDROID_SDK_ROOT, $env:ANDROID_HOME, (Join-Path $env:USERPROFILE '.cache\pico-android\sdk'))) {
        if (-not $base) { continue }
        $candidate = Join-Path $base 'platform-tools\adb.exe'
        if (Test-Path -LiteralPath $candidate -PathType Leaf) { return $candidate }
    }
    return $null
}

function Find-VrPathReg {
    $vrpathFile = Join-Path $env:LOCALAPPDATA 'openvr\openvrpaths.vrpath'
    if (Test-Path -LiteralPath $vrpathFile -PathType Leaf) {
        try {
            $json = Get-Content -LiteralPath $vrpathFile -Raw -Encoding UTF8 | ConvertFrom-Json
            if ($json.runtime -and $json.runtime.Count -gt 0) {
                $candidate = Join-Path $json.runtime[0] 'bin\win64\vrpathreg.exe'
                if (Test-Path -LiteralPath $candidate -PathType Leaf) { return $candidate }
            }
        } catch {}
    }
    foreach ($fallback in @(
        'C:\Program Files (x86)\Steam\steamapps\common\SteamVR\bin\win64\vrpathreg.exe',
        'C:\Program Files\Steam\steamapps\common\SteamVR\bin\win64\vrpathreg.exe'
    )) {
        if (Test-Path -LiteralPath $fallback -PathType Leaf) { return $fallback }
    }
    return $null
}

function Invoke-Adb([string]$AdbExe, [string[]]$Arguments) {
    $prefix = @()
    if ($Serial) { $prefix = @('-s', $Serial) }
    $out = & $AdbExe @prefix @Arguments 2>&1
    if ($LASTEXITCODE -ne 0) {
        throw "adb $($Arguments -join ' ') failed ($LASTEXITCODE): $($out -join "`n")"
    }
    return $out
}

function Get-RegisteredDrivers([string]$VrPathReg) {
    if (-not $VrPathReg) { return @() }
    $lines = & $VrPathReg show 2>&1
    $drivers = @()
    foreach ($line in $lines) {
        if ($line -match '^\s+(\S+)\s+:\s+(.+?)\s*$') {
            $drivers += [pscustomobject]@{ Name = $Matches[1]; Path = $Matches[2] }
        }
    }
    return $drivers
}

function Stop-PibProcesses {
    foreach ($name in @('pib_gui', 'pib_daemon')) {
        $procs = Get-Process -Name $name -ErrorAction SilentlyContinue
        if ($procs) {
            Write-Host "Stopping running $name..."
            $procs | Stop-Process -Force -ErrorAction SilentlyContinue
            Start-Sleep -Milliseconds 300
        }
    }
}

$bundleRoot = $PSScriptRoot
$pcSource = Join-Path $bundleRoot 'pc'
$driverSource = Join-Path $pcSource 'driver_pib_observer'
$headsetSource = Join-Path $bundleRoot 'headset'
$vrPathReg = Find-VrPathReg

if ($Action -eq 'Status') {
    Write-Step 'PicoIndexBridge Status'
    Write-Host "  PC app directory : $InstallDir (exists=$(Test-Path -LiteralPath (Join-Path $InstallDir 'pib_daemon.exe')))"
    Write-Host "  PC config        : $(Join-Path $InstallDir 'pib_config.json') (exists=$(Test-Path -LiteralPath (Join-Path $InstallDir 'pib_config.json')))"
    Write-Host "  Observer driver  : $DriverDir (exists=$(Test-Path -LiteralPath (Join-Path $DriverDir 'bin\win64\driver_pib_observer.dll')))"
    if ($vrPathReg) {
        $reg = Get-RegisteredDrivers $vrPathReg
        $obs = $reg | Where-Object { $_.Name -eq 'pib_observer' }
        $legacy = $reg | Where-Object { $_.Name -eq 'picomixedvr' }
        Write-Host "  SteamVR observer : $(if ($obs) { "registered ($($obs.Path))" } else { 'not registered' })"
        if ($legacy) {
            Write-Host "  Legacy driver    : picomixedvr still registered ($($legacy.Path)); run Install to migrate." -ForegroundColor Yellow
        }
    } else {
        Write-Host '  SteamVR          : vrpathreg.exe not found'
    }
    $adbExe = Find-Adb
    if ($adbExe) {
        try {
            $devs = & $adbExe devices 2>$null | Select-String '\tdevice$'
            if ($devs) {
                $mods = (Invoke-Adb $adbExe @('shell', "su -c 'ls /data/adb/modules 2>/dev/null'")) -join ' '
                Write-Host "  Headset main     : $(if ($mods -match '\bpico_index_bridge\b') { 'installed' } else { 'not installed' })"
                Write-Host "  Headset tracking : $(if ($mods -match '\bpico_index_bridge_tracking\b') { 'installed' } else { 'not installed' })"
                if ($mods -match '\bpico_mixedvr_standalone\b') {
                    Write-Host '  Legacy headset   : pico_mixedvr_standalone present (Install retires it cleanly).' -ForegroundColor Yellow
                }
            }
        } catch {}
    }
    exit 0
}

if ($Action -eq 'Uninstall') {
    if (-not $HeadsetOnly) {
        if (Get-Process -Name 'vrserver' -ErrorAction SilentlyContinue) {
            throw 'SteamVR (vrserver.exe) is running. Close SteamVR before uninstalling driver_pib_observer.'
        }
        Write-Step 'Removing PC binaries and unregistering SteamVR observer driver'
        Stop-PibProcesses
        if ($vrPathReg) {
            foreach ($d in (Get-RegisteredDrivers $vrPathReg | Where-Object { $_.Name -eq 'pib_observer' })) {
                & $vrPathReg removedriver $d.Path | Out-Null
                Write-Host "  Unregistered SteamVR driver: $($d.Path)"
            }
        }
        if (Test-Path -LiteralPath $DriverDir) {
            Remove-Item -LiteralPath $DriverDir -Recurse -Force
        }
        if (Test-Path -LiteralPath $InstallDir) {
            foreach ($f in @('pib_daemon.exe', 'lh.dll', 'pib_gui.exe', 'pib_gui.dll', 'pib_gui.deps.json', 'pib_gui.runtimeconfig.json')) {
                $p = Join-Path $InstallDir $f
                if (Test-Path -LiteralPath $p) { Remove-Item -LiteralPath $p -Force }
            }
            if ($PurgeConfig) {
                $cfg = Join-Path $InstallDir 'pib_config.json'
                if (Test-Path -LiteralPath $cfg) { Remove-Item -LiteralPath $cfg -Force }
            }
        }
        $shortcut = Join-Path $env:APPDATA 'Microsoft\Windows\Start Menu\Programs\PicoIndexBridge.lnk'
        if (Test-Path -LiteralPath $shortcut) { Remove-Item -LiteralPath $shortcut -Force }
        Remove-ItemProperty -Path 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Run' -Name 'PicoIndexBridge' -ErrorAction SilentlyContinue
    }
    if (-not $PcOnly) {
        $adbExe = Find-Adb
        if (-not $adbExe) { throw 'adb.exe not found. Pass -Adb <path> or use -PcOnly.' }
        Write-Step 'Marking headset Magisk modules for removal'
        Invoke-Adb $adbExe @('shell', 'su -c ''for m in pico_index_bridge pico_index_bridge_tracking; do [ -d /data/adb/modules/$m ] && touch /data/adb/modules/$m/remove; done''') | Out-Null
        if (-not $NoReboot) {
            Write-Host 'Rebooting headset so Magisk removes the modules...'
            Invoke-Adb $adbExe @('reboot') | Out-Null
        } else {
            Write-Host 'Skipped reboot (-NoReboot). Reboot the headset to finish removal.'
        }
    }
    Write-Host "`nUninstall completed." -ForegroundColor Green
    exit 0
}

# ---- Install ----
if ($PcOnly -and $HeadsetOnly) { throw 'Cannot combine -PcOnly and -HeadsetOnly.' }

# Read-only preflight checks run BEFORE stopping processes or modifying the PC installation.
$adbExe = $null
$mainZip = $null
$trackingZip = $null
if (-not $PcOnly) {
    $adbExe = Find-Adb
    if (-not $adbExe) { throw 'adb.exe not found. Install Android platform-tools, pass -Adb <path>, or use -PcOnly.' }

    $mainZip = Get-ChildItem -LiteralPath $headsetSource -Filter 'PicoIndexBridge-magisk-*.zip' -File | Select-Object -First 1
    $trackingZip = Get-ChildItem -LiteralPath $headsetSource -Filter 'PicoIndexBridge-tracking-magisk-*.zip' -File | Select-Object -First 1
    if (-not $mainZip -or -not $trackingZip) {
        throw "Headset Magisk ZIPs not found in $headsetSource"
    }

    Write-Step 'Checking ADB connection and Magisk root access on headset'
    $devList = @(& $adbExe devices | Select-String '\tdevice$')
    if ($devList.Count -eq 0) { throw 'No authorized ADB headset detected. Connect headset via USB or wireless ADB.' }
    if ($devList.Count -gt 1 -and -not $Serial) {
        throw "Multiple ADB devices detected; specify -Serial <id>:`n$($devList -join "`n")"
    }
    $rootId = ((& $adbExe @(if ($Serial) { '-s', $Serial }) shell "su -c id" 2>&1) -join ' ').Trim()
    if ($LASTEXITCODE -ne 0 -or $rootId -notmatch 'uid=0') {
        throw "ADB shell does not have Magisk root access ($rootId). Open Magisk Manager on the headset and grant Superuser to Shell (UID 2000), then re-run."
    }
    $puiVer = ((Invoke-Adb $adbExe @('shell', 'getprop ro.pui.version')) -join '').Trim()
    if ($puiVer -and $puiVer -ne '5.13.7') {
        Write-Warning "Detected PICO OS $puiVer (verified target is 5.13.7). Tracking overlay will fall back to stock if binary hashes differ."
    }
}

if (-not $HeadsetOnly) {
    if (Get-Process -Name 'vrserver' -ErrorAction SilentlyContinue) {
        throw 'SteamVR (vrserver.exe) is running. Close SteamVR before installing or updating driver_pib_observer.'
    }
    foreach ($req in @(
        (Join-Path $pcSource 'pib_daemon.exe'),
        (Join-Path $pcSource 'lh.dll'),
        (Join-Path $pcSource 'pib_gui.exe'),
        (Join-Path $driverSource 'driver.vrdrivermanifest'),
        (Join-Path $driverSource 'bin\win64\driver_pib_observer.dll')
    )) {
        if (-not (Test-Path -LiteralPath $req -PathType Leaf)) {
            throw "Release bundle is missing required PC file: $req"
        }
    }

    Write-Step "Installing PC binaries to $InstallDir"
    Stop-PibProcesses
    New-Item -ItemType Directory -Force -Path $InstallDir, $DriverDir | Out-Null
    foreach ($name in @('pib_daemon.exe', 'lh.dll', 'pib_gui.exe', 'pib_gui.dll', 'pib_gui.deps.json', 'pib_gui.runtimeconfig.json')) {
        $src = Join-Path $pcSource $name
        if (Test-Path -LiteralPath $src -PathType Leaf) {
            Copy-Item -LiteralPath $src -Destination (Join-Path $InstallDir $name) -Force
        }
    }

    Write-Step "Installing SteamVR observer driver to $DriverDir"
    if (Test-Path -LiteralPath $DriverDir) { Remove-Item -LiteralPath $DriverDir -Recurse -Force }
    Copy-Item -LiteralPath $driverSource -Destination $DriverDir -Recurse -Force

    if ($vrPathReg) {
        $registered = Get-RegisteredDrivers $vrPathReg
        foreach ($legacy in ($registered | Where-Object { $_.Name -eq 'picomixedvr' })) {
            Write-Host "  Retiring legacy SteamVR driver picomixedvr: $($legacy.Path)"
            & $vrPathReg removedriver $legacy.Path | Out-Null
        }
        foreach ($old in ($registered | Where-Object { $_.Name -eq 'pib_observer' -and $_.Path -ne $DriverDir })) {
            & $vrPathReg removedriver $old.Path | Out-Null
        }
        & $vrPathReg adddriver $DriverDir | Out-Null
        if ($LASTEXITCODE -ne 0) { throw "vrpathreg adddriver failed ($LASTEXITCODE)" }
        Write-Host "  Registered driver_pib_observer with SteamVR."
    } else {
        Write-Warning 'SteamVR vrpathreg.exe not found; skipped observer driver registration.'
    }

    # Create Start Menu shortcut for convenient launch (pass --show so the panel opens visibly on Windows 11)
    try {
        $shortcutPath = Join-Path $env:APPDATA 'Microsoft\Windows\Start Menu\Programs\PicoIndexBridge.lnk'
        $ws = New-Object -ComObject WScript.Shell
        $sc = $ws.CreateShortcut($shortcutPath)
        $guiExe = Join-Path $InstallDir 'pib_gui.exe'
        $sc.TargetPath = $guiExe
        $sc.Arguments = '--show'
        $sc.IconLocation = "$guiExe,0"
        $sc.WorkingDirectory = $InstallDir
        $sc.Description = 'PicoIndexBridge Tray Control Panel'
        $sc.Save()
        Write-Host "  Created Start Menu shortcut: $shortcutPath"
    } catch {
        Write-Warning "Could not create Start Menu shortcut: $_"
    }

    # Check .NET 10 Desktop Runtime availability for pib_gui.exe
    $dotnetCmd = Get-Command dotnet.exe -ErrorAction SilentlyContinue
    $hasDesktop10 = $false
    if ($dotnetCmd) {
        $runtimes = & $dotnetCmd.Source --list-runtimes 2>$null
        if ($runtimes | Where-Object { $_ -match '^Microsoft\.WindowsDesktop\.App\s+10\.' }) { $hasDesktop10 = $true }
    }
    if (-not $hasDesktop10) {
        Write-Warning '.NET 10 Desktop Runtime (x64) was not detected. pib_gui.exe requires it: https://dotnet.microsoft.com/download/dotnet/10.0'
    }
}

$headsetToken = $null
$detectedIp = $HeadsetIp

if (-not $PcOnly) {
    Write-Step "Flashing $($mainZip.Name) and $($trackingZip.Name)"
    $remoteMain = '/data/local/tmp/pib_main.zip'
    $remoteTrack = '/data/local/tmp/pib_tracking.zip'
    Invoke-Adb $adbExe @('push', $mainZip.FullName, $remoteMain) | Out-Null
    Invoke-Adb $adbExe @('push', $trackingZip.FullName, $remoteTrack) | Out-Null
    try {
        Invoke-Adb $adbExe @('shell', "su -c 'magisk --install-module $remoteMain'") | ForEach-Object { Write-Host "  $_" }
        Invoke-Adb $adbExe @('shell', "su -c 'magisk --install-module $remoteTrack'") | ForEach-Object { Write-Host "  $_" }
    } finally {
        & $adbExe @(if ($Serial) { '-s', $Serial }) shell "rm -f $remoteMain $remoteTrack" 2>$null | Out-Null
    }

    # Retire legacy pico_mixedvr_standalone if installed so only PicoIndexBridge manages hand tracking
    $legacyPresent = ((Invoke-Adb $adbExe @('shell', "su -c 'test -d /data/adb/modules/pico_mixedvr_standalone && echo YES || echo NO'")) -join '').Trim()
    if ($legacyPresent -eq 'YES') {
        Write-Step 'Retiring legacy headset module pico_mixedvr_standalone'
        Invoke-Adb $adbExe @('shell', "su -c 'touch /data/adb/modules/pico_mixedvr_standalone/remove; pkill -TERM pico-mixedvrd 2>/dev/null || true'") | Out-Null
    }

    $headsetToken = ((Invoke-Adb $adbExe @('shell', "su -c 'cat /data/adb/pico_index_bridge/token.txt 2>/dev/null'")) -join '').Trim()
}

if (-not $HeadsetOnly) {
    $cfgPath = Join-Path $InstallDir 'pib_config.json'
    $utf8 = New-Object System.Text.UTF8Encoding($false)
    $validHeadsetToken = $headsetToken -and ($headsetToken -match '^[0-9a-fA-F]{64}$')
    if (-not (Test-Path -LiteralPath $cfgPath -PathType Leaf)) {
        Write-Step "Generating initial configuration at $cfgPath"
        & (Join-Path $InstallDir 'pib_daemon.exe') --init-config $cfgPath | Out-Null
        if ($validHeadsetToken) {
            $json = Get-Content -LiteralPath $cfgPath -Raw -Encoding UTF8 | ConvertFrom-Json
            $json | Add-Member -MemberType NoteProperty -Name 'token_hex' -Value $headsetToken -Force
            if ($HeadsetIp) { $json | Add-Member -MemberType NoteProperty -Name 'headset_ip' -Value $HeadsetIp -Force }
            [IO.File]::WriteAllText($cfgPath, ($json | ConvertTo-Json -Depth 10), $utf8)
            Write-Host "  Synced 64-hex headset token$(if ($HeadsetIp) { " and IP $HeadsetIp" })."
        } else {
            Write-Warning "Paste your headset's 64-hex /data/adb/pico_index_bridge/token.txt into $cfgPath (token_hex)."
        }
    } else {
        Write-Host "`nPreserved existing PC configuration: $cfgPath" -ForegroundColor Gray
        if ($validHeadsetToken) {
            try {
                $json = Get-Content -LiteralPath $cfgPath -Raw -Encoding UTF8 | ConvertFrom-Json
                $tokProp = $json.PSObject.Properties['token_hex']
                $existingToken = if ($tokProp) { $tokProp.Value } else { $null }
                if ($existingToken -ne $headsetToken) {
                    $json | Add-Member -MemberType NoteProperty -Name 'token_hex' -Value $headsetToken -Force
                    [IO.File]::WriteAllText($cfgPath, ($json | ConvertTo-Json -Depth 10), $utf8)
                    Write-Host "  Updated token_hex in existing $cfgPath to match headset." -ForegroundColor Yellow
                }
            } catch {
                Write-Warning "Could not verify/sync token_hex in existing ${cfgPath}: $_"
            }
        }
    }
}

if (-not $PcOnly) {
    if (-not $NoReboot) {
        Write-Step 'Rebooting headset to activate updated Magisk modules'
        Invoke-Adb $adbExe @('reboot') | Out-Null
    } else {
        Write-Host "`nSkipped headset reboot (-NoReboot). Reboot the headset to activate the flashed modules." -ForegroundColor Yellow
    }
}

if (-not $HeadsetOnly -and $StartGui) {
    Start-Process -FilePath (Join-Path $InstallDir 'pib_gui.exe') -ArgumentList '--show' -WorkingDirectory $InstallDir
}

Write-Host "`nPicoIndexBridge installation completed!" -ForegroundColor Green
Write-Host "Launch from Start Menu ('PicoIndexBridge') or run: $(Join-Path $InstallDir 'pib_gui.exe')"
