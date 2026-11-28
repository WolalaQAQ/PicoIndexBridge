param(
    [switch]$Test,
    [string]$OutputDir
)

$ErrorActionPreference = 'Stop'
$Dotnet = Join-Path $env:ProgramFiles 'dotnet\dotnet.exe'
if (-not (Test-Path -LiteralPath $Dotnet -PathType Leaf)) {
    $Dotnet = (Get-Command dotnet -ErrorAction Stop).Source
}
$Project = Join-Path $PSScriptRoot 'PicoIndexBridgeGui.csproj'
$Stage = Join-Path $PSScriptRoot 'obj\publish'
$Output = if ($OutputDir) { $OutputDir } else { Join-Path (Split-Path -Parent $PSScriptRoot) 'build' }

& $Dotnet publish $Project -c Release --self-contained false -o $Stage '-p:DebugType=None'
if ($LASTEXITCODE -ne 0) { throw "GUI publish failed ($LASTEXITCODE)." }

New-Item -ItemType Directory -Force -Path $Output | Out-Null
foreach ($Name in @('pib_gui.exe', 'pib_gui.dll', 'pib_gui.deps.json', 'pib_gui.runtimeconfig.json')) {
    Copy-Item -LiteralPath (Join-Path $Stage $Name) -Destination (Join-Path $Output $Name)
}
Write-Host "Published GUI to $Output\pib_gui.exe"

if ($Test) {
    $Report = Join-Path $PSScriptRoot 'obj\self-test.txt'
    if (Test-Path -LiteralPath $Report) { Remove-Item -LiteralPath $Report -Force }
    $Arguments = @('--self-test', ('"{0}"' -f $Report))
    $Process = Start-Process -FilePath (Join-Path $Output 'pib_gui.exe') `
        -ArgumentList $Arguments -PassThru
    if (-not $Process.WaitForExit(20000)) {
        $Process.Kill()
        throw 'GUI self-test timed out.'
    }
    if (Test-Path -LiteralPath $Report) { Get-Content -LiteralPath $Report -Encoding utf8 }
    if ($Process.ExitCode -ne 0) { throw "GUI self-test failed ($($Process.ExitCode))." }
}
