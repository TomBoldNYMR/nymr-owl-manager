# Makes a signed Owl Manager release, ready to attach to a GitHub Release.
#
# Run it yourself in PowerShell on the PC whose Owl Manager signs releases (your PC), from the
# project folder:   powershell -ExecutionPolicy Bypass -File tools\release.ps1
#
# 1. Builds everything (Release x64).
# 2. Copies "Owl Setup.exe" to dist\OwlSetup.exe and signs it with your Owl Manager key
#    (OwlManager.exe --sign), making dist\OwlSetup.exe.sig.
# Then on GitHub: Releases > Draft a new release, tag v<version> (e.g. v1.4.0), attach both
# files from dist, and publish. Installed copies of Owl Manager will offer it.
#
# First time only: OwlManager.exe --export-update-key src\release_key.h puts your public key
# in the source, so Owl Setup trusts your signature. Do that before building the first release.

$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
Set-Location $root

$version = (Select-String -Path src\version.h -Pattern 'OWL_VERSION_STR "([^"]+)"').Matches[0].Groups[1].Value
if (-not (Test-Path src\release_key.h)) { throw 'src\release_key.h is missing: run OwlManager.exe --export-update-key src\release_key.h first.' }

$cmake = Get-ChildItem 'C:\Program Files\Microsoft Visual Studio\*\*\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe' |
  Select-Object -First 1 -ExpandProperty FullName
if (-not $cmake) { $cmake = 'cmake' }
& $cmake --build out\build\x64-Release --config Release
if ($LASTEXITCODE -ne 0) { throw 'The build failed (is Owl Manager open? Close it and try again).' }

$bin = 'out\build\x64-Release\Release'
New-Item -ItemType Directory -Force dist | Out-Null
Copy-Item "$bin\Owl Setup.exe" dist\OwlSetup.exe -Force
Remove-Item dist\OwlSetup.exe.sig -ErrorAction SilentlyContinue
$p = Start-Process "$bin\OwlManager.exe" -ArgumentList '--sign', "`"$root\dist\OwlSetup.exe`"" -Wait -PassThru
if ($p.ExitCode -ne 0 -or -not (Test-Path dist\OwlSetup.exe.sig)) { throw "Signing failed (code $($p.ExitCode))." }

Write-Host ''
Write-Host "Owl Manager $version is ready to publish:" -ForegroundColor Green
Write-Host "  $root\dist\OwlSetup.exe"
Write-Host "  $root\dist\OwlSetup.exe.sig"
Write-Host "On GitHub: new release, tag v$version, attach both files, publish."
