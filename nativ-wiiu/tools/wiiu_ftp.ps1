# The console's SD card over FTP (Aroma's FTPiiU plugin), instead of taking the card to the PC's reader (whose controller
# errors corrupted the card three times, 2026-11-30 .. 12-01).
#   .\tools\wiiu_ftp.ps1 -Push            the built rpx to wiiu/apps/gow_nativ/gow.rpx, read back and compared
#   .\tools\wiiu_ftp.ps1 -Log [-To path]  nativ/log.txt to build\log_console.txt (or -To)
#   .\tools\wiiu_ftp.ps1 -List path       a folder's names (path under the SD card, e.g. nativ)
# FTPiiU knows no EPSV: --disable-epsv (curl's fallback to PASV took ~30 s).
param(
	[switch]$Push, [switch]$Log, [string]$List,
	[string]$Rpx = "$PSScriptRoot\..\build\gow.rpx",
	[string]$To = "$PSScriptRoot\..\build\log_console.txt",
	[string]$Host_ = $(if ($env:WIIU_FTP) { $env:WIIU_FTP } else { '192.168.100.10' })
)
$ErrorActionPreference = 'Stop'
$base = "ftp://$Host_/fs/vol/external01"
$opts = @('-s', '--disable-epsv', '--connect-timeout', '10', '--max-time', '600')
if ($List) { & curl.exe @opts --list-only "$base/$($List.Trim('/'))/"; exit $LASTEXITCODE }
if ($Push) {
	$src = (Resolve-Path $Rpx).Path
	& curl.exe @opts --ftp-create-dirs -T $src "$base/wiiu/apps/gow_nativ/gow.rpx"
	if ($LASTEXITCODE) { throw "upload failed ($LASTEXITCODE)" }
	$back = Join-Path $env:TEMP 'wiiu_ftp_check.rpx'
	& curl.exe @opts "$base/wiiu/apps/gow_nativ/gow.rpx" -o $back
	if ($LASTEXITCODE) { throw "read-back failed ($LASTEXITCODE)" }
	if ((Get-FileHash $back).Hash -ne (Get-FileHash $src).Hash) { throw 'the rpx on the console differs from the built one' }
	Remove-Item $back
	"rpx on the console: $((Get-Item $src).Length) bytes, checked"
}
if ($Log) {
	& curl.exe @opts "$base/nativ/log.txt" -o $To
	if ($LASTEXITCODE) { throw "download failed ($LASTEXITCODE)" }
	"log: $To ($((Get-Item $To).Length) bytes)"
}
