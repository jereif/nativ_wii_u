# pc_throttle.ps1 (2026-12-03): the PC game (game_host.exe) slowed to Wii U frame rates, to see whether a bug the console
# shows comes from the low frame rate alone. A Windows job object with a hard CPU cap holds the running game; nothing of the
# game is changed. Start the game first, then:  powershell -ExecutionPolicy Bypass -File pc_throttle.ps1 [percent]
# Keys while it runs: up / down arrow (or + / -) change the cap by 1 %, right / left arrow by 5 %, q quits (the cap is lifted).
param([int]$Percent = 10, [string]$Name = "game_host")

Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class NativThrottle {
    [StructLayout(LayoutKind.Sequential)]
    struct CpuRate { public uint ControlFlags; public uint CpuRateValue; }
    [DllImport("kernel32.dll", SetLastError = true)] static extern IntPtr CreateJobObject(IntPtr a, string name);
    [DllImport("kernel32.dll", SetLastError = true)] static extern bool SetInformationJobObject(IntPtr job, int cls, ref CpuRate info, uint len);
    [DllImport("kernel32.dll", SetLastError = true)] static extern bool AssignProcessToJobObject(IntPtr job, IntPtr proc);
    [DllImport("kernel32.dll", SetLastError = true)] static extern IntPtr OpenProcess(uint access, bool inherit, int pid);
    static IntPtr job;
    public static string Attach(int pid) {
        job = CreateJobObject(IntPtr.Zero, null);
        if (job == IntPtr.Zero) return "CreateJobObject failed " + Marshal.GetLastWin32Error();
        IntPtr p = OpenProcess(0x0100 | 0x0001, false, pid);   // PROCESS_SET_QUOTA | PROCESS_TERMINATE
        if (p == IntPtr.Zero) return "OpenProcess failed " + Marshal.GetLastWin32Error();
        if (!AssignProcessToJobObject(job, p)) return "AssignProcessToJobObject failed " + Marshal.GetLastWin32Error();
        return null;
    }
    public static string Cap(int percent) {   // JobObjectCpuRateControlInformation (15): ENABLE | HARD_CAP; 0 = no cap
        CpuRate r = new CpuRate();
        if (percent > 0 && percent < 100) { r.ControlFlags = 1 | 4; r.CpuRateValue = (uint)(percent * 100); }
        if (!SetInformationJobObject(job, 15, ref r, (uint)Marshal.SizeOf(r))) return "SetInformationJobObject failed " + Marshal.GetLastWin32Error();
        return null;
    }
}
'@

$proc = Get-Process $Name -ErrorAction SilentlyContinue | Select-Object -First 1
if (-not $proc) { Write-Host "$Name is not running: start the game on the PC first."; exit 1 }
$err = [NativThrottle]::Attach($proc.Id); if ($err) { Write-Host $err; exit 1 }
function Set-Cap($p) {
    $p = [Math]::Max(1, [Math]::Min(100, $p))
    $e = [NativThrottle]::Cap($p); if ($e) { Write-Host $e } else { Write-Host ("CPU cap for the game: {0}% of the whole PC  (arrows up/down 1, right/left 5, q quits)" -f $p) }
    return $p
}
$Percent = Set-Cap $Percent
while ($true) {
    if ($proc.HasExited) { Write-Host "the game has closed."; break }
    if ([Console]::KeyAvailable) {
        $key = [Console]::ReadKey($true); $k = $key.KeyChar
        switch ($key.Key) {
            'UpArrow'    { $Percent = Set-Cap ($Percent + 1) }
            'DownArrow'  { $Percent = Set-Cap ($Percent - 1) }
            'RightArrow' { $Percent = Set-Cap ($Percent + 5) }
            'LeftArrow'  { $Percent = Set-Cap ($Percent - 5) }
        }
        switch ($k) {
            '+' { $Percent = Set-Cap ($Percent + 1) }
            '-' { $Percent = Set-Cap ($Percent - 1) }
            'q' { [void](Set-Cap 100); Write-Host "cap lifted."; exit 0 }
        }
    }
    Start-Sleep -Milliseconds 100
}
