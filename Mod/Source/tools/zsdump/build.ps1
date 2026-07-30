# Builds zsdump.dll — a headless GML decompiler/dumper for ZERO Sievert's data.win,
# built against UndertaleModLib + Underanalyzer from a local UndertaleModTool install.
#
# WHY THIS IS NOT A NORMAL `dotnet build`:
#   UndertaleModTool 0.9.x targets net10.0 and ships a self-contained net10 runtime.
#   If your machine only has the .NET 8 SDK, `dotnet build` refuses to target net10
#   (NETSDK1045). This script sidesteps that by compiling with the SDK's Roslyn csc
#   directly against the installed net10 *shared runtime* assemblies, then running the
#   result on that shared runtime via a hand-written runtimeconfig.json (see run.ps1).
#   If you have the .NET 10 SDK, you can instead use a normal net10.0 csproj referencing
#   the two DLLs and skip all of this.
#
# Prerequisites:
#   - UndertaleModTool (GUI build) extracted somewhere; pass its path as -Utmt.
#   - A .NET 10 shared runtime installed (Microsoft.NETCore.App 10.0.x under the dotnet root).
#   - Any .NET SDK with Roslyn (this script auto-detects csc.dll under the SDK).
#
# Output: <Utmt>\zsdump.dll (+ run.ps1 writes zsdump.runtimeconfig.json next to it).

param(
    [string]$Utmt = "$PSScriptRoot\..\..\..\..\Softwares\undertalemodtool",
    [string]$DotnetRoot = "$env:ProgramFiles\dotnet"
)

$ErrorActionPreference = "Stop"
$Utmt = (Resolve-Path $Utmt).Path

# 1. Locate the newest net10 shared runtime.
$sharedRoot = Join-Path $DotnetRoot "shared\Microsoft.NETCore.App"
$net10 = Get-ChildItem $sharedRoot -Directory | Where-Object { $_.Name -like "10.*" } |
         Sort-Object Name | Select-Object -Last 1
if (-not $net10) { throw "No .NET 10 shared runtime found under $sharedRoot" }
Write-Host "net10 runtime: $($net10.FullName)"

# 2. Locate csc.dll from any installed SDK.
$csc = Get-ChildItem (Join-Path $DotnetRoot "sdk") -Recurse -Filter csc.dll -ErrorAction SilentlyContinue |
       Where-Object { $_.FullName -like "*Roslyn\bincore*" } | Select-Object -First 1
if (-not $csc) { throw "csc.dll not found under $DotnetRoot\sdk" }
Write-Host "csc: $($csc.FullName)"

# 3. Build a reference response file: every managed net10 shared assembly + the two UTMT DLLs.
$nativePat = 'msquic|mscorrc|mscordbi|mscordaccore|hostpolicy|hostfxr|coreclr|clrjit|clrgc|clretwrc|Native'
$rsp = Join-Path $PSScriptRoot "refs.rsp"
$refs = Get-ChildItem $net10.FullName -Filter *.dll |
        Where-Object { $_.Name -notmatch $nativePat } |
        ForEach-Object { "/reference:`"$($_.FullName)`"" }
$refs += "/reference:`"$Utmt\UndertaleModLib.dll`""
$refs += "/reference:`"$Utmt\Underanalyzer.dll`""
Set-Content -Path $rsp -Value $refs -Encoding ASCII
Write-Host "wrote $rsp ($($refs.Count) references)"

# 4. Compile.
$out = Join-Path $Utmt "zsdump.dll"
& dotnet $csc.FullName /nologo /nostdlib+ /noconfig /target:exe /langversion:latest /nullable:enable `
    "/out:$out" "@$rsp" "$PSScriptRoot\Program.cs"
if ($LASTEXITCODE -ne 0) { throw "compile failed ($LASTEXITCODE)" }
Write-Host "built: $out ($((Get-Item $out).Length) bytes)"

# 5. Write the runtimeconfig so `dotnet exec zsdump.dll` runs on the net10 shared runtime.
$rc = Join-Path $Utmt "zsdump.runtimeconfig.json"
@"
{
  "runtimeOptions": {
    "tfm": "net10.0",
    "rollForward": "LatestMinor",
    "framework": { "name": "Microsoft.NETCore.App", "version": "$($net10.Name)" }
  }
}
"@ | Set-Content -Path $rc -Encoding UTF8
Write-Host "wrote: $rc"
Write-Host "`nRun with: dotnet exec `"$out`" <data.win> <outDir> [--index] [substring ...]"
