# Assemble the official PicoIndexBridge release bundle (PC daemon + GUI + SteamVR observer driver + Headset Magisk modules).
param(
    [string]$OutputPath = 'artifacts/release',
    [string]$PcBuildDir,
    [string]$GuiBuildDir,
    [string]$HeadsetDistDir
)
$ErrorActionPreference = 'Stop'

$root = Split-Path -Parent $PSScriptRoot
if (-not $PcBuildDir) { $PcBuildDir = Join-Path $root 'pc\build' }
if (-not $GuiBuildDir) { $GuiBuildDir = $PcBuildDir }
if (-not $HeadsetDistDir) { $HeadsetDistDir = Join-Path $root 'headset\dist' }

$output = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($OutputPath)
if ((Test-Path -LiteralPath $output) -and @(Get-ChildItem -LiteralPath $output -Force).Count) {
    throw "Release output directory must be empty: $output"
}
New-Item -ItemType Directory -Force -Path $output | Out-Null

$props = Get-Content -LiteralPath (Join-Path $root 'headset\module\module.prop') -Raw -Encoding UTF8
$versionRaw = [regex]::Match($props, '(?m)^version=(.+)$').Groups[1].Value.Trim()
if (-not $versionRaw) { throw 'Missing version in headset/module/module.prop.' }
$version = $versionRaw.TrimStart('v')
$versionTag = "v$version"

$mainZipName = "PicoIndexBridge-magisk-$versionTag.zip"
$trackingZipName = "PicoIndexBridge-tracking-magisk-$versionTag.zip"

$stage = Join-Path $output '_stage'
New-Item -ItemType Directory -Force -Path $stage | Out-Null

$files = [ordered]@{
    'install-pico-index-bridge.ps1' = Join-Path $root 'tools\install-pico-index-bridge.ps1'
    'README.md'                     = Join-Path $root 'README.md'
    'README_zh.md'                  = Join-Path $root 'README_zh.md'
    'CHANGELOG.md'                  = Join-Path $root 'CHANGELOG.md'
    'CHANGELOG_zh.md'               = Join-Path $root 'CHANGELOG_zh.md'
    'LICENSE'                       = Join-Path $root 'LICENSE'
    'THIRD_PARTY_NOTICES.md'        = Join-Path $root 'THIRD_PARTY_NOTICES.md'
    'pc/pib_daemon.exe'             = Join-Path $PcBuildDir 'pib_daemon.exe'
    'pc/lh.dll'                     = Join-Path $PcBuildDir 'lh.dll'
    'pc/OPENHOUSE-LICENSE.txt'      = Join-Path $PcBuildDir 'OPENHOUSE-LICENSE.txt'
    'pc/pib_gui.exe'                = Join-Path $GuiBuildDir 'pib_gui.exe'
    'pc/pib_gui.dll'                = Join-Path $GuiBuildDir 'pib_gui.dll'
    'pc/pib_gui.deps.json'          = Join-Path $GuiBuildDir 'pib_gui.deps.json'
    'pc/pib_gui.runtimeconfig.json' = Join-Path $GuiBuildDir 'pib_gui.runtimeconfig.json'
    'pc/driver_pib_observer/driver.vrdrivermanifest'            = Join-Path $PcBuildDir 'driver_pib_observer\driver.vrdrivermanifest'
    'pc/driver_pib_observer/OPENVR-LICENSE.txt'                 = Join-Path $PcBuildDir 'driver_pib_observer\OPENVR-LICENSE.txt'
    'pc/driver_pib_observer/bin/win64/driver_pib_observer.dll'  = Join-Path $PcBuildDir 'driver_pib_observer\bin\win64\driver_pib_observer.dll'
    ("headset/$mainZipName")        = Join-Path $HeadsetDistDir $mainZipName
    ("headset/$trackingZipName")    = Join-Path $HeadsetDistDir $trackingZipName
}

foreach ($entry in $files.GetEnumerator()) {
    if (-not (Test-Path -LiteralPath $entry.Value -PathType Leaf)) {
        throw "Missing release input ($($entry.Key)): $($entry.Value)"
    }
    $target = Join-Path $stage ($entry.Key.Replace('/', '\'))
    New-Item -ItemType Directory -Force -Path (Split-Path -Parent $target) | Out-Null
    Copy-Item -LiteralPath $entry.Value -Destination $target
}

# Build combined EN + ZH release notes from CHANGELOG files
$sections = foreach ($pair in @(
    @{ Label = 'English'; File = 'CHANGELOG.md' },
    @{ Label = '简体中文'; File = 'CHANGELOG_zh.md' }
)) {
    $changelog = (Get-Content -LiteralPath (Join-Path $root $pair.File) -Raw -Encoding UTF8).Replace("`r`n", "`n")
    $pattern = '(?ms)^## \[?' + [regex]::Escape($version) + '\]?[^\n]*\n(.*?)(?=^## |\z)'
    $match = [regex]::Match($changelog, $pattern)
    if (-not $match.Success) { throw "Missing changelog section for $version in $($pair.File)" }
    "## $($pair.Label)`n`n$($match.Groups[1].Value.Trim())"
}

$utf8 = New-Object System.Text.UTF8Encoding($false)
$releaseNotes = ($sections -join "`n`n---`n`n") + "`n"
[IO.File]::WriteAllText((Join-Path $output 'RELEASE_NOTES.md'), $releaseNotes, $utf8)

# Compute internal SHA256SUMS.txt
$relPaths = @(Get-ChildItem -LiteralPath $stage -Recurse -File | ForEach-Object {
    $_.FullName.Substring($stage.Length + 1).Replace('\', '/')
} | Sort-Object)
$innerChecksums = (($relPaths | ForEach-Object {
    $h = (Get-FileHash -LiteralPath (Join-Path $stage ($_.Replace('/', '\'))) -Algorithm SHA256).Hash.ToLowerInvariant()
    "$h  $_"
}) -join "`n") + "`n"
[IO.File]::WriteAllText((Join-Path $stage 'SHA256SUMS.txt'), $innerChecksums, $utf8)

# Pack outer release ZIP with POSIX forward-slash paths
Add-Type -AssemblyName System.IO.Compression
Add-Type -AssemblyName System.IO.Compression.FileSystem
$bundleName = "PicoIndexBridge-$versionTag.zip"
$bundlePath = Join-Path $output $bundleName
$fs = [IO.File]::Open($bundlePath, [IO.FileMode]::CreateNew)
try {
    $archive = New-Object System.IO.Compression.ZipArchive($fs, [System.IO.Compression.ZipArchiveMode]::Create, $false)
    try {
        foreach ($file in (Get-ChildItem -LiteralPath $stage -Recurse -File | Sort-Object FullName)) {
            $rel = $file.FullName.Substring($stage.Length + 1).Replace('\', '/')
            $entry = $archive.CreateEntry($rel, [System.IO.Compression.CompressionLevel]::Optimal)
            $inStream = [IO.File]::OpenRead($file.FullName)
            try {
                $outStream = $entry.Open()
                try { $inStream.CopyTo($outStream) } finally { $outStream.Dispose() }
            } finally { $inStream.Dispose() }
        }
    } finally { $archive.Dispose() }
} finally { $fs.Dispose() }

$bundleHash = (Get-FileHash -LiteralPath $bundlePath -Algorithm SHA256).Hash.ToLowerInvariant()
[IO.File]::WriteAllText((Join-Path $output 'SHA256SUMS.txt'), "$innerChecksums$bundleHash  $bundleName`n", $utf8)

# Clean staging folder so output contains only clean release assets
Remove-Item -LiteralPath $stage -Recurse -Force

Write-Host "Release bundle : $bundlePath"
Write-Host "SHA-256        : $bundleHash"
Write-Host "Checksums      : $(Join-Path $output 'SHA256SUMS.txt')"
Write-Host "Release notes  : $(Join-Path $output 'RELEASE_NOTES.md')"
