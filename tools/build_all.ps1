param(
    [switch]$Clean
)
$ErrorActionPreference = "Stop"
$Root = Split-Path -Parent (Split-Path -Parent $MyInvocation.MyCommand.Path)

Write-Host "=== [1/2] Building Headset ARM64 Magisk Module ==="
if ($Clean) {
    & pwsh -NoProfile -File "$Root\headset\build_headset.ps1" -Clean
} else {
    & pwsh -NoProfile -File "$Root\headset\build_headset.ps1"
}
if ($LASTEXITCODE -ne 0) { throw "Headset build failed" }

Write-Host "`n=== [2/2] Building & Testing PC Daemon (MSVC x64 + OpenHouse liblh + WinRT BLE) ==="
if ($Clean -and (Test-Path "$Root\pc\build")) {
    Remove-Item -Recurse -Force "$Root\pc\build"
}
& cmd /c "$Root\pc\build_pc.cmd"
if ($LASTEXITCODE -ne 0) { throw "PC build/tests failed" }

Write-Host "`n=== ALL BUILDS AND TESTS PASSED ==="
