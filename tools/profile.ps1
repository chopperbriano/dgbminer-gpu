<#
.SYNOPSIS
  Profile the mining kernels with NVIDIA Nsight Compute (ncu), for tuning.

.DESCRIPTION
  For each algo: runs the miner in --benchmark mode on one GPU under ncu,
  lets it reach steady mining (skips the start-up checks and timing), then
  profiles a few batches with the full metric set (memory and ALU
  throughput, cache hit rates, warp stall reasons, registers, occupancy).
  Takes a few minutes per algo; no pool, no wallet.

  Writes one folder with <algo>.ncu-rep per algo plus a text summary.
  Send the .ncu-rep files back: they open with ncu on any PC, GPU or not.

  Needs:
  - Nsight Compute (comes with the CUDA Toolkit, or on its own from
    https://developer.nvidia.com/nsight-compute). Found automatically, or
    pass -Ncu <path to ncu.bat or ncu.exe>.
  - Access to the GPU performance counters. If the report says
    ERR_NVGPUCTRPERM: run this from an Administrator PowerShell, or in the
    NVIDIA Control Panel enable Developer > Manage GPU Performance Counters >
    "Allow access to the GPU performance counters to all users".
  - Stop any other miner first (the GPU must be otherwise idle).

.EXAMPLE
  powershell -ExecutionPolicy Bypass -File tools\profile.ps1
  powershell -ExecutionPolicy Bypass -File tools\profile.ps1 -Algos qubit -Device 1
#>
param(
  [string]$Exe = "",
  [string]$Ncu = "",
  [string[]]$Algos = @("qubit", "scrypt", "odo", "skein", "sha256d"),
  [int]$Device = 0,
  [int]$Skip = 300,       # kernel launches to let pass first (start-up checks, timing)
  [int]$Count = 6,        # kernel launches to profile (qubit: 3 per batch, scrypt: 3)
  [string]$Out = ""
)

$ErrorActionPreference = "Stop"
$Algos = @($Algos | ForEach-Object { $_ -split "," } | ForEach-Object { $_.Trim() } | Where-Object { $_ })
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
if (-not $Exe) {
  foreach ($c in @("$here\..\build\dgbminer-gpu.exe", "$here\dgbminer-gpu.exe", ".\dgbminer-gpu.exe")) {
    if (Test-Path $c) { $Exe = (Resolve-Path $c).Path; break }
  }
}
if (-not $Exe -or -not (Test-Path $Exe)) { throw "dgbminer-gpu.exe not found; pass -Exe <path>" }

if (-not $Ncu) {
  $cands = @()
  $cmd = Get-Command ncu -ErrorAction SilentlyContinue
  if ($cmd) { $cands += $cmd.Source }
  foreach ($root in @("$env:ProgramFiles\NVIDIA Corporation", "$env:ProgramFiles\NVIDIA GPU Computing Toolkit\CUDA")) {
    if (Test-Path $root) {
      $cands += Get-ChildItem $root -Recurse -Depth 3 -Include ncu.bat, ncu.exe -ErrorAction SilentlyContinue |
        Sort-Object FullName -Descending | ForEach-Object { $_.FullName }
    }
  }
  $Ncu = $cands | Select-Object -First 1
}
if (-not $Ncu -or -not (Test-Path $Ncu)) {
  throw "Nsight Compute (ncu) not found. Install it (CUDA Toolkit, or developer.nvidia.com/nsight-compute) or pass -Ncu <path>"
}

if (-not $Out) { $Out = Join-Path (Get-Location) ("profile-" + (Get-Date -Format "yyyyMMdd-HHmm")) }
New-Item -ItemType Directory -Force $Out | Out-Null
$summary = Join-Path $Out "summary.txt"
"DGBMiner GPU profile, $(Get-Date -Format s)" | Out-File $summary -Encoding utf8
"miner: $Exe" | Out-File $summary -Append -Encoding utf8
"ncu:   $Ncu" | Out-File $summary -Append -Encoding utf8
& $Exe --version 2>&1 | Select-Object -First 1 | Out-File $summary -Append -Encoding utf8

foreach ($a in $Algos) {
  Write-Host "== $a (GPU $Device): profiling $Count kernel launches after $Skip ..."
  $rep = Join-Path $Out $a
  $log = Join-Path $Out "$a-ncu.log"
  # The miner runs until --time-limit; ncu stops profiling after -Count.
  $nargs = @("--target-processes", "all", "--devices", "$Device",
            "--launch-skip", "$Skip", "--launch-count", "$Count",
            "--set", "full", "--import-source", "no",
            "--export", $rep, "--force-overwrite",
            $Exe, $a, "--benchmark", "-d", "$Device", "--time-limit", "120", "--no-api")
  & $Ncu @nargs *> $log
  if (-not (Test-Path "$rep.ncu-rep")) {
    Write-Host "   no report: see $log"
    "== ${a}: no report (see $a-ncu.log)" | Out-File $summary -Append -Encoding utf8
    Get-Content $log -Tail 15 | Out-File $summary -Append -Encoding utf8
    continue
  }
  "" | Out-File $summary -Append -Encoding utf8
  "== $a" | Out-File $summary -Append -Encoding utf8
  & $Ncu --import "$rep.ncu-rep" --page details --print-units base `
      --section SpeedOfLight --section Occupancy --section LaunchStats 2>&1 |
    Out-File $summary -Append -Encoding utf8
  Write-Host "   $rep.ncu-rep"
}
Write-Host ""
Write-Host "Done. Send the folder $Out (the .ncu-rep files and summary.txt)."
