<#
.SYNOPSIS
  First-run GPU check and benchmark for DGBMiner GPU. Writes one report file.

.DESCRIPTION
  1. Runs --selftest (every kernel on every GPU against the CPU).
  2. Benchmarks every algo, and each kernel variant that has a DGB_* switch,
     for -Seconds each (after -Warmup), sampling the miner's own API.
  3. Records what each GPU picked at startup (odo kernel, qubit AES layout,
     scrypt gap/layout, with their timings) and any warnings.
  The report (Markdown) is meant to be pasted back for tuning.

.EXAMPLE
  powershell -ExecutionPolicy Bypass -File tools\gpu-bench.ps1
  powershell -ExecutionPolicy Bypass -File tools\gpu-bench.ps1 -Quick -Devices 0
  powershell -ExecutionPolicy Bypass -File tools\gpu-bench.ps1 -Full -Seconds 90
#>
param(
  [string]$Exe = "",
  [int]$Seconds = 45,         # measured time per run
  [int]$Warmup = 20,          # ignored time per run (clocks and auto-tuning settle)
  [string]$Devices = "",      # e.g. "0,2"; default all GPUs
  [string[]]$Algos = @("sha256d", "scrypt", "skein", "qubit", "odo"),
  [switch]$Quick,             # defaults only, no variants
  [switch]$Full,              # also every forced scrypt gap/layout and qubit AES layout
  [string]$Out = "",
  [int]$Port = 4071,
  [string]$ExtraArgs = ""     # passed to the miner as-is, e.g. "--no-gpu -t 2"
)

$ErrorActionPreference = "Stop"
# "-Algos skein,odo" arrives as one string under -File.
$Algos = @($Algos | ForEach-Object { $_ -split "," } | ForEach-Object { $_.Trim() } | Where-Object { $_ })
if (-not $Exe) {
  $here = Split-Path -Parent $MyInvocation.MyCommand.Path
  foreach ($c in @("$here\..\build\dgbminer-gpu.exe", "$here\dgbminer-gpu.exe", ".\dgbminer-gpu.exe")) {
    if (Test-Path $c) { $Exe = (Resolve-Path $c).Path; break }
  }
}
if (-not $Exe -or -not (Test-Path $Exe)) { throw "dgbminer-gpu.exe not found; pass -Exe <path>" }
if (-not $Out) { $Out = Join-Path (Get-Location) ("gpu-bench-" + (Get-Date -Format "yyyyMMdd-HHmm") + ".md") }
$tmp = Join-Path $env:TEMP ("dgbbench-" + [guid]::NewGuid().ToString("N").Substring(0, 8))
New-Item -ItemType Directory -Force $tmp | Out-Null

# --- what to run: algo, label, env vars --------------------------------------
$runs = New-Object System.Collections.ArrayList
function Add-Run($algo, $label, $envs) { [void]$runs.Add(@{ algo = $algo; label = $label; env = $envs }) }
foreach ($a in $Algos) {
  Add-Run $a "default" @{}
  if ($Quick) { continue }
  switch ($a) {
    "sha256d" { Add-Run $a "one batch at a time" @{ DGB_SHA_SERIAL = "1" } }
    "skein"  { Add-Run $a "legacy kernel" @{ DGB_SKEIN_LEGACY = "1" } }
    "qubit"  {
      Add-Run $a "legacy kernels" @{ DGB_QUBIT_LEGACY = "1" }
      if ($Full) { foreach ($l in @("4t", "sp32", "sp16", "4t+x", "sp32+x", "sp16+x", "sp16+x6")) { Add-Run $a "kernel $l" @{ DGB_QUBIT_AES = $l } } }
    }
    "odo"    { Add-Run $a "generic kernel" @{ DGB_ODO_GENERIC = "1" }; Add-Run $a "epoch kernel" @{ DGB_ODO_EPOCH = "1" }; Add-Run $a "epoch-mh kernel" @{ DGB_ODO_EPOCH = "mh" }; Add-Run $a "one batch at a time" @{ DGB_ODO_SERIAL = "1" } }
    "scrypt" {
      Add-Run $a "one batch at a time" @{ DGB_SCRYPT_SERIAL = "1" }
      if ($Full) {
        foreach ($g in @("1", "2", "4", "8")) { foreach ($l in @("thread", "warp", "thread6", "warp6")) {
          Add-Run $a "gap $g $l" @{ DGB_SCRYPT_GAP = $g; DGB_SCRYPT_LAYOUT = $l } } }
      }
    }
  }
}

$devArgs = @()
if ($Devices) { $devArgs = @("-d", $Devices) }
if ($ExtraArgs) { $devArgs += ($ExtraArgs -split "\s+" | Where-Object { $_ }) }
$total = $runs.Count * ($Seconds + $Warmup + 5)
Write-Host ("DGBMiner GPU: {0}" -f $Exe)
Write-Host ("{0} benchmark runs, about {1} min. Keep the PC otherwise idle." -f $runs.Count, [math]::Ceiling($total / 60 + 1))

$report = New-Object System.Text.StringBuilder
function W($s) { [void]$report.AppendLine($s) }

W "# DGBMiner GPU GPU benchmark"
W ""
W ("Date: {0}  " -f (Get-Date -Format "yyyy-MM-dd HH:mm"))
W ("Exe: {0} ({1:yyyy-MM-dd HH:mm})  " -f (Split-Path -Leaf $Exe), (Get-Item $Exe).LastWriteTime)
W ("Run: {0} s measured after {1} s warm-up per run{2}" -f $Seconds, $Warmup, $(if ($Devices) { ", devices $Devices" } else { "" }))
W ""

# --- system ------------------------------------------------------------------
W "## System"
W ""
$smi = Get-Command nvidia-smi -ErrorAction SilentlyContinue
if ($smi) {
  W '```'
  try {
    & $smi.Source --query-gpu=index,name,driver_version,vbios_version,pcie.link.gen.max,pcie.link.width.current,power.limit,clocks.max.sm,clocks.max.mem,memory.total --format=csv 2>&1 | ForEach-Object { W $_ }
  } catch { W "nvidia-smi failed: $_" }
  W '```'
} else { W "nvidia-smi not found." }
$cpu = (Get-CimInstance Win32_Processor | Select-Object -First 1).Name
W ("CPU: {0}  " -f $cpu)
W ("OS: {0}" -f (Get-CimInstance Win32_OperatingSystem).Caption)
W ""

# --- selftest ----------------------------------------------------------------
Write-Host "Selftest..."
W "## Selftest"
W ""
$stOut = Join-Path $tmp "selftest.txt"
# Show its lines as they come, and never wait forever: the miner's own
# watchdog ends a stuck step after 3 minutes; this is the backstop.
$p = Start-Process -FilePath $Exe -ArgumentList (@("--selftest") + $devArgs) -NoNewWindow -PassThru `
       -RedirectStandardOutput $stOut -RedirectStandardError "$stOut.err"
$null = $p.Handle   # PS 5.1: keeps ExitCode readable after exit
$stDeadline = (Get-Date).AddMinutes(15)
$shown = 0          # characters of the output already printed
$timedOut = $false
while ($true) {
  $done = $p.HasExited
  [string]$raw = ""
  try { $fs = [IO.File]::Open($stOut, "Open", "Read", "ReadWrite"); $raw = (New-Object IO.StreamReader($fs)).ReadToEnd(); $fs.Close() } catch { }
  # only whole lines; the rest is still being written
  [int]$end = $raw.LastIndexOf("`n") + 1
  if ($done) { $end = $raw.Length }
  if ($end -gt $shown) {
    foreach ($line in ($raw.Substring($shown, $end - $shown).TrimEnd() -split "`r?`n")) { Write-Host ("  " + $line) }
    $shown = $end
  }
  if ($done) { break }
  if ((Get-Date) -gt $stDeadline) {
    Stop-Process -Id $p.Id -Force -ErrorAction SilentlyContinue
    $timedOut = $true
    Write-Host "  selftest did not finish in 15 minutes; stopped it"
    break
  }
  Start-Sleep -Milliseconds 500
}
$st = @(Get-Content $stOut -ErrorAction SilentlyContinue) + @(Get-Content "$stOut.err" -ErrorAction SilentlyContinue)
if ($timedOut) { $st += "*** selftest stopped by gpu-bench.ps1 after 15 minutes ***" }
W '```'
$st | ForEach-Object { W $_ }
W '```'
$stPass = ($st -match "ALL PASSED").Count -gt 0
W ("Selftest: **{0}** (exit code {1})" -f $(if ($stPass) { "PASSED" } else { "FAILED" }), $p.ExitCode)
W ""
Write-Host ("Selftest {0}" -f $(if ($stPass) { "passed" } else { "FAILED (benchmarks run anyway; see report)" }))

# --- benchmarks --------------------------------------------------------------
function Format-Hash([double]$h) {
  $u = @("H/s", "kH/s", "MH/s", "GH/s", "TH/s"); $i = 0
  while ($h -ge 1000 -and $i -lt 4) { $h /= 1000; $i++ }
  return ("{0:N2} {1}" -f $h, $u[$i])
}

$rows = New-Object System.Collections.ArrayList
$notes = New-Object System.Collections.ArrayList
$n = 0
foreach ($r in $runs) {
  $n++
  Write-Host ("[{0}/{1}] {2} ({3})" -f $n, $runs.Count, $r.algo, $r.label)
  foreach ($k in $r.env.Keys) { Set-Item "env:$k" $r.env[$k] }
  $log = Join-Path $tmp ("run{0}.log" -f $n)
  $margs = @($r.algo, "--benchmark", "-b", "127.0.0.1:$Port", "--time-limit", [string]($Warmup + $Seconds + 30)) + $devArgs
  $proc = Start-Process -FilePath $Exe -ArgumentList $margs -NoNewWindow -PassThru `
            -RedirectStandardOutput $log -RedirectStandardError "$log.err"
  foreach ($k in $r.env.Keys) { Remove-Item "env:$k" }

  Start-Sleep -Seconds $Warmup
  $samples = @{}     # slot -> list of summary gpu objects
  $totals = @()
  $deadline = (Get-Date).AddSeconds($Seconds)
  while ((Get-Date) -lt $deadline -and -not $proc.HasExited) {
    try {
      $s = Invoke-RestMethod -Uri "http://127.0.0.1:$Port/1/summary" -TimeoutSec 3
      $totals += [double]$s.hashrate
      foreach ($g in $s.gpus) {
        if (-not $samples.ContainsKey($g.slot)) { $samples[$g.slot] = New-Object System.Collections.ArrayList }
        [void]$samples[$g.slot].Add($g)
      }
    } catch { }
    Start-Sleep -Seconds 3
  }
  $died = $proc.HasExited
  if (-not $died) { Stop-Process -Id $proc.Id -Force -ErrorAction SilentlyContinue }
  Start-Sleep -Seconds 2

  $lines = @(Get-Content $log -ErrorAction SilentlyContinue) + @(Get-Content "$log.err" -ErrorAction SilentlyContinue)
  # What each GPU picked, plus anything that went wrong.
  $picks = $lines | Where-Object { $_ -match "GPU #\d+: (odo key|odo kernel|qubit AES|qubit stages|scrypt|skein|sha256d)" -or $_ -match "(?i)fail|mismatch|error|retry" }
  foreach ($l in $picks) { [void]$notes.Add(("{0} ({1}): {2}" -f $r.algo, $r.label, ($l -replace "^\[[^\]]*\]\s*", ""))) }
  if ($died) { [void]$notes.Add(("{0} ({1}): miner exited early" -f $r.algo, $r.label)) }

  if ($samples.Count -eq 0) {   # no GPU rows (CPU run, or the miner never came up)
    $avg = ($totals | Measure-Object -Average).Average
    $nocuda = @($lines | Where-Object { $_ -match "CUDA failed to start|No CUDA devices detected" }).Count -gt 0
    [void]$rows.Add(@($r.algo, $r.label, $(if ($nocuda) { "CPU fallback (no GPU)" } else { "total (no GPU data)" }),
      $(if ($avg) { Format-Hash $avg } else { "no data" }), "-", "-", "-", "-", "-", "-"))
    if ($nocuda) {
      # A crashed GPU can leave CUDA unusable until a restart; later runs would only measure the CPU.
      [void]$notes.Add("STOPPED: CUDA found no usable GPU, so the remaining runs were skipped. Check Event Viewer (Windows Logs > System, source nvlddmkm) around this time, restart the PC, then run again.")
      Write-Host "CUDA found no usable GPU: stopping. Restart the PC and run again." -ForegroundColor Red
      break
    }
    continue
  }
  foreach ($slot in ($samples.Keys | Sort-Object)) {
    $l = $samples[$slot]
    $hr = ($l | Where-Object { $_.hashrate -gt 0 } | Measure-Object -Property hashrate -Average).Average
    $t = ($l | Where-Object { $_.temp -ge 0 } | Measure-Object -Property temp -Maximum).Maximum
    $w = ($l | Where-Object { $_.power -gt 0 } | Measure-Object -Property power -Average).Average
    $c = ($l | Where-Object { $_.clock -gt 0 } | Measure-Object -Property clock -Average).Average
    $u = ($l | Where-Object { $_.util -ge 0 } | Measure-Object -Property util -Average).Average
    $lim = (@($l | ForEach-Object { $_.throttle } | Where-Object { $_ }) | Select-Object -Unique) -join ", "
    $name = "#{0} {1}" -f $slot, ($l[0].name -replace "NVIDIA GeForce ", "")
    [void]$rows.Add(@($r.algo, $r.label, $name,
      $(if ($hr) { Format-Hash $hr } else { "0" }),
      $(if ($w) { "{0:N0} W" -f $w } else { "-" }),
      $(if ($hr -and $w) { (Format-Hash ($hr / $w)) + "/W" } else { "-" }),
      $(if ($t -ne $null) { "{0} C" -f $t } else { "-" }),
      $(if ($c) { "{0:N0} MHz" -f $c } else { "-" }),
      $(if ($u -ne $null) { "{0:N0} %" -f $u } else { "-" }),
      $(if ($lim) { $lim } else { "-" })))
  }
}

W "## Hashrate"
W ""
W "| Algo | Variant | GPU | Hashrate | Power | Per watt | Max temp | SM clock | GPU load | Limited by |"
W "|---|---|---|---:|---:|---:|---:|---:|---:|---|"
foreach ($row in $rows) { W ("| " + ($row -join " | ") + " |") }
W ""
W 'GPU load is the share of time a kernel was running. Below about 98% the GPU waits on the host between batches; "Limited by" shows the power limit or temperature holding the clock down.'
W ""
W "## Startup picks and warnings"
W ""
W '```'
$notes | Select-Object -Unique | ForEach-Object { W $_ }
W '```'

[System.IO.File]::WriteAllText($Out, $report.ToString(), (New-Object System.Text.UTF8Encoding($false)))
Remove-Item -Recurse -Force $tmp -ErrorAction SilentlyContinue
Write-Host ""
Write-Host "Report: $Out"
