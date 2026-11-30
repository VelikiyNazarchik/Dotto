# Stops any running Claude Gauge companion process.
$procs = Get-CimInstance Win32_Process -Filter "Name='pythonw.exe' OR Name='python.exe'" |
    Where-Object { $_.CommandLine -like '*claude_gauge_companion.py*' }
# (a venv pythonw is a launcher + child interpreter; stopping one may already end the other)
foreach ($p in $procs) { Stop-Process -Id $p.ProcessId -Force -ErrorAction SilentlyContinue; Write-Host "Stopped PID $($p.ProcessId)" }
if (-not $procs) { Write-Host 'Companion is not running.' }
