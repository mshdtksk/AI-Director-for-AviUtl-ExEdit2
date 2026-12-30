# AI Director をビルドして dist\AIDirector.aux2 を作る
# 必要なもの: Visual Studio 2022 (または Build Tools) の「C++によるデスクトップ開発」
$ErrorActionPreference = "Stop"
Set-Location $PSScriptRoot

$cmake = (Get-Command cmake -ErrorAction SilentlyContinue).Source
if (-not $cmake) {
    $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
    $vs = & $vswhere -latest -products * -property installationPath
    $cmake = Join-Path $vs "Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"
}
if (-not (Test-Path $cmake)) { throw "cmake が見つかりません。Visual Studio の C++ 開発ツールを入れてください。" }

& $cmake -S . -B build -A x64
if ($LASTEXITCODE) { exit $LASTEXITCODE }
& $cmake --build build --config Release
if ($LASTEXITCODE) { exit $LASTEXITCODE }

New-Item -ItemType Directory -Force dist | Out-Null
Copy-Item build\Release\AIDirector.aux2 dist\ -Force
Copy-Item build\Release\MFVideoReader.aui2 dist\ -Force
Write-Host "dist\AIDirector.aux2 と dist\MFVideoReader.aui2 を作成しました。"
