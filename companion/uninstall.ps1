# Stops the companion and removes autostart. The venv/log in %USERPROFILE%\.claude-gauge are left in place.
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
& (Join-Path $here 'stop.ps1')
$lnk = Join-Path ([Environment]::GetFolderPath('Startup')) 'Claude Gauge Companion.lnk'
if (Test-Path $lnk) { Remove-Item $lnk; Write-Host "Removed $lnk" }
