param(
    [switch]$Clean,
    [string]$SdkRoot,
    [string]$JdkRoot
)
$ErrorActionPreference = "Stop"

$Root = Split-Path -Parent $MyInvocation.MyCommand.Path
$AndroidCache = Join-Path $env:USERPROFILE ".cache\pico-android"

if (-not $SdkRoot) { $SdkRoot = $env:ANDROID_SDK_ROOT }
if (-not $SdkRoot) { $SdkRoot = $env:ANDROID_HOME }
if (-not $SdkRoot) { $SdkRoot = "$AndroidCache\sdk" }

if (-not $JdkRoot) { $JdkRoot = $env:JAVA_HOME }
if (-not $JdkRoot -or -not (Test-Path "$JdkRoot\bin\javac.exe")) {
    $JdkRoot = "$AndroidCache\jdk-17.0.20.1+1"
}

$Ndk = "$SdkRoot\ndk\26.1.10909125"
$Toolchain = "$Ndk\build\cmake\android.toolchain.cmake"
$Cmake = "$SdkRoot\cmake\3.22.1\bin\cmake.exe"
$Ninja = "$SdkRoot\cmake\3.22.1\bin\ninja.exe"
$AndroidJar = "$SdkRoot\platforms\android-35\android.jar"
$D8 = "$SdkRoot\build-tools\35.0.0\d8.bat"

foreach ($req in @($Toolchain, $Cmake, $Ninja, "$JdkRoot\bin\javac.exe", $AndroidJar, $D8)) {
    if (-not (Test-Path -LiteralPath $req)) {
        throw "Missing required Android build input: $req"
    }
}

$ModuleProp = Get-Content -LiteralPath "$Root\module\module.prop" -Raw -Encoding UTF8
$VersionMatch = [regex]::Match($ModuleProp, '(?m)^version=(.+)$')
$VersionTag = if ($VersionMatch.Success) { $VersionMatch.Groups[1].Value.Trim() } else { "v1.0.0" }
if (-not $VersionTag.StartsWith("v")) { $VersionTag = "v$VersionTag" }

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

function New-PosixZip([string]$SourceDir, [string]$ZipPath) {
    Add-Type -AssemblyName System.IO.Compression
    Add-Type -AssemblyName System.IO.Compression.FileSystem
    if (Test-Path -LiteralPath $ZipPath) { Remove-Item -LiteralPath $ZipPath -Force }
    $srcFull = [IO.Path]::GetFullPath($SourceDir).TrimEnd('\', '/')
    $fs = [IO.File]::Open($ZipPath, [IO.FileMode]::CreateNew)
    try {
        $archive = New-Object System.IO.Compression.ZipArchive($fs, [System.IO.Compression.ZipArchiveMode]::Create, $false)
        try {
            foreach ($file in (Get-ChildItem -LiteralPath $srcFull -Recurse -File | Sort-Object FullName)) {
                $rel = $file.FullName.Substring($srcFull.Length + 1).Replace('\', '/')
                $entry = $archive.CreateEntry($rel, [System.IO.Compression.CompressionLevel]::Optimal)
                $inStream = [IO.File]::OpenRead($file.FullName)
                try {
                    $outStream = $entry.Open()
                    try { $inStream.CopyTo($outStream) } finally { $outStream.Dispose() }
                } finally { $inStream.Dispose() }
            }
        } finally { $archive.Dispose() }
    } finally { $fs.Dispose() }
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
& "$JdkRoot\bin\javac.exe" --release 8 -cp $AndroidJar -d $ClassesDir "$Root\java\org\pib\TrackingControl.java"
if ($LASTEXITCODE -ne 0) { throw "javac TrackingControl failed" }
$env:JAVA_HOME = $JdkRoot
& cmd /c "`"$D8`" --min-api 29 --output `"$DexDir`" `"$ClassesDir\org\pib\TrackingControl.class`""
if ($LASTEXITCODE -ne 0) { throw "d8 TrackingControl failed" }
& "$JdkRoot\bin\jar.exe" cf "$JavaBuild\tracking_control.jar" -C $DexDir classes.dex
if ($LASTEXITCODE -ne 0) { throw "jar TrackingControl failed" }

# 2. Build SettingsUiHelper raw DEX for InMemoryDexClassLoader
Write-Host "=== Building pib_settings_ui.dex (Java -> DEX) ==="
$UiClasses = "$JavaBuild\ui_classes"
$UiDexDir = "$JavaBuild\ui_dex"
if (Test-Path $UiClasses) { Remove-Item -Recurse -Force $UiClasses }
if (Test-Path $UiDexDir) { Remove-Item -Recurse -Force $UiDexDir }
New-Item -ItemType Directory -Force -Path $UiClasses, $UiDexDir | Out-Null
& "$JdkRoot\bin\javac.exe" --release 8 -cp $AndroidJar -d $UiClasses "$Root\java\org\pib\SettingsUiHelper.java"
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

# Enforce runtime memory-staging loader bounds on the four Zygisk-loaded payload DSOs.
$MaxZygiskPayloadBytes = 16 * 1024 * 1024
foreach ($soName in @("libpib_hook.so", "libpib_xrshell.so", "libpib_settings.so", "libpib_vrshell.so")) {
    $soPath = Join-Path "$StageDir\payload" $soName
    $soLen = (Get-Item -LiteralPath $soPath).Length
    if ($soLen -le 0 -or $soLen -gt $MaxZygiskPayloadBytes) {
        throw "Zygisk payload $soName size $soLen bytes violates loader bounds (1..$MaxZygiskPayloadBytes bytes)"
    }
}
Copy-Item "$JavaBuild\pib_settings_ui.dex" "$StageDir\payload\pib_settings_ui.dex"
Copy-Item "$BuildDir\companion\pib_companion" "$StageDir\bin\pib_companion"
Copy-Item "$JavaBuild\tracking_control.jar" "$StageDir\bin\tracking_control.jar"

# Bundle Knuckles 3D mesh/shader/texture & Settings UI icons
$AssetsDir = "$Root\assets"
if (Test-Path "$AssetsDir\xrshell_assets") {
    Copy-Item -Recurse -Force "$AssetsDir\xrshell_assets" "$StageDir\payload\xrshell_assets"
} else {
    throw "Missing xrshell_assets under $AssetsDir; run tools/build_knuckles_assets.py"
}
if (Test-Path "$AssetsDir\settings_icons") {
    Copy-Item -Recurse -Force "$AssetsDir\settings_icons" "$StageDir\payload\settings_icons"
} else {
    throw "Missing settings_icons under $AssetsDir; run tools/build_knuckles_assets.py"
}
New-Item -ItemType Directory -Force -Path "$StageDir\payload\vrshell_assets" | Out-Null
foreach ($name in @("knuckles_unity_l.pibmesh", "knuckles_unity_r.pibmesh", "knuckles_unity_albedo.png")) {
    if (-not (Test-Path "$AssetsDir\vrshell_assets\$name" -PathType Leaf)) {
        throw "Missing VR Shell asset $name; run tools/export_unity_knuckles.py"
    }
    Copy-Item "$AssetsDir\vrshell_assets\$name" "$StageDir\payload\vrshell_assets\"
}

# Normalize shell scripts to LF line endings (critical for Android /system/bin/sh!)
$utf8NoBom = New-Object System.Text.UTF8Encoding($false)
foreach ($sh in @("customize.sh", "post-fs-data.sh", "service.sh", "sepolicy.rule", "module.prop", "config\bridge.conf")) {
    $p = Join-Path $StageDir $sh
    $txt = [System.IO.File]::ReadAllText($p) -replace "`r`n", "`n"
    [System.IO.File]::WriteAllText($p, $txt, $utf8NoBom)
}

$ZipPath = "$DistDir\PicoIndexBridge-magisk-$VersionTag.zip"
New-PosixZip -SourceDir $StageDir -ZipPath $ZipPath

# Magisk ignores Zygisk modules when built-in Zygisk is off, even if ReZygisk
# runs their scripts. Keep the Magic Mount consumer free of a zygisk directory.
if (Test-Path $TrackingStage) { Remove-Item -Recurse -Force $TrackingStage }
New-Item -ItemType Directory -Path $TrackingStage | Out-Null
foreach ($name in @("module.prop", "customize.sh", "post-fs-data.sh", "service.sh")) {
    $txt = [System.IO.File]::ReadAllText("$Root\module\tracking\$name") -replace "`r`n", "`n"
    [System.IO.File]::WriteAllText("$TrackingStage\$name", $txt, $utf8NoBom)
}
$TrackingZip = "$DistDir\PicoIndexBridge-tracking-magisk-$VersionTag.zip"
New-PosixZip -SourceDir $TrackingStage -ZipPath $TrackingZip

Write-Host "SUCCESS: Built Magisk module at $ZipPath"
Write-Host "SUCCESS: Built companion tracking overlay at $TrackingZip"
Get-Item "$StageDir\zygisk\arm64-v8a.so", "$StageDir\payload\libpib_hook.so", "$StageDir\payload\libpib_xrshell.so", "$StageDir\payload\libpib_settings.so", "$StageDir\payload\libpib_vrshell.so", "$StageDir\payload\libpib_tracking_proxy.so", "$StageDir\payload\pib_settings_ui.dex", "$StageDir\bin\pib_companion", "$StageDir\bin\tracking_control.jar", $ZipPath, $TrackingZip |
    Select-Object Name, Length | Format-Table -AutoSize
