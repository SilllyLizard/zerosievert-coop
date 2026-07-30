# Builds zsc_net.dll (the transport, external_define'd from Catspeak) and the localhost
# self-test exe, then runs the self-test. x64 MSVC. See Docs/05-Phase1-Networking.md.
#
# The compiled outputs are build artifacts (gitignored); only the .c/.h/build.ps1 are tracked.

param(
    [string]$OutDir = "$PSScriptRoot\..\..\..\TestBuilds\netbuild",
    [string]$VsPath = "C:\Program Files\Microsoft Visual Studio\2022\Community",
    [switch]$RunTest = $true
)
$ErrorActionPreference = "Stop"
New-Item -ItemType Directory -Force $OutDir | Out-Null
$OutDir = (Resolve-Path $OutDir).Path
$vcvars = Join-Path $VsPath "VC\Auxiliary\Build\vcvars64.bat"
if (-not (Test-Path $vcvars)) { throw "vcvars64.bat not found at $vcvars - set -VsPath" }

$core = Join-Path $PSScriptRoot "zsc_net.c"
$test = Join-Path $PSScriptRoot "zsc_net_selftest.c"
$peer = Join-Path $PSScriptRoot "zsc_net_testpeer.c"
$pupp = Join-Path $PSScriptRoot "zsc_net_puppetpeer.c"
$apply = Join-Path $PSScriptRoot "zsc_apply.c"
$bat  = Join-Path $env:TEMP "zsc_net_build_$PID.bat"
@"
@echo off
call "$vcvars" >nul 2>nul
cd /d "$OutDir"
echo === version resources ===
rc /nologo /fo "$OutDir\zsc_net.res" "$PSScriptRoot\zsc_net.rc"
if errorlevel 1 exit /b 9
rc /nologo /fo "$OutDir\zsc_apply.res" "$PSScriptRoot\zsc_apply.rc"
if errorlevel 1 exit /b 9
echo === DLL ===
cl /nologo /LD /O2 /W3 "$core" zsc_net.res /Fe:zsc_net.dll
if errorlevel 1 exit /b 1
echo === selftest ===
cl /nologo /W3 /Fe:zsc_net_selftest.exe "$core" "$test"
if errorlevel 1 exit /b 2
echo === testpeer ===
cl /nologo /W3 /Fe:zsc_net_testpeer.exe "$core" "$peer"
if errorlevel 1 exit /b 3
echo === puppetpeer ===
cl /nologo /W3 /Fe:zsc_net_puppetpeer.exe "$core" "$pupp"

echo === zsc_apply (update helper) ===
cl /nologo /O2 /W3 /Fe:zsc_apply.exe "$apply" zsc_apply.res
if errorlevel 1 exit /b 4
"@ | Set-Content -LiteralPath $bat -Encoding ASCII
$buildOut = & cmd /c $bat 2>&1
$buildErr = $LASTEXITCODE            # cmd's real exit code (no pipe to swallow it)
$buildOut | Select-Object -Last 8
Remove-Item -LiteralPath $bat -Force
if ($buildErr -ne 0) { throw "compile failed (exit $buildErr) - see output above; a stale exe may remain" }
$dll = Join-Path $OutDir "zsc_net.dll"
$exe = Join-Path $OutDir "zsc_net_selftest.exe"
if (-not (Test-Path $dll)) { throw "DLL build failed" }
if (-not (Test-Path $exe)) { throw "selftest build failed" }
if (-not (Test-Path (Join-Path $OutDir "zsc_net_testpeer.exe")))   { throw "testpeer build failed" }
if (-not (Test-Path (Join-Path $OutDir "zsc_net_puppetpeer.exe"))) { throw "puppetpeer build failed" }
if (-not (Test-Path (Join-Path $OutDir "zsc_apply.exe"))) { throw "zsc_apply build failed" }
Write-Host "built: $dll ($((Get-Item $dll).Length) bytes)"

if ($RunTest) {
    Write-Host "`n=== running self-test ==="
    & $exe
    if ($LASTEXITCODE -ne 0) { throw "SELF-TEST FAILED (exit $LASTEXITCODE)" }
    Write-Host "self-test OK"
}
