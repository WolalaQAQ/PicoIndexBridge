param(
    [switch]$Clean
)
$ErrorActionPreference = "Stop"

$Root = Split-Path -Parent $MyInvocation.MyCommand.Path
$AndroidCache = Join-Path $env:USERPROFILE ".cache\pico-android"
$Ndk = "$AndroidCache\sdk\ndk\26.1.10909125"
$Toolchain = "$Ndk\build\cmake\android.toolchain.cmake"
$Cmake = "$AndroidCache\sdk\cmake\3.22.1\bin\cmake.exe"
$Ninja = "$AndroidCache\sdk\cmake\3.22.1\bin\ninja.exe"
$Jdk = "$AndroidCache\jdk-17.0.20.1+1"
$AndroidJar = "$AndroidCache\sdk\platforms\android-35\android.jar"
$D8 = "$AndroidCache\sdk\build-tools\35.0.0\d8.bat"

$BuildDir = "$Root\build"
$DistDir = "$Root\dist"
$StageDir = "$BuildDir\magisk_stage"
$TrackingStage = "$BuildDir\magisk_tracking_stage"

if ($Clean -and (Test-Path $BuildDir)) { Remove-Item -Recurse -Force $BuildDir }
New-Item -ItemType Directory -Force -Path $BuildDir, $DistDir | Out-Null

function Invoke-CmakeAndroid($Name, $SrcDir, $ExtraArgs) {
    $OutDir = "$BuildDir\$Name"
    Write-Host "=== Building $Name (ARM64 Android) ==="
    & $Cmake -S $SrcDir -B $OutDir -G Ninja `
        "-DCMAKE_MAKE_PROGRAM=$Ninja" `
        "-DCMAKE_TOOLCHAIN_FILE=$Toolchain" `
        "-DANDROID_ABI=arm64-v8a" `
        "-DANDROID_PLATFORM=android-29" `
        "-DCMAKE_BUILD_TYPE=Release" `
        @ExtraArgs
    if ($LASTEXITCODE -ne 0) { throw "CMake configure failed for $Name" }
    & $Cmake --build $OutDir
    if ($LASTEXITCODE -ne 0) { throw "CMake build failed for $Name" }
}

Invoke-CmakeAndroid "zygisk"    "$Root\zygisk"    @("-DANDROID_STL=none")
Invoke-CmakeAndroid "hook"      "$Root\hook"      @("-DANDROID_STL=c++_static")
Invoke-CmakeAndroid "xrshell"   "$Root\xrshell"   @("-DANDROID_STL=c++_static")
Invoke-CmakeAndroid "settings"  "$Root\settings"  @("-DANDROID_STL=c++_static")
Invoke-CmakeAndroid "vrshell"   "$Root\vrshell"   @("-DANDROID_STL=c++_static")
Invoke-CmakeAndroid "tracking_proxy" "$Root\tracking_proxy" @("-DANDROID_STL=c++_static", "-DPIB_TRACKING_ISOLATED_TEST=OFF")
Invoke-CmakeAndroid "companion" "$Root\daemon"    @("-DANDROID_STL=none")

# 1. Build TrackingControl DEX JAR for app_process
Write-Host "=== Building tracking_control.jar (Java -> DEX) ==="
$JavaBuild = "$BuildDir\java"
$ClassesDir = "$JavaBuild\classes"
$DexDir = "$JavaBuild\dex"
New-Item -ItemType Directory -Force -Path $ClassesDir, $DexDir | Out-Null
& "$Jdk\bin\javac.exe" --release 8 -cp $AndroidJar -d $ClassesDir "$Root\java\org\pib\TrackingControl.java"
if ($LASTEXITCODE -ne 0) { throw "javac TrackingControl failed" }
$env:JAVA_HOME = $Jdk
& cmd /c "`"$D8`" --min-api 29 --output `"$DexDir`" `"$ClassesDir\org\pib\TrackingControl.class`""
if ($LASTEXITCODE -ne 0) { throw "d8 TrackingControl failed" }
& "$Jdk\bin\jar.exe" cf "$JavaBuild\tracking_control.jar" -C $DexDir classes.dex
if ($LASTEXITCODE -ne 0) { throw "jar TrackingControl failed" }

# 2. Build SettingsUiHelper raw DEX for InMemoryDexClassLoader
Write-Host "=== Building pib_settings_ui.dex (Java -> DEX) ==="
$UiClasses = "$JavaBuild\ui_classes"
$UiDexDir = "$JavaBuild\ui_dex"
if (Test-Path $UiClasses) { Remove-Item -Recurse -Force $UiClasses }
if (Test-Path $UiDexDir) { Remove-Item -Recurse -Force $UiDexDir }
New-Item -ItemType Directory -Force -Path $UiClasses, $UiDexDir | Out-Null
& "$Jdk\bin\javac.exe" --release 8 -cp $AndroidJar -d $UiClasses "$Root\java\org\pib\SettingsUiHelper.java"
if ($LASTEXITCODE -ne 0) { throw "javac SettingsUiHelper failed" }
$UiClassFiles = Get-ChildItem -Path $UiClasses -Recurse -Filter "*.class" | ForEach-Object { $_.FullName }
$UiClassArgs = ($UiClassFiles | ForEach-Object { "`"$_`"" }) -join " "
& cmd /c "`"$D8`" --min-api 29 --output `"$UiDexDir`" $UiClassArgs"
if ($LASTEXITCODE -ne 0) { throw "d8 SettingsUiHelper failed" }
Copy-Item "$UiDexDir\classes.dex" "$JavaBuild\pib_settings_ui.dex"

# Stage Magisk module zip
Write-Host "=== Packaging Magisk module ZIP ==="
if (Test-Path $StageDir) { Remove-Item -Recurse -Force $StageDir }
New-Item -ItemType Directory -Force -Path "$StageDir\zygisk", "$StageDir\payload", "$StageDir\bin", "$StageDir\config" | Out-Null

Copy-Item "$Root\module\module.prop" "$StageDir\"
Copy-Item "$Root\module\customize.sh" "$StageDir\"
Copy-Item "$Root\module\post-fs-data.sh" "$StageDir\"
Copy-Item "$Root\module\service.sh" "$StageDir\"
Copy-Item "$Root\module\sepolicy.rule" "$StageDir\"
Copy-Item "$Root\module\config\bridge.conf" "$StageDir\config\"
Copy-Item "$BuildDir\zygisk\arm64-v8a.so" "$StageDir\zygisk\arm64-v8a.so"
Copy-Item "$BuildDir\hook\libpib_hook.so" "$StageDir\payload\libpib_hook.so"
Copy-Item "$BuildDir\xrshell\libpib_xrshell.so" "$StageDir\payload\libpib_xrshell.so"
Copy-Item "$BuildDir\settings\libpib_settings.so" "$StageDir\payload\libpib_settings.so"
Copy-Item "$BuildDir\vrshell\libpib_vrshell.so" "$StageDir\payload\libpib_vrshell.so"
Copy-Item "$BuildDir\tracking_proxy\libpib_tracking_proxy.so" "$StageDir\payload\libpib_tracking_proxy.so"
Copy-Item "$JavaBuild\pib_settings_ui.dex" "$StageDir\payload\pib_settings_ui.dex"
Copy-Item "$BuildDir\companion\pib_companion" "$StageDir\bin\pib_companion"
Copy-Item "$JavaBuild\tracking_control.jar" "$StageDir\bin\tracking_control.jar"

# Bundle Knuckles 3D mesh/shader/texture & Settings UI icons if generated
$AssetsDir = "$Root\assets"
if (Test-Path "$AssetsDir\xrshell_assets") {
    Copy-Item -Recurse -Force "$AssetsDir\xrshell_assets" "$StageDir\payload\xrshell_assets"
} else {
    Write-Warning "xrshell_assets not found under $AssetsDir; run tools/build_knuckles_assets.py first!"
}
if (Test-Path "$AssetsDir\settings_icons") {
    Copy-Item -Recurse -Force "$AssetsDir\settings_icons" "$StageDir\payload\settings_icons"
} else {
    Write-Warning "settings_icons not found under $AssetsDir; run tools/build_knuckles_assets.py first!"
}
New-Item -ItemType Directory -Force -Path "$StageDir\payload\vrshell_assets" | Out-Null
foreach ($name in @("knuckles_unity_l.pibmesh", "knuckles_unity_r.pibmesh", "knuckles_unity_albedo.png")) {
    if (-not (Test-Path "$AssetsDir\vrshell_assets\$name" -PathType Leaf)) {
        throw "Missing VR Shell asset $name; run tools/export_unity_knuckles.py"
    }
    Copy-Item "$AssetsDir\vrshell_assets\$name" "$StageDir\payload\vrshell_assets\"
}

# Normalize shell scripts to LF line endings (critical for Android /system/bin/sh!)
foreach ($sh in @("customize.sh", "post-fs-data.sh", "service.sh", "sepolicy.rule", "module.prop", "config\bridge.conf")) {
    $p = Join-Path $StageDir $sh
    $txt = [System.IO.File]::ReadAllText($p) -replace "`r`n", "`n"
    [System.IO.File]::WriteAllText($p, $txt, (New-Object System.Text.UTF8Encoding($false)))
}

$ZipPath = "$DistDir\PicoIndexBridge-magisk-v1.0.0.zip"
if (Test-Path $ZipPath) { Remove-Item -Force $ZipPath }
Add-Type -AssemblyName System.IO.Compression.FileSystem
[System.IO.Compression.ZipFile]::CreateFromDirectory($StageDir, $ZipPath)

# Magisk ignores Zygisk modules when built-in Zygisk is off, even if ReZygisk
# runs their scripts. Keep the Magic Mount consumer free of a zygisk directory.
if (Test-Path $TrackingStage) { Remove-Item -Recurse -Force $TrackingStage }
New-Item -ItemType Directory -Path $TrackingStage | Out-Null
foreach ($name in @("module.prop", "customize.sh", "post-fs-data.sh", "service.sh")) {
    $txt = [System.IO.File]::ReadAllText("$Root\module\tracking\$name") -replace "`r`n", "`n"
    [System.IO.File]::WriteAllText("$TrackingStage\$name", $txt, (New-Object System.Text.UTF8Encoding($false)))
}
$TrackingZip = "$DistDir\PicoIndexBridge-tracking-magisk-v1.0.0.zip"
if (Test-Path $TrackingZip) { Remove-Item -Force $TrackingZip }
[System.IO.Compression.ZipFile]::CreateFromDirectory($TrackingStage, $TrackingZip)

Write-Host "SUCCESS: Built Magisk module at $ZipPath"
Write-Host "SUCCESS: Built companion tracking overlay at $TrackingZip"
Get-Item "$StageDir\zygisk\arm64-v8a.so", "$StageDir\payload\libpib_hook.so", "$StageDir\payload\libpib_xrshell.so", "$StageDir\payload\libpib_settings.so", "$StageDir\payload\libpib_vrshell.so", "$StageDir\payload\libpib_tracking_proxy.so", "$StageDir\payload\pib_settings_ui.dex", "$StageDir\bin\pib_companion", "$StageDir\bin\tracking_control.jar", $ZipPath |
    Select-Object Name, Length | Format-Table -AutoSize
