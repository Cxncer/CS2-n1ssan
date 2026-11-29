# One zip with everything needed to name a crash: the tail of the session log,
# the crash report, the dump reference, the status record and the build id.
#
#   powershell -NoProfile -ExecutionPolicy Bypass -File tools\crash-pack.ps1
#   ... -LogDirectory "D:\other\build\x64\Release"
#
# Writes n1ssan-crashpack-<utc>.zip next to the session log. Nothing is
# redacted away silently: the status records carry no secrets, and the log is
# the same file a user already pastes by hand.

param(
    [string]$LogDirectory = (Join-Path $PSScriptRoot '..\x64\Release'),
    [string]$StatusDirectory = (Join-Path $env:LOCALAPPDATA 'n1ssan\status')
)

$ErrorActionPreference = 'Stop'

$LogDirectory = (Resolve-Path $LogDirectory).Path
$stamp = (Get-Date).ToUniversalTime().ToString('yyyyMMdd-HHmmss')
$staging = Join-Path $env:TEMP "n1ssan-crashpack-$stamp"
New-Item -ItemType Directory -Path $staging -Force | Out-Null

function Copy-IfPresent($path, $name) {
    if (Test-Path $path) { Copy-Item $path (Join-Path $staging $name) -Force; return $true }
    return $false
}

$log = Get-ChildItem -Path $LogDirectory -Filter 'n1ssanlogs*.md' -ErrorAction SilentlyContinue |
    Sort-Object LastWriteTime -Descending | Select-Object -First 1

if ($log) {
    Get-Content $log.FullName -Tail 200 | Set-Content (Join-Path $staging 'session-tail.md') -Encoding utf8
    Copy-Item $log.FullName (Join-Path $staging $log.Name) -Force
}

$crash = Get-ChildItem -Path $LogDirectory -Filter 'n1ssanlogs.crash-*.md' -ErrorAction SilentlyContinue |
    Sort-Object LastWriteTime -Descending | Select-Object -First 1

if ($crash) { Copy-Item $crash.FullName (Join-Path $staging $crash.Name) -Force }

$dump = Get-ChildItem -Path $LogDirectory -Filter 'n1ssan-crash-*.dmp' -ErrorAction SilentlyContinue |
    Sort-Object LastWriteTime -Descending | Select-Object -First 1

if ($dump) {
    # The dump itself is tens of megabytes: the pack names it, and points at it.
    "$($dump.FullName) ($([math]::Round($dump.Length / 1MB, 1)) MB)" |
        Set-Content (Join-Path $staging 'dump.txt') -Encoding utf8
}

if (Test-Path $StatusDirectory) {
    $statusDir = Join-Path $staging 'status'
    New-Item -ItemType Directory -Path $statusDir -Force | Out-Null

    Get-ChildItem -Path $StatusDirectory -Filter '*.status' -ErrorAction SilentlyContinue |
        Sort-Object LastWriteTime -Descending | Select-Object -First 3 |
        ForEach-Object { Copy-Item $_.FullName (Join-Path $statusDir $_.Name) -Force }

    Copy-IfPresent (Join-Path $StatusDirectory 'selftest.result') 'selftest.result' | Out-Null
    Copy-IfPresent (Join-Path $StatusDirectory 'injector.json') 'injector.json' | Out-Null
}

@(
    "n1ssan crash pack",
    "created: $((Get-Date).ToUniversalTime().ToString('u'))",
    "log directory: $LogDirectory",
    "status directory: $StatusDirectory",
    "log: $(if ($log) { $log.Name } else { 'none' })",
    "crash report: $(if ($crash) { $crash.Name } else { 'none' })",
    "dump: $(if ($dump) { $dump.Name } else { 'none' })"
) | Set-Content (Join-Path $staging 'README.txt') -Encoding utf8

$zip = Join-Path $LogDirectory "n1ssan-crashpack-$stamp.zip"

if (Test-Path $zip) { Remove-Item $zip -Force }

Compress-Archive -Path (Join-Path $staging '*') -DestinationPath $zip -Force
Remove-Item $staging -Recurse -Force

Write-Host "Crash pack written: $zip"
Write-Host 'Attach it to the report; the dump it names stays where it is (too large for the pack).'
