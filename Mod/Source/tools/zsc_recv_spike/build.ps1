# Builds zsc_recv_spike.dll (x64) with MSVC — the Phase-0 receive-path spike DLL.
# Must be x64 (the ZERO Sievert runner is x64); external_define cannot load an x86 DLL.
#
# Prereq: Visual Studio 2022 (any edition) with the C++ workload. Adjust $VsPath if needed.
# Output: <OutDir>\zsc_recv_spike.dll  (default: alongside this script's ../../../TestBuilds)
#
# The compiled DLL is a build artifact and is gitignored — only this source + script are tracked.

param(
    [string]$OutDir = "$PSScriptRoot\..\..\..\TestBuilds\dllbuild",
    [string]$VsPath = "C:\Program Files\Microsoft Visual Studio\2022\Community"
)
$ErrorActionPreference = "Stop"
New-Item -ItemType Directory -Force $OutDir | Out-Null
$OutDir = (Resolve-Path $OutDir).Path
$src = Join-Path $PSScriptRoot "zsc_recv_spike.c"
$vcvars = Join-Path $VsPath "VC\Auxiliary\Build\vcvars64.bat"
if (-not (Test-Path $vcvars)) { throw "vcvars64.bat not found at $vcvars — set -VsPath to your VS install" }

$bat = Join-Path $env:TEMP "zsc_build_$PID.bat"
@"
@echo off
call "$vcvars"
cl /nologo /LD /O2 /W3 "$src" /Fe:"$OutDir\zsc_recv_spike.dll" /Fo:"$OutDir\\" /Fd:"$OutDir\\"
exit /b %errorlevel%
"@ | Set-Content -LiteralPath $bat -Encoding ASCII
& cmd /c $bat | Select-Object -Last 5
Remove-Item -LiteralPath $bat -Force
$dll = Join-Path $OutDir "zsc_recv_spike.dll"
if (-not (Test-Path $dll)) { throw "build failed" }

# Verify x64 (PE machine 0x8664)
$fs = [System.IO.File]::OpenRead($dll); $br = [System.IO.BinaryReader]::new($fs)
$fs.Position = 0x3C; $pe = $br.ReadInt32(); $fs.Position = $pe + 4; $machine = $br.ReadUInt16(); $br.Close()
if ($machine -ne 0x8664) { throw "DLL is not x64 (machine=0x{0:X4}) — external_define will fail to load it" -f $machine }
Write-Host "built x64 DLL: $dll ($((Get-Item $dll).Length) bytes)"
