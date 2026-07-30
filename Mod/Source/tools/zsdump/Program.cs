using System;
using System.IO;
using System.Linq;
using System.Collections.Generic;
using UndertaleModLib;
using UndertaleModLib.Decompiler;

// Headless GML decompiler for ZERO Sievert data.win.
// Usage: zsdump <data.win> <outDir> [--index] [substring ...]
//   --index          : also write _all_code_names.txt (every code entry name)
//   substring ...    : dump every code entry whose name contains any substring (case-insensitive)
// Read-only w.r.t. the input file.

if (args.Length < 2)
{
    Console.Error.WriteLine("usage: zsdump <data.win> <outDir> [--index] [substring ...]");
    return 1;
}

string dataPath = args[0];
string outDir = args[1];
bool writeIndex = false;
var needles = new List<string>();
foreach (var a in args.Skip(2))
{
    if (a == "--index") writeIndex = true;
    else needles.Add(a);
}

Directory.CreateDirectory(outDir);

Console.WriteLine($"Loading {dataPath} ...");
UndertaleData data;
using (var fs = new FileStream(dataPath, FileMode.Open, FileAccess.Read))
{
    data = UndertaleIO.Read(fs);
}
Console.WriteLine($"Loaded. Code entries: {data.Code.Count}");

if (data.IsYYC())
{
    Console.Error.WriteLine("YYC game: no bytecode to decompile.");
    return 2;
}

if (writeIndex)
{
    string idxPath = Path.Combine(outDir, "_all_code_names.txt");
    File.WriteAllLines(idxPath, data.Code.Where(c => c?.Name?.Content != null).Select(c => c.Name!.Content!).OrderBy(n => n));
    Console.WriteLine($"Wrote index: {idxPath} ({data.Code.Count} entries)");
}

if (needles.Count == 0)
{
    Console.WriteLine("No substrings given; index-only run complete.");
    return 0;
}

var globalCtx = new GlobalDecompileContext(data);
Underanalyzer.Decompiler.IDecompileSettings settings = data.ToolInfo.DecompilerSettings;

int ok = 0, failed = 0, matched = 0;
foreach (var code in data.Code)
{
    if (code?.Name?.Content is not string name) continue;
    if (code.ParentEntry != null) continue; // sub-entries decompiled with their root
    if (!needles.Any(n => name.Contains(n, StringComparison.OrdinalIgnoreCase))) continue;
    matched++;

    string outPath = Path.Combine(outDir, SanitizeFileName(name) + ".gml");
    try
    {
        string gml = new Underanalyzer.Decompiler.DecompileContext(globalCtx, code, settings).DecompileToString();
        File.WriteAllText(outPath, gml);
        ok++;
        Console.WriteLine($"  ok   {name}");
    }
    catch (Exception e)
    {
        File.WriteAllText(outPath, "/*\nDECOMPILER FAILED!\n\n" + e + "\n*/");
        failed++;
        Console.Error.WriteLine($"  FAIL {name}: {e.Message}");
    }
}

Console.WriteLine($"Done. matched={matched} ok={ok} failed={failed}");
return 0;

static string SanitizeFileName(string s)
{
    foreach (var c in Path.GetInvalidFileNameChars()) s = s.Replace(c, '_');
    return s;
}
