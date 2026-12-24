# build-installer.ps1: builds the miner and the desktop app, refreshes dist\
# and makes the Windows installer dist\DGBMiner-GPU-<version>-setup.exe.
#
#   powershell -ExecutionPolicy Bypass -File tools\build-installer.ps1
#
# Needs: the miner's build tools (_build.bat: Visual Studio, CUDA, CMake),
# Rust, and the Tauri build tool (cargo install tauri-cli --version "^2").
# -SkipMiner uses the miner already in dist\ instead of building it.
param([switch]$SkipMiner)

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
$dist = Join-Path $root "dist"
Set-Location $root

function Step($m) { Write-Host "== $m" -ForegroundColor Cyan }

if (-not (Get-Command cargo -ErrorAction SilentlyContinue)) { throw "Rust (cargo) not found" }
cargo tauri --version *> $null
if ($LASTEXITCODE -ne 0) { throw "the Tauri build tool is missing: cargo install tauri-cli --version `"^2`"" }

New-Item -ItemType Directory -Force $dist | Out-Null

if (-not $SkipMiner) {
    Step "building the miner"
    cmd /c "`"$root\_build.bat`""
    if ($LASTEXITCODE -ne 0) { throw "miner build failed" }
    Copy-Item build\dgbminer-gpu.exe, build\dgbminer-gpu.map $dist -Force
}
$miner = Join-Path $dist "dgbminer-gpu.exe"
if (-not (Test-Path $miner)) { throw "dist\dgbminer-gpu.exe not found" }

Step "miner selftest"
$st = & $miner --selftest 2>&1 | Out-String
if ($st -notmatch "ALL PASSED") { Write-Host $st; throw "miner selftest failed" }
Write-Host ((& $miner --version 2>&1 | Select-String "build") -join "")

Copy-Item tools\soak.ps1, tools\gpu-bench.ps1, tools\pool-test.ps1, tools\profile.ps1 $dist -Force

Step "building the app and the installer"
Push-Location gui
try {
    cargo tauri build
    if ($LASTEXITCODE -ne 0) { throw "app/installer build failed" }
} finally { Pop-Location }
Copy-Item gui\target\release\dgbminer-gpu-gui.exe $dist -Force

$setup = Get-ChildItem gui\target\release\bundle\nsis\*-setup.exe |
    Sort-Object LastWriteTime -Descending | Select-Object -First 1
if (-not $setup) { throw "installer not found under gui\target\release\bundle\nsis" }
$version = (Get-Content gui\tauri.conf.json -Raw | ConvertFrom-Json).version

# Windows Defender's machine-learning check has called a Tauri installer a
# trojan (Bearfoos!ml) when it downloads WebView2 at install time; the
# bootstrapper is embedded instead (tauri.conf.json). Scan every build so a
# flagged installer never reaches dist\ or a release.
$out = Join-Path $dist "DGBMiner-GPU-$version-setup.exe"
Remove-Item $out -ErrorAction SilentlyContinue   # never leave an older one behind
$mp = Join-Path $env:ProgramFiles "Windows Defender\MpCmdRun.exe"
if (Test-Path $mp) {
    Step "Windows Defender scan"
    $scan = & $mp -Scan -ScanType 3 -File $setup.FullName -DisableRemediation 2>&1 | Out-String
    if ($LASTEXITCODE -ne 0) {
        Write-Host $scan
        throw "Windows Defender flags the installer; not copied to dist\ (see above)"
    }
    Write-Host "no threats found"
} else {
    Write-Host "Windows Defender not found: installer not scanned" -ForegroundColor Yellow
}
Copy-Item $setup.FullName $out -Force

Step "done"
Write-Host "$out  ($([math]::Round((Get-Item $out).Length / 1MB, 1)) MB)" -ForegroundColor Green
