param(
    [switch]$SkipClean
)

$ErrorActionPreference = "Stop"

$RepoRoot = Split-Path -Parent $PSScriptRoot
$ObjDir   = Join-Path $PSScriptRoot "obj"
$ExePath  = Join-Path $PSScriptRoot "lux_unit_tests.exe"

$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
$vcvars  = $null
if (Test-Path $vswhere) {
    $vsInstall = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
    if ($vsInstall) {
        $candidate = Join-Path $vsInstall "VC\Auxiliary\Build\vcvars64.bat"
        if (Test-Path $candidate) { $vcvars = $candidate }
    }
}

if (-not $vcvars) {
    throw "MSVC BuildTools (vcvars64.bat) not found."
}

New-Item -ItemType Directory -Force -Path $ObjDir | Out-Null

$sources = @(
    "$RepoRoot\src\lux\lux.c",
    "$RepoRoot\src\lux\mesh.cpp",
    "$RepoRoot\src\lux\auth.cpp",
    "$RepoRoot\src\lux\failover.cpp",
    "$RepoRoot\src\lux\frag.cpp",
    "$RepoRoot\src\lux\qos.cpp",
    "$RepoRoot\src\lux\transports\transport_lora.cpp",
    "$RepoRoot\src\lux\transports\transport_ble.cpp",
    "$RepoRoot\lux-mesh\src\lux_mesh.cpp",
    "$PSScriptRoot\test_main.cpp",
    "$PSScriptRoot\test_mesh_crc_dedup.cpp",
    "$PSScriptRoot\test_auth.cpp",
    "$PSScriptRoot\test_failover_lora.cpp",
    "$PSScriptRoot\test_ble_framing.cpp",
    "$PSScriptRoot\test_frag_qos.cpp"
)

$quotedSources = ($sources | ForEach-Object { "`"$_`"" }) -join " "
$clCmd = "`"$vcvars`" >nul && cl /nologo /std:c++17 /EHsc /W4 /WX /I`"$RepoRoot\src`" /I`"$RepoRoot\lux-mesh\include`" /I`"$PSScriptRoot`" $quotedSources /Fe:`"$ExePath`" /Fo:`"$ObjDir\\`""

Write-Host "=== Compiling Pyintel Lux Host Unit Tests (MSVC /std:c++17 /W4 /WX) ==="
cmd /c $clCmd
if ($LASTEXITCODE -ne 0) {
    throw "Host unit test compilation failed with exit code $LASTEXITCODE"
}

Write-Host "=== Running Pyintel Lux Host Unit Tests ==="
& $ExePath
$testExit = $LASTEXITCODE

if (-not $SkipClean) {
    Remove-Item -Recurse -Force $ObjDir -ErrorAction SilentlyContinue
}

exit $testExit
