# Long-run (soak) test for one rig: mines one algo for hours, restarts the
# miner if it exits, records every GPU once a minute, and writes a report.
# Run it on each rig; compare the reports.
#
#   powershell -ExecutionPolicy Bypass -File .\soak.ps1 -Address dgb1q... -Algo odo -Hours 24
#
# Everything goes to a folder soak-<PC>-<algo>-<date>\ next to where you run it:
#   miner.log   the miner's full log (--log-file)
#   soak.csv    one row per GPU per minute (hashrate, temp, power, fan, clock,
#               limits, shares), to open in Excel
#   events.log  starts, exits, restarts, pool disconnects, GPU failures, stalls
#   stall-N.log the end of miner.log at each stall (no accepted share for
#               -StallMin minutes: the miner is then restarted)
#   report.md   summary, also written when you press Ctrl+C
#
# The worker name defaults to this PC's name, so several rigs on one address
# show up separately on the pool. Pool: the miner's DigiHash default for the
# algo unless -Pool is given (DigiHash keeps a 10% pool fee, odo 9.5%; the
# miner takes no fee). Stop any other miner first (GUI or command prompt):
# two miners would share the GPUs.

param(
    [Parameter(Mandatory = $true)][string]$Address,
    [ValidateSet("odo", "qubit", "skein", "scrypt", "sha256d")][string]$Algo = "odo",
    [double]$Hours = 24,
    [string]$Pool = "",
    [int]$ApiPort = 4048,
    [int]$IntervalSec = 60,
    [string]$Worker = $env:COMPUTERNAME,
    [string]$Extra = "",
    [int]$StallMin = 20
)

$ErrorActionPreference = "Stop"
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
$exe = Join-Path $here "dgbminer-gpu.exe"
if (-not (Test-Path $exe)) { $exe = Join-Path $here "..\build\dgbminer-gpu.exe" }
if (-not (Test-Path $exe)) { Write-Host "dgbminer-gpu.exe not found next to this script"; exit 1 }
$exe = (Resolve-Path $exe).Path

$clean = ($Worker -replace '[^A-Za-z0-9_-]', '')
$user = if ($Address.Contains(".") -or -not $clean) { $Address } else { "$Address.$clean" }
$stamp = Get-Date -Format "yyyyMMdd-HHmm"
$dir = Join-Path (Get-Location) ("soak-{0}-{1}-{2}" -f $env:COMPUTERNAME, $Algo, $stamp)
New-Item -ItemType Directory -Force -Path $dir | Out-Null
$minerLog = Join-Path $dir "miner.log"
$csv = Join-Path $dir "soak.csv"
$events = Join-Path $dir "events.log"
$report = Join-Path $dir "report.md"

function Write-Event([string]$text) {
    $line = "{0}  {1}" -f (Get-Date -Format "yyyy-MM-dd HH:mm:ss"), $text
    Add-Content -Path $events -Value $line -Encoding utf8
    Write-Host $line
}

$listening = $null
try { $listening = Get-NetTCPConnection -LocalPort $ApiPort -State Listen -ErrorAction Stop } catch { }
if ($listening) {
    Write-Host "Port $ApiPort is in use: another miner (or the GUI's miner) is running. Stop it first, or pass -ApiPort."
    exit 1
}

"time,uptime_s,gpu,name,hashrate_mhs,temp_c,power_w,fan_pct,clock_mhz,load_pct,limits,paused,failed,total_mhs,accepted,rejected,pool_connected,difficulty" |
    Set-Content -Path $csv -Encoding utf8

# Shares: the miner's counters restart with each miner process, so keep a
# running total over restarts.
$accBase = 0; $rejBase = 0; $lastAcc = 0; $lastRej = 0
$restarts = 0; $samples = 0; $poolDown = 0; $build = ""; $exits = @()
$stalls = 0; $lastAccTotal = 0; $lastAccTime = Get-Date
$gpuStats = @{}   # slot -> @{ name; n; sum; tmax; pmax; fail; thermal }
$wasConnected = $true
$failedNow = @{}

$margs = @($Algo, $user)
if ($Pool) { $margs += $Pool }
# A token for this run only, so the script can end the miner through the API
# the way Ctrl+C does (a --power-limit in -Extra is then put back).
$token = [guid]::NewGuid().ToString("N")
$margs += @("-b", "127.0.0.1:$ApiPort", "--api-token", $token, "--log-file", "`"$minerLog`"")
if ($Extra) { $margs += $Extra }

$start = Get-Date
$deadline = $start.AddHours($Hours)
$p = $null

# Ask the miner to quit (POST /1/quit); kill it if it has not ended in 5 s.
function Stop-Miner {
    if (-not $script:p -or $script:p.HasExited) { return }
    try {
        Invoke-RestMethod -Method Post -Uri "http://127.0.0.1:$ApiPort/1/quit" -TimeoutSec 3 `
            -Headers @{ Authorization = "Bearer $token" } | Out-Null
        [void]$script:p.WaitForExit(5000)
    } catch { }
    if (-not $script:p.HasExited) { Stop-Process -Id $script:p.Id -Force -ErrorAction SilentlyContinue }
}

function Start-Miner {
    $script:p = Start-Process -FilePath $exe -ArgumentList $margs -PassThru -WindowStyle Minimized
    $script:lastAccTime = Get-Date
    Write-Event ("miner started (pid {0}): {1} {2}" -f $script:p.Id, $Algo, $user)
}

Write-Host "DGBMiner GPU: $exe"
Write-Host ("Soak test: {0} for {1} h, a sample every {2} s. Ctrl+C stops it and writes the report." -f $Algo, $Hours, $IntervalSec)
Write-Host "Output: $dir"
Write-Host ""

try {
    Start-Miner
    while ((Get-Date) -lt $deadline) {
        Start-Sleep -Seconds $IntervalSec
        if ($p.HasExited) {
            $code = $p.ExitCode
            $exits += $code
            $accBase += $lastAcc; $rejBase += $lastRej; $lastAcc = 0; $lastRej = 0
            Write-Event "miner exited with code $code; restarting in 10 s (see miner.log)"
            $restarts++
            Start-Sleep -Seconds 10
            Start-Miner
            continue
        }
        $s = $null
        try { $s = Invoke-RestMethod -Uri "http://127.0.0.1:$ApiPort/1/summary" -TimeoutSec 10 } catch { }
        if (-not $s) { Write-Event "no answer from the miner's API"; continue }
        if (-not $build -and $s.build) { $build = $s.build }
        $samples++
        $lastAcc = [int64]$s.shares.accepted; $lastRej = [int64]$s.shares.rejected
        if (-not $s.pool.connected) { $poolDown++ }
        if ($s.pool.connected -ne $wasConnected) {
            Write-Event ($(if ($s.pool.connected) { "pool connected" } else { "pool disconnected" }))
            $wasConnected = $s.pool.connected
        }
        $now = Get-Date -Format "yyyy-MM-dd HH:mm:ss"
        $rows = foreach ($g in $s.gpus) {
            $k = [string]$g.slot
            if (-not $gpuStats.ContainsKey($k)) {
                $gpuStats[$k] = @{ name = $g.name; n = 0; sum = 0.0; tmax = 0; pmax = 0; fail = 0; thermal = 0 }
            }
            $st = $gpuStats[$k]
            if ($g.failed) { $st.fail++ }
            elseif (-not $g.paused) { $st.n++; $st.sum += $g.hashrate }
            if ($g.temp -gt $st.tmax) { $st.tmax = $g.temp }
            if ($g.power -gt $st.pmax) { $st.pmax = $g.power }
            $lim = ($g.throttle -join "+")
            if ($lim -match "thermal") { $st.thermal++ }
            if ($g.failed -and -not $failedNow[$k]) { Write-Event "GPU #$k failed (the miner retries it)" }
            if (-not $g.failed -and $failedNow[$k]) { Write-Event "GPU #$k back" }
            $failedNow[$k] = [bool]$g.failed
            "{0},{1},{2},`"{3}`",{4:F2},{5},{6},{7},{8},{9},{10},{11},{12},{13:F2},{14},{15},{16},{17}" -f `
                $now, $s.uptime, $g.slot, $g.name, ($g.hashrate / 1e6), $g.temp, $g.power, $g.fan, $g.clock,
                $g.util, $lim, $g.paused, $g.failed, ($s.hashrate / 1e6),
                ($accBase + $lastAcc), ($rejBase + $lastRej), $s.pool.connected, $s.pool.difficulty
        }
        Add-Content -Path $csv -Value $rows -Encoding utf8
        $accTotal = $accBase + $lastAcc
        if ($accTotal -ne $lastAccTotal) { $lastAccTotal = $accTotal; $lastAccTime = Get-Date }
        elseif (((Get-Date) - $lastAccTime).TotalMinutes -ge $StallMin) {
            $stalls++
            $keep = Join-Path $dir "stall-$stalls.log"
            try { Get-Content -Path $minerLog -Tail 300 | Set-Content -Path $keep -Encoding utf8 } catch { }
            Write-Event ("STALL: no accepted share for {0} min (hashrate {1:N2} MH/s, pool connected {2}); end of miner.log saved to stall-{3}.log; restarting the miner" -f `
                $StallMin, ($s.hashrate / 1e6), $s.pool.connected, $stalls)
            Stop-Miner
            Start-Sleep -Seconds 5
            $accBase += $lastAcc; $rejBase += $lastRej; $lastAcc = 0; $lastRej = 0
            $restarts++
            Start-Miner
            continue
        }
        $el = (Get-Date) - $start
        Write-Host ("{0:hh\:mm}  {1,9:N2} MH/s  accepted {2}  rejected {3}  restarts {4}" -f `
            $el, ($s.hashrate / 1e6), ($accBase + $lastAcc), ($rejBase + $lastRej), $restarts)
    }
}
finally {
    if ($p -and -not $p.HasExited) {
        Stop-Miner
        Write-Event "miner stopped (end of test)"
    }
    $acc = $accBase + $lastAcc; $rej = $rejBase + $lastRej
    $el = (Get-Date) - $start
    $rejPct = if ($acc + $rej) { "{0:N2}%" -f (100.0 * $rej / ($acc + $rej)) } else { "-" }
    $gpuRows = foreach ($k in ($gpuStats.Keys | Sort-Object { [int]$_ })) {
        $st = $gpuStats[$k]
        $avg = if ($st.n) { "{0:N2} MH/s" -f ($st.sum / $st.n / 1e6) } else { "-" }
        "| #$k | $($st.name) | $avg | $($st.tmax) C | $($st.pmax) W | $($st.thermal) | $($st.fail) |"
    }
    # Windows PowerShell 5.1: Measure-Object -Property cannot read hashtable keys.
    $gpuFails = 0; foreach ($st in $gpuStats.Values) { $gpuFails += $st.fail }
    $verdict = if ($samples -eq 0) { "FAIL: the miner never answered" }
               elseif ($acc -eq 0) { "FAIL: no accepted shares" }
               elseif ($stalls -gt 0) { "Ran, but stalled $stalls time(s) (no accepted share for $StallMin min): see events.log and stall-N.log" }
               elseif ($restarts -gt 0) { "Ran, but the miner restarted $restarts time(s): see events.log and miner.log" }
               elseif ($gpuFails -gt 0) { "Ran, with GPU failures: see events.log" }
               else { "OK" }
    $out = @(
        "# DGBMiner GPU soak test",
        "",
        "PC: $env:COMPUTERNAME  ",
        "Build: $build  ",
        "Exe: $exe  ",
        "Algo: $Algo, user $user  ",
        ("Ran: {0:dd\.hh\:mm} (d.hh:mm) from {1}" -f $el, $start.ToString("yyyy-MM-dd HH:mm")) + "  ",
        "Result: **$verdict**",
        "",
        "| Shares accepted | Rejected | Reject rate | Miner restarts | Stalls | Minutes pool down | Samples |",
        "|---:|---:|---:|---:|---:|---:|---:|",
        "| $acc | $rej | $rejPct | $restarts | $stalls | $poolDown | $samples |",
        "",
        "| GPU | Card | Average | Max temp | Max power | Samples heat-limited | Samples failed |",
        "|---|---|---:|---:|---:|---:|---:|"
    ) + $gpuRows + @(
        "",
        "Exit codes of miner restarts: $(if ($exits.Count) { $exits -join ', ' } else { 'none' })",
        "",
        "Files: soak.csv (per GPU per sample), events.log, miner.log.",
        "Pool fees are the pool's (DigiHash: 10%, odo 9.5%); the miner takes no fee."
    )
    $out | Set-Content -Path $report -Encoding utf8
    Write-Host ""
    $out | ForEach-Object { Write-Host $_ }
    Write-Host ""
    Write-Host "Report: $report"
}
