# Installs x64\Release-pending\n1ssan-dll.dll over the one CS2 loads.
#
# A build made while Counter-Strike 2 was running lands in Release-pending,
# because Windows will not let the linker replace a DLL the game has loaded.
# Close CS2, then run this.
#
#   powershell -NoProfile -ExecutionPolicy Bypass -File tools\install-pending.ps1

$ErrorActionPreference = 'Stop'

$root = Join-Path $PSScriptRoot '..\x64'
$pending = Join-Path $root 'Release-pending\n1ssan-dll.dll'
$live = Join-Path $root 'Release\n1ssan-dll.dll'
$pendingPdb = Join-Path $root 'Release-pending\n1ssan-dll.pdb'
$livePdb = Join-Path $root 'Release\n1ssan-dll.pdb'

if (-not (Test-Path $pending)) { throw "No pending build at $pending." }
if (Get-Process cs2 -ErrorAction SilentlyContinue) { throw 'Counter-Strike 2 is still running; close it and run this again.' }

try {
    Copy-Item $pending $live -Force
} catch {
    throw "The DLL is still locked ($($_.Exception.Message)). Close CS2, then run this again."
}

if (Test-Path $pendingPdb) { Copy-Item $pendingPdb $livePdb -Force }

Write-Host "Installed $live"
Write-Host 'The next injection loads this build.'
