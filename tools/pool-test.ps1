# Live pool test: mines each algo on a real pool for a few minutes and reports
# accepted / rejected shares, so every algo is checked end to end (GPU kernel,
# target, share submission), not just against the CPU as in --selftest.
#
#   powershell -ExecutionPolicy Bypass -File .\pool-test.ps1 -Address dgb1q...
#
# Default pool: the miner's built-in DigiHash default for each algo (pool fee
# 10%, odo 9.5%; the miner itself takes no fee). sha256d is left out by
# default: at DigiHash's lowest sha256d difficulty a GPU finds a share only
# every few hours. Add it with -Algos ... and -Minutes 240 if you want it.

param(
    [Parameter(Mandatory = $true)][string]$Address,
    [string[]]$Algos = @("odo", "qubit", "skein", "scrypt"),
    [int]$Minutes = 3,
    [string]$Pool = "",
    [int]$ApiPort = 4048,
    [string]$Worker = "pooltest"
)

$ErrorActionPreference = "Stop"
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
$exe = Join-Path $here "dgbminer-gpu.exe"
if (-not (Test-Path $exe)) { $exe = Join-Path $here "..\build\dgbminer-gpu.exe" }
if (-not (Test-Path $exe)) { Write-Host "dgbminer-gpu.exe not found next to this script"; exit 1 }
$exe = (Resolve-Path $exe).Path

$user = if ($Address.Contains(".")) { $Address } else { "$Address.$Worker" }
$stamp = Get-Date -Format "yyyyMMdd-HHmm"
$report = Join-Path (Get-Location) "pool-test-$stamp.md"
$rows = @()

Write-Host "DGBMiner GPU: $exe"
Write-Host ("{0} algos x {1} min, about {2} min. Each run opens its own miner window." -f $Algos.Count, $Minutes, ($Algos.Count * ($Minutes + 0.5)))

foreach ($algo in $Algos) {
    $margs = @($algo, $user)
    if ($Pool) { $margs += $Pool }
    $margs += @("-b", "127.0.0.1:$ApiPort")
    Write-Host ""
    Write-Host "[$algo] mining for $Minutes min ..."
    $p = Start-Process -FilePath $exe -ArgumentList $margs -PassThru -WindowStyle Minimized
    $deadline = (Get-Date).AddMinutes($Minutes)
    $s = $null
    while ((Get-Date) -lt $deadline -and -not $p.HasExited) {
        Start-Sleep -Seconds 15
        try { $s = Invoke-RestMethod -Uri "http://127.0.0.1:$ApiPort/1/summary" -TimeoutSec 5 } catch { }
        if ($s) {
            Write-Host ("  {0,4:N0} s  {1}  accepted {2}  rejected {3}  {4:N2} MH/s" -f `
                $s.uptime, $s.pool.url, $s.shares.accepted, $s.shares.rejected, ($s.hashrate / 1e6))
        }
    }
    $exited = $p.HasExited
    if (-not $exited) { Stop-Process -Id $p.Id -Force }

    if ($s) {
        $acc = [int]$s.shares.accepted; $rej = [int]$s.shares.rejected
        $gpus = ($s.gpus | ForEach-Object { "#{0} {1:N2} MH/s" -f $_.slot, ($_.hashrate / 1e6) }) -join ", "
        $verdict = if ($acc -gt 0 -and $rej -eq 0) { "OK" }
                   elseif ($acc -gt 0) { "OK, some rejected" }
                   elseif ($rej -gt 0) { "FAIL: only rejects" }
                   else { "no shares yet" }
        $rows += "| $algo | $($s.pool.url) | $acc | $rej | {0:N2} MH/s | $gpus | $verdict |" -f ($s.hashrate / 1e6)
    } else {
        $why = if ($exited) { "miner exited (code $($p.ExitCode))" } else { "no API answer" }
        $rows += "| $algo | | | | | | FAIL: $why |"
    }
    Start-Sleep -Seconds 3
}

$out = @(
    "# DGBMiner GPU pool test",
    "",
    "Date: $(Get-Date -Format 'yyyy-MM-dd HH:mm')  ",
    "Exe: $exe  ",
    "User: $user, $Minutes min per algo",
    "",
    "| Algo | Pool | Accepted | Rejected | Hashrate | Per GPU | Result |",
    "|---|---|---:|---:|---:|---|---|"
) + $rows + @(
    "",
    "Pool fees are the pool's (DigiHash: 10%, odo 9.5%); the miner takes no fee."
)
$out | Set-Content -Path $report -Encoding utf8
Write-Host ""
$out | ForEach-Object { Write-Host $_ }
Write-Host ""
Write-Host "Report: $report"
