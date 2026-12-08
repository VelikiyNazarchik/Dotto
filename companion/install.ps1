# Installs the Dotto companion: venv + pyserial, Startup-folder shortcut (pythonw, no console), starts it.
$ErrorActionPreference = 'Stop'
$here    = Split-Path -Parent $MyInvocation.MyCommand.Path
$script  = Join-Path $here 'dotto_companion.py'
# Not %LOCALAPPDATA%: when run from a packaged (MSIX) app, writes there are redirected into the package sandbox.
$appDir  = Join-Path $env:USERPROFILE '.dotto'
$venv    = Join-Path $appDir 'venv'
$startup = [Environment]::GetFolderPath('Startup')
$lnk     = Join-Path $startup 'Dotto Companion.lnk'

$py = (& py -3 -c "import sys; print(sys.executable)").Trim()
Write-Host "Python: $py"
New-Item -ItemType Directory -Force $appDir | Out-Null
if (-not (Test-Path (Join-Path $venv 'Scripts\pythonw.exe'))) { & $py -m venv $venv }
& (Join-Path $venv 'Scripts\python.exe') -m pip install --quiet --disable-pip-version-check pyserial winrt-Windows.Media.Control winrt-Windows.Foundation soundcard numpy

$cfg = Join-Path $here 'config.json'
if (-not (Test-Path $cfg)) { Copy-Item (Join-Path $here 'config.example.json') $cfg }

& (Join-Path $here 'stop.ps1')

$ws = New-Object -ComObject WScript.Shell
$s = $ws.CreateShortcut($lnk)
$s.TargetPath = Join-Path $venv 'Scripts\pythonw.exe'
$s.Arguments = "`"$script`""
$s.WorkingDirectory = $here
$s.Description = 'Dotto companion (pushes usage limits to the desk display)'
$s.Save()
Write-Host "Autostart shortcut: $lnk"

Start-Process -FilePath (Join-Path $venv 'Scripts\pythonw.exe') -ArgumentList "`"$script`"" -WorkingDirectory $here
Write-Host "Companion started. Log: $appDir\companion.log"
