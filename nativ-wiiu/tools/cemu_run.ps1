# cemu_run.ps1 -Rpx <file.rpx> [-Seconds 60] [-Until "text"]: runs an RPX in the private, portable Cemu (build\cemu) on a
# Windows desktop of its own, never shown, so it can't cover the user's screen or take their keyboard (as 3dii-u's
# cemu_run.ps1). Waits for -Until to appear in Cemu's log.txt, or for -Seconds, then stops Cemu and prints the log's
# guest lines (OSReport: logflag bit 17 in portable\settings.xml) and any errors.
# -ShotAt n: after n seconds, Cemu's own screenshot key (F12) posted to Cemu's windows only: the TV's picture lands in
# portable\screenshots (copied to -ShotTo when given)
param([Parameter(Mandatory = $true)][string]$Rpx, [int]$Seconds = 60, [string]$Until = "", [int]$ShotAt = 0, [string]$ShotTo = "",
      [string]$CemuDir = (Join-Path $PSScriptRoot '..\build\cemu'))
Add-Type @"
using System; using System.Text; using System.Runtime.InteropServices; using System.Collections.Generic;
public class NW {
  public delegate bool Cb(IntPtr h, IntPtr l);
  [DllImport("user32.dll")] public static extern bool EnumDesktopWindows(IntPtr d, Cb c, IntPtr l);
  [DllImport("user32.dll")] public static extern bool EnumChildWindows(IntPtr p, Cb c, IntPtr l);
  [DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(IntPtr h, out uint pid);
  [DllImport("user32.dll")] public static extern bool PostMessage(IntPtr h, uint m, IntPtr w, IntPtr l);
  public static IntPtr Desk;
  public static void Key(uint pid, int vk) {   // a key press and release to every window of the process, children included
    var ws = new List<IntPtr>();
    EnumDesktopWindows(Desk, (h, l) => { uint p; GetWindowThreadProcessId(h, out p); if (p == pid) { ws.Add(h); EnumChildWindows(h, (c, m) => { ws.Add(c); return true; }, IntPtr.Zero); } return true; }, IntPtr.Zero);
    foreach (var w in ws) { PostMessage(w, 0x100, (IntPtr)vk, (IntPtr)0x00580001); PostMessage(w, 0x101, (IntPtr)vk, unchecked((IntPtr)(int)0xC0580001)); }
  }
  [DllImport("user32.dll", CharSet = CharSet.Unicode, SetLastError = true)] public static extern IntPtr CreateDesktopW(string name, IntPtr dev, IntPtr mode, uint flags, uint access, IntPtr sa);
  [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)] public struct SI {
    public int cb; public string reserved, desktop, title; public int x, y, w, h, cx, cy, fill, flags; public short show, cbReserved2;
    public IntPtr reserved2, stdIn, stdOut, stdErr; }
  [StructLayout(LayoutKind.Sequential)] public struct PI { public IntPtr process, thread; public int pid, tid; }
  [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)] public static extern bool CreateProcessW(string app, StringBuilder cmd, IntPtr pa, IntPtr ta, bool inherit, uint flags, IntPtr env, string dir, ref SI si, out PI pi);
  public static int Start(string exe, string cmd, string dir) {
    IntPtr d = CreateDesktopW("nativ_cemu", IntPtr.Zero, IntPtr.Zero, 0, 0x10000000, IntPtr.Zero); Desk = d;
    if (d == IntPtr.Zero) throw new Exception("CreateDesktop failed " + Marshal.GetLastWin32Error());
    var si = new SI(); si.cb = Marshal.SizeOf(typeof(SI)); si.desktop = "nativ_cemu";
    PI pi;
    if (!CreateProcessW(exe, new StringBuilder(cmd), IntPtr.Zero, IntPtr.Zero, false, 0, IntPtr.Zero, dir, ref si, out pi)) throw new Exception("CreateProcess failed " + Marshal.GetLastWin32Error());
    return pi.pid;
  }
}
"@
$cemu = (Resolve-Path -LiteralPath $CemuDir -ErrorAction Stop).Path
$rpxPath = (Resolve-Path -LiteralPath $Rpx -ErrorAction Stop).Path
$log = Join-Path $cemu 'portable\log.txt'
# (a Cemu of this copy still closing holds log.txt: gone first, so this run never reads the last one's log)
Get-Process Cemu -ErrorAction SilentlyContinue | Where-Object { $_.Path -and $_.Path.StartsWith($cemu) } | ForEach-Object {
  Stop-Process -Id $_.Id -Force -Confirm:$false -ErrorAction SilentlyContinue; $null = $_.WaitForExit(15000) }
for ($i = 0; $i -lt 20 -and (Test-Path -LiteralPath $log); $i++) {
  try { Remove-Item -LiteralPath $log -Force -Confirm:$false -ErrorAction Stop } catch { Start-Sleep -Milliseconds 500 } }
if (Test-Path -LiteralPath $log) { "cemu: can't remove the last run's log.txt"; exit 1 }
$exe = Join-Path $cemu 'Cemu.exe'
$p = Get-Process -Id ([NW]::Start($exe, "`"$exe`" -g `"$rpxPath`"", $cemu))
$null = $p.Handle
$shots = Join-Path $cemu 'portable\screenshots'
if ($ShotAt -and (Test-Path -LiteralPath $shots)) { Get-ChildItem -LiteralPath $shots -File -Recurse | Remove-Item -Force -Confirm:$false }
$deadline = (Get-Date).AddSeconds($Seconds); $hit = $false; $shotDue = if ($ShotAt) { (Get-Date).AddSeconds($ShotAt) } else { $null }
while ((Get-Date) -lt $deadline -and -not $p.HasExited) {
  Start-Sleep -Milliseconds 500
  if ($shotDue -and (Get-Date) -ge $shotDue) { [NW]::Key([uint32]$p.Id, 0x7B); Start-Sleep -Seconds 2; [NW]::Key([uint32]$p.Id, 0x7B); $shotDue = $null; Start-Sleep -Seconds 2 }   # (F12: Cemu's screenshot)
  if ($Until -and (Test-Path -LiteralPath $log)) {
    try {   # (Cemu keeps log.txt open for writing: read it shared)
      $fs = [IO.File]::Open($log, 'Open', 'Read', 'ReadWrite'); $text = (New-Object IO.StreamReader($fs)).ReadToEnd(); $fs.Close()
      if ($text.Contains($Until)) { $hit = $true; Start-Sleep -Seconds 1; break }
    } catch {}
  }
}
$exited = $p.HasExited
if (-not $exited) { Stop-Process -Id $p.Id -Force -Confirm:$false -ErrorAction SilentlyContinue; $null = $p.WaitForExit(15000) }   # (gone before the next run deletes its log)
if ($ShotAt) {
  $f = Get-ChildItem -LiteralPath $shots -File -Recurse -ErrorAction SilentlyContinue | Sort-Object LastWriteTime | Select-Object -Last 1
  if ($f) { "cemu: screenshot $($f.FullName)"; if ($ShotTo) { Copy-Item -LiteralPath $f.FullName -Destination $ShotTo -Force } } else { "cemu: no screenshot was saved" }
}
"cemu: " + $(if ($hit) { "found '$Until'" } elseif ($exited) { "exited by itself (code $($p.ExitCode))" } else { "timed out after $Seconds s" })
if (Test-Path -LiteralPath $log) {
  Get-Content -LiteralPath $log | Where-Object { $_ -match 'OSConsole|OSReport|COS:|rror|xception|rash|nsupported|Unhandled|PPC|DSI|ISI' }
} else { "cemu: no log.txt" }
