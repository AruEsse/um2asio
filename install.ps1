# Installs UM2 ASIO: copies the DLLs to Program Files and registers them (run as administrator).
param([switch]$Uninstall)
$ErrorActionPreference = "Stop"
$dest = Join-Path $env:ProgramFiles "UM2ASIO"
$r64 = Join-Path $env:WINDIR "System32\regsvr32.exe"
$r32 = Join-Path $env:WINDIR "SysWOW64\regsvr32.exe"

if ($Uninstall) {
    if (Test-Path "$dest\um2asio64.dll") { & $r64 /s /u "$dest\um2asio64.dll" }
    if (Test-Path "$dest\um2asio32.dll") { & $r32 /s /u "$dest\um2asio32.dll" }
    Remove-Item -Recurse -Force $dest -ErrorAction SilentlyContinue
    "UM2 ASIO removed."
    return
}

New-Item -ItemType Directory -Force $dest | Out-Null
Copy-Item "$PSScriptRoot\bin\um2asio64.dll", "$PSScriptRoot\bin\um2asio32.dll", "$PSScriptRoot\bin\um2test.exe" $dest -Force
& $r64 /s "$dest\um2asio64.dll"; if ($LASTEXITCODE) { throw "64-bit registration failed" }
& $r32 /s "$dest\um2asio32.dll"; if ($LASTEXITCODE) { throw "32-bit registration failed" }
"UM2 ASIO installed in $dest"
