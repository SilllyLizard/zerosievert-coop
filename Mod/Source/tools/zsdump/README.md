# zsdump — headless GML decompiler for ZERO Sievert

A tiny console tool that loads `data.win` with **UndertaleModLib + Underanalyzer** (from a local
UndertaleModTool install) and decompiles selected code entries to `.gml`, headlessly — no GUI, no
manual clicking. Used to recover game internals for the co-op mod (see `Docs/04-Phase0-Findings.md`).

**It never modifies the input file** — open/decompile is read-only. Point it at a *copy* of `data.win`
anyway, per the project's golden rule (never touch the Steam install).

## Usage

```
dotnet exec <Utmt>\zsdump.dll <data.win> <outDir> [--index] [substring ...]
```

- `--index` — write `_all_code_names.txt` (all 7,854 code entry names) for grepping.
- `substring ...` — decompile every code entry whose name contains any substring (case-insensitive).

Code entry names look like `gml_GlobalScript_player_damage`, `gml_Object_obj_player_parent_Create_0`,
`gml_Script_bullet_hit_player`.

## Build

```powershell
pwsh Mod/Source/tools/zsdump/build.ps1 -Utmt <path-to-undertalemodtool>
```

`build.ps1`'s header explains the one non-obvious thing: UTMT 0.9.x is **net10.0**, so if you only have
the .NET 8 SDK, a normal `dotnet build` fails with `NETSDK1045`. The script compiles with the SDK's
Roslyn `csc` against the installed **net10 shared runtime** and writes a `runtimeconfig.json` so the
result runs on that runtime. With the .NET 10 SDK installed, a normal `net10.0` csproj referencing
`UndertaleModLib.dll` + `Underanalyzer.dll` works too — this script is just the no-net10-SDK workaround.

## API notes (for extending this)

- Load: `UndertaleData data = UndertaleIO.Read(fileStream);`
- Decompile: `new Underanalyzer.Decompiler.DecompileContext(new GlobalDecompileContext(data), code, data.ToolInfo.DecompilerSettings).DecompileToString()`
- Look up a code entry: `data.Code.ByName("gml_GlobalScript_...")`; skip `code.ParentEntry != null`
  (sub-entries decompile with their root).

Decompiled output goes to `Decompiled/` which is **gitignored** — reference only, never committed or
redistributed.
