# Picture regression check: takes the same screens from fixed save states (hidden window, no
# throttle) and compares them with reference pictures taken earlier. Runs are deterministic, so
# any difference beyond the tolerance means a change altered what is drawn.
#
#   visual_check.ps1 -Record            take the reference pictures (before a change)
#   visual_check.ps1                    take them again and compare (after the change)
#   visual_check.ps1 -Only field_169    one screen
#   visual_check.ps1 -Extra "--rim 1"   with more game options (both runs need the same ones)
#
# Needs the European disc (-Disc / $env:VS_DISC, -Sbi / $env:VS_SBI) and a folder of save states
# made with the game's F5 or --save-state (-States / $env:VS_STATES) holding:
#   s3.vss field, m2.vss equipment menu, bm.vss battle mode, s2.vss load screen,
#   s1.vss and n1.vss cutscenes. Missing states are skipped.
# Uses build\noaot\VagrantStory.exe. References go to build\visual_refs, new pictures and
# difference pictures (changed pixels in red) to build\visual_check.
param([switch]$Record, [string]$Only = "", [string]$Disc = $env:VS_DISC, [string]$Sbi = $env:VS_SBI,
      [string]$States = $env:VS_STATES, [string]$Extra = "", [double]$MaxChanged = 0.1, [int]$Tolerance = 24, [int]$TimeLimit = 120)

$ErrorActionPreference = "Stop"
$root = Split-Path $PSScriptRoot
$exe = Join-Path $root "build\noaot\VagrantStory.exe"
$refs = Join-Path $root "build\visual_refs"
$out = Join-Path $root "build\visual_check"
if (-not $Disc -or -not (Test-Path $Disc)) { throw "Disc not found: give -Disc or set VS_DISC" }
if (-not $States -or -not (Test-Path $States)) { throw "State folder not found: give -States or set VS_STATES" }
if (-not (Test-Path $exe)) { throw "Build build\noaot first ($exe)" }
New-Item -ItemType Directory -Force $refs, $out | Out-Null

Add-Type -ReferencedAssemblies System.Drawing -TypeDefinition @'
using System; using System.IO; using System.Drawing;
public static class VisualCheck {
    static byte[] Load(string p, out int w, out int h, out int off) {
        var d = File.ReadAllBytes(p); int i = 0; var t = new string[4]; int n = 0;
        while (n < 4) { while (char.IsWhiteSpace((char)d[i])) i++; int s = i; while (!char.IsWhiteSpace((char)d[i])) i++; t[n++] = System.Text.Encoding.ASCII.GetString(d, s, i - s); }
        w = int.Parse(t[1]); h = int.Parse(t[2]); off = i + 1; return d;
    }
    public static void Png(string ppm, string png) {
        int w, h, o; var d = Load(ppm, out w, out h, out o);
        using (var b = new Bitmap(w, h)) {
            for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) { int k = o + (y * w + x) * 3; b.SetPixel(x, y, Color.FromArgb(d[k], d[k + 1], d[k + 2])); }
            b.Save(png);
        }
    }
    // Share of pixels (percent) whose largest channel difference is above tol; -1 for another
    // size. Writes the new picture darkened with the changed pixels in red.
    public static double Compare(string refPpm, string newPpm, string diffPng, int tol) {
        int w, h, o, w2, h2, o2; var a = Load(refPpm, out w, out h, out o); var b = Load(newPpm, out w2, out h2, out o2);
        if (w != w2 || h != h2) return -1;
        long changed = 0;
        using (var bm = new Bitmap(w, h)) {
            for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) {
                int i = o + (y * w + x) * 3, j = o2 + (y * w + x) * 3, m = 0;
                for (int c = 0; c < 3; c++) m = Math.Max(m, Math.Abs(a[i + c] - b[j + c]));
                bool ch = m > tol; if (ch) changed++;
                bm.SetPixel(x, y, ch ? Color.Red : Color.FromArgb(b[j] / 3, b[j + 1] / 3, b[j + 2] / 3));
            }
            if (changed > 0) bm.Save(diffPng);
        }
        return changed * 100.0 / ((double)w * h);
    }
}
'@

# name, state, presses, picture vblank (0 = 120 vblanks after the state's own vblank)
$screens = @(
    @("field",    "s3.vss", "",                                                  4760),
    @("command",  "s3.vss", "TRIANGLE@4720:4",                                   4800),
    @("items",    "s3.vss", "TRIANGLE@4720:4,CIRCLE@4800:4",                     4950),
    @("status",   "s3.vss", "TRIANGLE@4720:4,DOWN@4790:4,CIRCLE@4820:4",         4980),
    @("map",      "s3.vss", "TRIANGLE@4720:4,DOWN@4790:4,DOWN@4810:4,CIRCLE@4840:4", 5050),
    @("camera",   "s3.vss", "RS_LEFT@4720:30",                                   4780),
    @("equip",    "m2.vss", "",                                                  4990),
    @("battle",   "bm.vss", "CIRCLE@4870:4",                                     4960),
    @("loadscr",  "s2.vss", "",                                                  0),
    @("cutscene", "s1.vss", "",                                                  4900),
    @("cutscen2", "n1.vss", "",                                                  4900)
)
$modes = @(@("43", "--aspect 0 --widescreen 0"), @("169", "--aspect 4 --widescreen 1"))

$fails = 0; $done = 0
foreach ($s in $screens) {
    $state = Join-Path $States $s[1]
    if (-not (Test-Path $state)) { "{0,-14} skipped (no {1})" -f $s[0], $s[1]; continue }
    $frame = $s[3]
    if ($frame -eq 0) {
        $line = & (Join-Path $root "build\noaot\vs_host.exe") --disc $Disc --sbi $Sbi --headless --cycles 1000 --load-state $state 2>&1 | Select-String 'State load'
        $frame = [int](($line -replace '.*vblank (\d+).*', '$1')) + 120
    }
    foreach ($m in $modes) {
        $name = "$($s[0])_$($m[0])"
        if ($Only -ne "" -and $name -ne $Only -and $s[0] -ne $Only) { continue }
        $ppm = Join-Path $out "$name.ppm"
        Remove-Item $ppm -ErrorAction SilentlyContinue
        $a = @('--disc', "`"$Disc`"", '--hidden', '--no-throttle', '--gpu-hr', '--scale', '4', '--pal60', '0', '--no-notices',
               '--load-state', "`"$state`"", '--window-dump', "`"$ppm`"", "$frame") + $m[1].Split(" ")
        if ($Sbi) { $a += @('--sbi', "`"$Sbi`"") }
        if ($s[2] -ne "") { $a += @('--press', $s[2]) }
        if ($Extra -ne "") { $a += $Extra.Split(" ", [StringSplitOptions]::RemoveEmptyEntries) }
        $p = Start-Process -FilePath $exe -ArgumentList $a -WindowStyle Hidden -PassThru
        if (-not $p.WaitForExit($TimeLimit * 1000)) { Stop-Process -Id $p.Id -Force; "{0,-14} FAIL (no picture within {1} s)" -f $name, $TimeLimit; $fails++; continue }
        if (-not (Test-Path $ppm)) { "{0,-14} FAIL (no picture)" -f $name; $fails++; continue }
        $done++
        $ref = Join-Path $refs "$name.ppm"
        if ($Record) {
            Copy-Item $ppm $ref -Force
            [VisualCheck]::Png($ppm, (Join-Path $refs "$name.png"))
            "{0,-14} recorded" -f $name
            continue
        }
        if (-not (Test-Path $ref)) { "{0,-14} no reference (run with -Record first)" -f $name; continue }
        $diff = Join-Path $out "$name.diff.png"
        Remove-Item $diff -ErrorAction SilentlyContinue
        $pct = [VisualCheck]::Compare($ref, $ppm, $diff, $Tolerance)
        if ($pct -lt 0) { "{0,-14} FAIL (picture size changed)" -f $name; $fails++ }
        elseif ($pct -gt $MaxChanged) { "{0,-14} FAIL ({1:N2}% of pixels changed, see {2})" -f $name, $pct, $diff; [VisualCheck]::Png($ppm, (Join-Path $out "$name.png")); $fails++ }
        else { "{0,-14} ok ({1:N3}% changed)" -f $name, $pct }
    }
}
if ($Record) { "$done reference pictures in $refs" }
elseif ($fails -gt 0) { "$fails screen(s) changed"; exit 1 }
else { "All $done screens match" }
