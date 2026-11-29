# Drops the self-test request the DLL watches for and prints the result.
#
#   powershell -NoProfile -ExecutionPolicy Bypass -File tools\run-selftest.ps1
#
# CS2 must be running with the DLL injected and the Armory selected. The pass
# runs on the game thread once the inventory is ready, logs one PASS/FAIL line
# per step into n1ssanlogs.md, and writes status\selftest.result.

param(
    [int]$TimeoutSeconds = 180
)

$ErrorActionPreference = 'Stop'

$statusDirectory = Join-Path $env:LOCALAPPDATA 'n1ssan\status'
$request = Join-Path $statusDirectory 'selftest.request'
$result = Join-Path $statusDirectory 'selftest.result'

if (-not (Test-Path $statusDirectory)) {
    throw "No status directory at $statusDirectory - has the Launcher run yet?"
}

if (-not (Get-Process cs2 -ErrorAction SilentlyContinue)) {
    throw 'Counter-Strike 2 is not running; start it, let the runtime report READY, then run this again.'
}

Remove-Item $result -ErrorAction SilentlyContinue
Set-Content -Path $request -Value 'run' -Encoding ascii
Write-Host "Self-test requested. Waiting up to $TimeoutSeconds s for the result..."

$deadline = (Get-Date).AddSeconds($TimeoutSeconds)

while ((Get-Date) -lt $deadline) {
    if (Test-Path $result) {
        Start-Sleep -Milliseconds 200
        Get-Content $result | Write-Host
        exit 0
    }

    Start-Sleep -Milliseconds 500
}

Write-Host 'No result yet. The pass needs the Armory runtime active and its inventory ready;'
Write-Host 'check [selftest] lines in n1ssanlogs.md next to n1ssan-dll.dll.'
exit 1
