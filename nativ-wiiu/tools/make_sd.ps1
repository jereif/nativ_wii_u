# make_sd.ps1 -Drive E: [-Rpx build\gow.rpx] [-NoData]: puts God of War Collection (PCSF00438) on a Wii U SD card, laid out
# as the Cemu runs have it (build\cemu\portable\sdcard), for a console with the Aroma environment:
#   <SD>\wiiu\apps\gow_nativ\gow.rpx          the program (Aroma's Homebrew Launcher lists it)
#   <SD>\nativ\launch.txt                           what to run and how (platform_wiiu.c: NATIV_WIIU_LAUNCH)
#   <SD>\nativ\PCSF00438\recomp_wiiu\*.img, fs\     the recompiled images and the game's file system root
#   <SD>\nativ\PCSF00438\app0\                      the game's data (7.8 GB; -NoData skips it once it is there)
#   <SD>\nativ\cache\PCSF00438\*.gsh                the shaders Cemu's runs compiled (the same CafeGLSL: the console reads them as is)
# Copies only what is newer or missing (robocopy); never deletes anything on the card.
param([Parameter(Mandatory = $true)][string]$Drive, [string]$Rpx = (Join-Path $PSScriptRoot '..\build\gow.rpx'), [switch]$NoData)
$ErrorActionPreference = 'Stop'
$sd = ($Drive.TrimEnd('\', ':')) + ':\'
if (-not (Test-Path -LiteralPath $sd)) { "make_sd: no drive $sd"; exit 1 }
$game = Join-Path $PSScriptRoot '..\..\nativ\dump\decrypted\PCSF00438'
$cemuSd = Join-Path $PSScriptRoot '..\build\cemu\portable\sdcard\nativ'
function Copy-Tree($from, $to, [string[]]$extra = @()) {
  & robocopy $from $to /E /XO /NFL /NDL /NJH /NP @extra | Out-Null
  if ($LASTEXITCODE -ge 8) { throw "robocopy $from -> $to failed ($LASTEXITCODE)" }
}
$app = Join-Path $sd 'wiiu\apps\gow_nativ'; New-Item -ItemType Directory -Force $app | Out-Null
Copy-Item -LiteralPath (Resolve-Path $Rpx) -Destination (Join-Path $app 'gow.rpx') -Force
"make_sd: program -> $app\gow.rpx"
$n = Join-Path $sd 'nativ'; New-Item -ItemType Directory -Force $n | Out-Null
$launch = Join-Path $n 'launch.txt'
if (-not (Test-Path -LiteralPath $launch)) { Copy-Item -LiteralPath (Join-Path $cemuSd 'launch.txt') -Destination $launch; "make_sd: launch.txt (from the Cemu card)" }
else { "make_sd: launch.txt already there: left as it is" }
$rw = Join-Path $n 'PCSF00438\recomp_wiiu'
Copy-Tree (Join-Path $game 'recomp_wiiu') $rw @('*.img', '/XD', 'obj_wiiu')
Copy-Tree (Join-Path $game 'recomp_wiiu\fs') (Join-Path $rw 'fs')
"make_sd: images and fs -> $rw"
Copy-Tree (Join-Path $cemuSd 'cache\PCSF00438') (Join-Path $n 'cache\PCSF00438')
"make_sd: shader cache -> $n\cache\PCSF00438"
if (-not $NoData) { "make_sd: game data (7.8 GB, a while the first time)..."; Copy-Tree (Join-Path $game 'app0') (Join-Path $n 'PCSF00438\app0'); "make_sd: game data -> $n\PCSF00438\app0" }
"make_sd: done. On the console: Aroma -> Homebrew Launcher -> gow"
