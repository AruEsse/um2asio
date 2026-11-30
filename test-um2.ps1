# UM2 ASIO test sequence. Results go to .\results\<timestamp>\
#   .\test-um2.ps1              all steps (about 13 minutes)
#   .\test-um2.ps1 -Loopback    also measure round-trip latency (cable from OUT to IN)
#   .\test-um2.ps1 -Quick       skip the 10-minute stress test
param([switch]$Loopback, [switch]$Quick, [int]$Buffer = 48, [int]$Safety = 2)
$ErrorActionPreference = "Continue"
$bin = Join-Path $PSScriptRoot "bin"
$out = Join-Path $PSScriptRoot ("results\" + (Get-Date -Format "yyyy-MM-dd_HH-mm-ss"))
New-Item -ItemType Directory -Force $out | Out-Null
$log = Join-Path $env:LOCALAPPDATA "UM2ASIO\um2asio.log"
if (Test-Path $log) { Remove-Item $log }

function Step($name, $file, $exe, $argList) {
    Write-Host "`n=== $name ===" -ForegroundColor Cyan
    & (Join-Path $bin $exe) @argList 2>&1 | Tee-Object -FilePath (Join-Path $out $file) | Out-Host
    $code = $LASTEXITCODE
    Write-Host "exit code $code"
    return $code
}

# 0. which driver owns the UM2?
Write-Host "=== 0. Driver in use ===" -ForegroundColor Cyan
$devs = Get-PnpDevice -PresentOnly | Where-Object { $_.InstanceId -match "VID_08BB&PID_290[02]" }
if (-not $devs) { Write-Host "UM2 not connected." -ForegroundColor Red; exit 1 }
$info = foreach ($d in $devs) {
    $svc = (Get-PnpDeviceProperty -InstanceId $d.InstanceId -KeyName DEVPKEY_Device_Service -ErrorAction SilentlyContinue).Data
    "{0,-8} {1,-12} {2,-35} {3}" -f $d.Status, $svc, $d.FriendlyName, $d.InstanceId
}
$info | Tee-Object -FilePath (Join-Path $out "0-devices.txt")
if (-not ($info -match "WinUSB")) {
    Write-Host "`nWinUSB is not bound to the UM2 yet: run Zadig first (README, step 2)." -ForegroundColor Yellow
    exit 1
}

# 1. descriptors
if ((Step "1. Descriptors" "1-info.txt" "um2test.exe" @("--info")) -ne 0) { exit 1 }

# 2. short run with relaxed settings: does streaming work at all?
Step "2. 30 s, buffer 128, margin 4 ms" "2-relaxed.txt" "um2test.exe" @("--seconds", "30", "--buffer", "128", "--safety", "4") | Out-Null

# 3. the real target: low latency, longer than the 2 minutes where the old driver fails
if (-not $Quick) {
    Step "3. 10 min, buffer $Buffer, margin $Safety ms (play/use the PC normally meanwhile)" "3-stress.txt" "um2test.exe" `
        @("--seconds", "600", "--buffer", "$Buffer", "--safety", "$Safety") | Out-Null
}

# 4. round-trip latency
if ($Loopback) {
    Step "4. Loopback latency (cable OUT -> IN)" "4-loopback.txt" "um2test.exe" `
        @("--seconds", "20", "--buffer", "$Buffer", "--safety", "$Safety", "--loopback") | Out-Null
}

# 5. full ASIO path, as a DAW would use it, with input passed to the output
Step "5. ASIO driver, 60 s, input -> output (plug in the guitar and listen)" "5-asio.txt" "asiohost.exe" `
    @("--seconds", "60", "--buffer", "$Buffer", "--thru") | Out-Null

if (Test-Path $log) { Copy-Item $log $out }
Write-Host "`nResults in $out" -ForegroundColor Green
