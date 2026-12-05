# cemu_play.ps1 [-Rpx <file.rpx>] [-Cap <percent>] (2026-12-04): the private Cemu (build\cemu) started on the user's own desktop,
# to play the Wii U build by hand on the PC (the cave wall in GoW II: does Cemu show the console's bug?). The saves Cemu sees
# are recomp_wiiu\fs\savedata0 (the SD's nativ\PCSF00438 is a junction to the dump folder).
# -Cap n: Cemu held to n % of the whole PC's CPU (a job object, as pc_throttle.ps1), to run the game as slowly as the console
# (4 % gave ~8-11 fps on this 16-thread PC). Keys here: up/down arrow +-1 %, q lifts the cap. The game's own fps (the runtime's
# "prof frames" lines in Cemu's log, every 300 frames) are printed as they come -- Cemu's title bar counts something else.
param([string]$Rpx = (Join-Path $PSScriptRoot '..\build\gow_fz3.rpx'), [int]$Cap = 0)
$cemu = (Resolve-Path (Join-Path $PSScriptRoot '..\build\cemu')).Path
$rpxPath = (Resolve-Path -LiteralPath $Rpx).Path
$p = Start-Process -FilePath (Join-Path $cemu 'Cemu.exe') -ArgumentList "-g `"$rpxPath`"" -WorkingDirectory $cemu -PassThru
if ($Cap -le 0) { exit 0 }
$src = Get-Content (Join-Path $PSScriptRoot 'pc_throttle.ps1') -Raw
Add-Type -TypeDefinition ([regex]::Match($src, "(?s)@'(.*)'@").Groups[1].Value)
Start-Sleep 3
$e = [NativThrottle]::Attach($p.Id); if ($e) { Write-Host $e; exit 1 }
function Set-Cap($c) { $c = [Math]::Max(1, [Math]::Min(100, $c)); $e = [NativThrottle]::Cap($c); if ($e) { Write-Host $e } else { Write-Host "Cemu limitado al $c % de la CPU (flechas arriba/abajo: +-1 %, q: sin limite)" }; return $c }
$Cap = Set-Cap $Cap
$log = Join-Path $cemu 'portable\log.txt'; $seen = 0
while (-not $p.HasExited) {
    if (Test-Path $log) {
        $lines = @(Get-Content $log -ErrorAction SilentlyContinue | Where-Object { $_ -match 'prof frames' })
        for ($i = $seen; $i -lt $lines.Count; $i++) { Write-Host ($lines[$i] -replace '^.*prof frames', 'juego: frames') }
        $seen = $lines.Count
    }
    if ([Console]::KeyAvailable) {
        $k = [Console]::ReadKey($true)
        if ($k.Key -eq 'UpArrow') { $Cap = Set-Cap ($Cap + 1) }
        elseif ($k.Key -eq 'DownArrow') { $Cap = Set-Cap ($Cap - 1) }
        elseif ($k.KeyChar -eq 'q') { [void][NativThrottle]::Cap(100); Write-Host "sin limite"; $Cap = 100 }
    }
    Start-Sleep -Milliseconds 500
}
Write-Host "Cemu cerrado."
