$ErrorActionPreference = 'Continue'
$vendor = Join-Path $PSScriptRoot 'vendor'
if (Test-Path -LiteralPath $vendor) {
    $env:PYTHONPATH = if ($env:PYTHONPATH) { "$vendor;$env:PYTHONPATH" } else { $vendor }
}
$python = $env:GT5_HAPTICS_PYTHON
$localPath = Join-Path $PSScriptRoot 'python-path.txt'
if (-not $python -and (Test-Path -LiteralPath $localPath)) {
    $python = (Get-Content -Raw -LiteralPath $localPath).Trim()
}
if (-not $python) {
    $cmd = Get-Command python -ErrorAction SilentlyContinue
    if ($cmd) { $python = $cmd.Source }
}
if (-not $python -or -not (Test-Path -LiteralPath $python)) {
    Write-Host 'Python was not found.'
    Write-Host 'Install Python 3.11+, run: python -m pip install hidapi==0.16.0'
    Write-Host 'or set GT5_HAPTICS_PYTHON to the full python.exe path (or put it in python-path.txt).'
    Read-Host 'Press Enter to close'
    exit 1
}
$log = Join-Path $PSScriptRoot 'last-run.log'
Write-Host 'GT5 telemetry haptics bridge - experimental'
Write-Host 'Keep this window open while driving. Press Ctrl+C or close it to stop (zeroes the motors).'
& $python -u (Join-Path $PSScriptRoot 'bridge.py') --stats 2>&1 | Tee-Object -FilePath $log
Write-Host ''
Write-Host "Bridge exited. Log: $log"
Read-Host 'Press Enter to close'
