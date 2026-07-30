# Builds zsinject.dll — patches ZERO Sievert's data.win by appending GML to game code
# entries (via UndertaleModLib's CodeImportGroup). Same net10-vs-net8-SDK workaround as
# zsdump (see ../zsdump/build.ps1): compiles with Roslyn against the installed net10 shared
# runtime + UndertaleModLib, then runs on it via a hand-written runtimeconfig.
#
# Prereqs: UndertaleModTool (for UndertaleModLib.dll / Underanalyzer.dll) + a net10 shared runtime.
# Output: <Utmt>\zsinject.dll  (+ zsinject.runtimeconfig.json). Run: dotnet exec zsinject.dll <in> <out> [--test]

param(
    [string]$Utmt = "$PSScriptRoot\..\..\..\..\Softwares\undertalemodtool",
    [string]$DotnetRoot = "$env:ProgramFiles\dotnet"
)
$ErrorActionPreference = "Stop"
$Utmt = (Resolve-Path $Utmt).Path

$net10 = Get-ChildItem (Join-Path $DotnetRoot "shared\Microsoft.NETCore.App") -Directory |
         Where-Object { $_.Name -like "10.*" } | Sort-Object Name | Select-Object -Last 1
if (-not $net10) { throw "No .NET 10 shared runtime found" }
$csc = Get-ChildItem (Join-Path $DotnetRoot "sdk") -Recurse -Filter csc.dll -ErrorAction SilentlyContinue |
       Where-Object { $_.FullName -like "*Roslyn\bincore*" } | Select-Object -First 1
if (-not $csc) { throw "csc.dll not found" }

$nativePat = 'msquic|mscorrc|mscordbi|mscordaccore|hostpolicy|hostfxr|coreclr|clrjit|clrgc|clretwrc|Native'
$rsp = Join-Path $PSScriptRoot "refs.rsp"
$refs = Get-ChildItem $net10.FullName -Filter *.dll | Where-Object { $_.Name -notmatch $nativePat } |
        ForEach-Object { "/reference:`"$($_.FullName)`"" }
$refs += "/reference:`"$Utmt\UndertaleModLib.dll`""
$refs += "/reference:`"$Utmt\Underanalyzer.dll`""
Set-Content -Path $rsp -Value $refs -Encoding ASCII

$out = Join-Path $Utmt "zsinject.dll"
& dotnet $csc.FullName /nologo /nostdlib+ /noconfig /target:exe /langversion:latest `
    "/out:$out" "@$rsp" "$PSScriptRoot\Program.cs"
if ($LASTEXITCODE -ne 0) { throw "compile failed ($LASTEXITCODE)" }

@"
{
  "runtimeOptions": {
    "tfm": "net10.0",
    "rollForward": "LatestMinor",
    "framework": { "name": "Microsoft.NETCore.App", "version": "$($net10.Name)" }
  }
}
"@ | Set-Content -Path (Join-Path $Utmt "zsinject.runtimeconfig.json") -Encoding UTF8
Write-Host "built: $out ($((Get-Item $out).Length) bytes)"
Write-Host "run: dotnet exec `"$out`" <in data.win> <out data.win> [--test]"
