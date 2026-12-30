# Runs the unit harness against the mock Messages API.
# Usage: .\scripts\run_tests.ps1 [-Port 8787] [-Aws]
# Requires: a finished build (.\build.ps1) and Node.js.
param([int]$Port = 8787, [switch]$Aws)
$ErrorActionPreference = "Stop"
$root = Split-Path $PSScriptRoot -Parent
$exe = Join-Path $root "build\Release\aidirector_tests.exe"
if (-not (Test-Path $exe)) { throw "aidirector_tests.exe not found. Run .\build.ps1 first." }
if (-not (Get-Command node -ErrorAction SilentlyContinue)) { throw "Node.js is required for the mock API (tests\mock_api.js)." }

$mock = Start-Process node -ArgumentList "`"$(Join-Path $root 'tests\mock_api.js')`"", $Port -PassThru -WindowStyle Hidden
try {
    Start-Sleep -Seconds 1
    $arguments = @("http://127.0.0.1:$Port", "test")
    if ($Aws) { $arguments += "aws" }
    & $exe @arguments
    $code = $LASTEXITCODE
    $problems = (Invoke-WebRequest "http://127.0.0.1:$Port/problems" -UseBasicParsing).Content
    Write-Host "mock API problems: $problems"
    if ($problems -ne "[]") { $code = 1 }
} finally {
    Stop-Process -Id $mock.Id -Force -ErrorAction SilentlyContinue
}
exit $code
