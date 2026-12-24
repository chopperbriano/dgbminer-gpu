# DGBMiner GPU for Windows

A DigiByte miner for **NVIDIA GPUs** (CUDA), Windows x64. GPU kernels for all five
DigiByte algorithms: **sha256d**, **scrypt**, **skein**, **qubit**, and **odo** (odocrypt).
A CPU fallback is built in (`--no-gpu`).

**Supported cards:** GTX 900 series (Maxwell) and newer: GTX 10, GTX 16 / RTX 20,
RTX 30, RTX 40, RTX 50, Titan V, plus A100/H100. One exe covers them all. Cards
newer than RTX 50 run through the driver's JIT. Build with the **CUDA 12.x**
toolkit: CUDA 13 dropped GTX 900/10 support. The NVIDIA driver must be R525
or newer (R575+ recommended). R580 is the last driver branch for GTX 900/10
and Titan V, so those cards stay on it.

**No miner fee.** DGBMiner GPU has no developer fee or donation: every share
is mined for your address. The only fee is the one your pool keeps (see
[Default pool](#mining)).

Driver versions, power limits and known hardware problems:
[docs/DRIVERS.md](docs/DRIVERS.md).

## Quick install

**[⬇ Download the installer (DGBMiner-GPU-setup.exe)](https://github.com/chopperbriano/dgbminer-gpu/releases/latest/download/DGBMiner-GPU-setup.exe)**
· [all downloads and release notes](https://github.com/chopperbriano/dgbminer-gpu/releases/latest)

Run it, open **DGBMiner-GPU** from the Start menu, enter your DigiByte wallet
in **Settings** and press **Save and start**. No administrator rights needed.
Windows may say "Windows protected your PC" (the installer is not
code-signed): choose *More info*, then *Run anyway*. The release also has a
zip with the programs alone, for a copy without installing.

## The programs

| Program | What it is |
|---|---|
| **`dgbminer-gpu-gui.exe`** | The desktop app: enter your wallet, press Start. Runs the miner for you and shows its dashboard and log. |
| **`dgbminer-gpu.exe`** | The miner itself, a command-line program. The app needs it; you can also run it on its own. |
| `gpu-bench.ps1`, `pool-test.ps1`, `soak.ps1`, `profile.ps1` | Optional PowerShell tools: benchmark, pool check, long-run test, kernel profiling. |

Keep `dgbminer-gpu-gui.exe` and `dgbminer-gpu.exe` in the same folder.

## Quick start with the desktop app

1. Run **`DGBMiner-GPU-setup.exe`** ([download](https://github.com/chopperbriano/dgbminer-gpu/releases/latest/download/DGBMiner-GPU-setup.exe)), then open **DGBMiner-GPU** from the
   Start menu or the desktop. (If Windows says "Windows protected your PC",
   choose *More info*, then *Run anyway*: the installer is not code-signed.
   If your antivirus quarantines `dgbminer-gpu.exe`, which happens to most
   crypto miners, allow it in the antivirus.) It installs into
   `%LOCALAPPDATA%\DGBMiner-GPU` (no spaces in the path), for your Windows
   account only, needs no administrator rights, and is removed from
   *Settings → Apps*. Without the installer: put `dgbminer-gpu.exe` and
   `dgbminer-gpu-gui.exe` in one folder and double-click
   **`dgbminer-gpu-gui.exe`**.
2. Open **Settings**, enter your DigiByte wallet address and pick the
   algorithm (odo suits GPUs best). The pool is filled in for you (DigiHash);
   you can type another stratum pool instead.
3. Press **Save and start**. Later, the **Start** / **Stop** button in the top
   bar runs and stops the miner.
4. Watch the **Dashboard** tab: hashrate per GPU, accepted shares,
   temperature and power. The **Log** tab shows the miner's output.

Every card is used and tuned automatically. Your settings are kept, and
"Start mining when the app opens" is in Settings. More in
[Desktop app (GUI)](#desktop-app-gui).

## Quick start from the command line

```powershell
.\dgbminer-gpu.exe odo dgb1qYOURADDRESS                  # all GPUs, default pool
.\dgbminer-gpu.exe odo dgb1qYOURADDRESS -b 4048          # plus a dashboard at http://127.0.0.1:4048/
.\dgbminer-gpu.exe --selftest                            # check a new build on your GPUs
```

See [Mining](#mining) for every option.

---

## Build (Windows x64)

### Prerequisites

| Tool | Install |
|---|---|
| **Visual Studio 2022+ Build Tools** (with C++ workload) | `winget install Microsoft.VisualStudio.2022.BuildTools --override "--add Microsoft.VisualStudio.Workload.VCTools --includeRecommended"` |
| **CUDA Toolkit 12.x** (12.8+ for RTX 50; not 13.x, which drops GTX 900/10) | https://developer.nvidia.com/cuda-toolkit-archive |
| **VSCode** + **CMake Tools** + **C/C++** extensions | (VSCode will prompt via `.vscode/extensions.json`) |

CMake, Ninja, and MSVC are all included with the VS Build Tools C++ workload.

### Build in VSCode (recommended)

1. Open this folder in VSCode.
2. When prompted, select the **Visual Studio Community/BuildTools 2022 Release - amd64** kit.
3. Press **F7** (or Ctrl+Shift+P → `CMake: Build`).
4. The binary lands at `build/dgbminer-gpu.exe`.

### Build from the command line

From a Developer PowerShell / `x64 Native Tools Command Prompt`:

```powershell
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

The resulting `build/dgbminer-gpu.exe` is a self-contained ~13 MB executable with every GPU generation included. Networking uses Windows' own Winsock and TLS (Schannel), so there is no libcurl or OpenSSL dependency.

---

### Build the installer

    powershell -ExecutionPolicy Bypass -File tools\build-installer.ps1

Builds the miner, runs its selftest, builds the desktop app and makes
`dist\DGBMiner-GPU-<version>-setup.exe` (Tauri's NSIS installer: the app, the
miner and the `.ps1` tools in one folder, Start-menu and desktop shortcuts,
WebView2 installed if missing, an uninstaller). Needs the Tauri build tool
once: `cargo install tauri-cli --version "^2"`. The version comes from
`gui/tauri.conf.json`. `-SkipMiner` packs the miner already in `dist\`.

## Install or move to another PC

There is no installer. Copy these into one folder:

| File | Needed |
|---|---|
| `dgbminer-gpu.exe` | yes: the miner (no DLLs, everything is linked in) |
| `dgbminer-gpu-gui.exe` | for the desktop app; finds the miner in the same folder |
| `gpu-bench.ps1` | for benchmarks and the selftest report |
| `pool-test.ps1` | to check each algo on a real pool (accepted shares) |
| `soak.ps1` | long-run test of one rig: restarts, per-minute CSV, report |
| `profile.ps1` | no: kernel profiling with Nsight Compute, for tuning |
| `dgbminer-gpu.map` | no: only to read a crash address |

- **NVIDIA driver** R525 or newer (R575+ recommended); see
  [docs/DRIVERS.md](docs/DRIVERS.md). Run `dgbminer-gpu.exe --selftest` once
  on the new PC.
- **Windows Defender** often flags any crypto miner as "potentially unwanted"
  (`PUA:Win32/CoinMiner`) and quarantines it. If the exe disappears, restore
  it from Protection history and add an exclusion for the folder.
- **SmartScreen:** the exes are not code-signed, so the first start may say
  "Windows protected your PC". Choose *More info*, then *Run anyway*.
- **Scripts:** if PowerShell blocks `gpu-bench.ps1`, run it with
  `powershell -ExecutionPolicy Bypass -File gpu-bench.ps1`.
- **Settings stay with the Windows user, not the exe.** The app keeps them in
  `%APPDATA%\org.dgbminergpu.gui\settings.json`; copy that file to keep
  them, or enter wallet and pool again.
- **Power limit** (`--power-limit`, the app's slider, or `nvidia-smi -pl`)
  is per PC and resets at every reboot. Setting it needs administrator
  rights.
- **First odo start** on a GPU takes a few seconds more: the driver compiles
  that epoch's kernels and the miner times them (`odo kernel ...` in the log).

**Upgrading from an earlier build:** the programs are now `dgbminer-gpu.exe`
and `dgbminer-gpu-gui.exe`. Delete the old `dgbminergpu.exe` and
`dgbminergpu-gui.exe` (from 1.x: `dgbminer-gui.exe`) and update shortcuts.
App settings carry over. From 1.x, a config file named `cpuminer-conf.json`
must be renamed to `dgbminergpu.json` (the miner reads
`%APPDATA%\dgbminergpu\dgbminergpu.json`, then `dgbminergpu.json` beside
the exe).

## Mining

The miner connects to **stratum pools only**. Solo mining against a local
DigiByte node (getblocktemplate / getwork) is not supported.

```powershell
# dgbminer-gpu ALGO ADDRESS [POOL] -- all GPUs, each tuned automatically
.\dgbminer-gpu.exe odo dgb1qYOURADDRESS                      # default pool (DigiHash)
.\dgbminer-gpu.exe odo dgb1qYOURADDRESS pool.example.com:3333

# Name the rig (ADDRESS.name), use only GPUs 0 and 2, TLS pool
.\dgbminer-gpu.exe skein dgb1qYOURADDRESS.rig1 stratum+ssl://pool.example.com:4433 -d 0,2

# Also keep the log in a file (appended, flushed every line)
.\dgbminer-gpu.exe odo dgb1qYOURADDRESS --log-file miner.log
```

**Worker name:** an address without `.name` gets this PC's name added
(`dgb1q....RIG-PC`), so several rigs on one address show up as separate
workers on the pool. Add `.name` yourself to choose it.

**Sleep:** while it runs, the miner keeps Windows from going to sleep (the
screen can still turn off). Windows lifts this when the miner exits.

The log's first line and `--version` name the build (`build 1a2b3c4`, the git
commit; `+` means uncommitted changes), so logs and reports from several
rigs can be matched to the exact build.

**Default pool:** with no POOL, the miner (and the GUI's pool field) uses
[DigiHash](https://digihash.digibyte.io/getting_started). DigiHash has three
ports per algorithm with different starting difficulty; the miner uses the one
that suits a GPU rig:

| Algo | Pool | Starting difficulty | DigiHash pool fee |
|---|---|---:|---:|
| sha256d | `digihash.digibyte.io:3008` | 25000 | 10% |
| scrypt | `digihash.digibyte.io:3009` | 8192 | 10% |
| skein | `digihash.digibyte.io:3259` | 10 | 10% |
| qubit | `digihash.digibyte.io:3036` | 1 | 10% |
| odo | `digihash.digibyte.io:3037` | 1 | 9.5% |

These fees are DigiHash's pool fees, taken by the pool from its payouts.
DGBMiner GPU itself takes no fee, on DigiHash or any other pool. The pool then
adjusts the difficulty. Payouts are automatic from 25 DGB; see
your stats at `digihash.digibyte.io/workers/YOUR-ADDRESS`. On sha256d a GPU is
slow against a pool sized for ASICs: at difficulty 25000 an RTX 4090 (about
9 GH/s) finds a share about every 3 hours. Mine odo, qubit or skein on GPUs.
Not the lowest ports (skein 3011, qubit 3012, odo 3013, from 0.001 or 0.01):
a modern GPU sends the pool hundreds of shares a second there, and the pool
stops answering before it raises the difficulty. The miner warns when it sends
more than 120 shares a minute. Ports, difficulties and fees were taken from
DigiHash's page and its published pool config on 2026-12-16; if they change,
give the pool on the command line.

**Backup pools:** list more pools after the first, separated by commas, or
add `--pool URL` for each. After 3 failed connects in a row the miner moves to
the next pool. While it's on a backup it checks the first pool every 2 minutes
and goes back as soon as that pool answers.

```powershell
.\dgbminer-gpu.exe odo dgb1qYOURADDRESS main.pool.com:3333,backup.pool.com:3333
```

`ALGO` is one of `odo`, `qubit`, `skein`, `scrypt`, `sha256d`. `POOL` is
`host:port` (plain stratum) or a `stratum+tcp://` / `stratum+ssl://` URL;
`--pool URL` also works. The password defaults to `x` (override with `-p` if
your pool uses it for options). `--help` lists the common options and
`--help-all` lists every option.

Check what the miner resolved without connecting:

```powershell
.\dgbminer-gpu.exe odo dgb1qYOURADDRESS pool.example.com:3333 --dry-run
```

Useful options:

| Option | Meaning |
|---|---|
| `-d 0,2` | use only these GPUs (default: all detected) |
| `-i`, `--gpu-intensity N[,N..]` | Usually leave this out. By default (`auto`) each GPU times its launches and picks a batch size that takes about 60 ms. That keeps any card, old or new, busy without stale shares, desktop stutter or Windows driver resets. Pass `N` to fix the batch at 2^N nonces per launch instead, or one value per GPU in `-d` order, e.g. `--gpu-intensity 22,20`. sha256d/skein use N+2, qubit N-1 (capped by free VRAM). scrypt always sizes itself from free VRAM. |
| `--testnet` | DigiByte testnet (odo key changes daily instead of every 10 days) |
| `--selftest` | check every algorithm's code on the CPU and on each GPU, then exit |
| `-b 4048` | JSON status (hashrate, temperature, power, shares per GPU) at `http://127.0.0.1:4048/1/summary`, for GUIs and rig managers |
| `--api-token T` | allow pause/resume through the API (see below) |
| `--paused` | start with every GPU paused; resume through the API |
| `--no-gpu` | CPU mining |

### Multiple GPUs

Every detected NVIDIA GPU gets its own mining thread and its own slice of the
nonce space, so cards never duplicate work. Mixed models are fine: each GPU
sizes its own batches automatically. GPU threads sleep while their
kernel runs (blocking sync), so a multi-GPU rig does not burn one CPU core per
card. The GPU that drives your monitor gets shorter batches (about 15 ms
instead of 60, logged as "drives a display"), so the desktop stays responsive
and windows can be moved and resized even on odo, whose batch is a single
kernel; batches are queued one ahead, so this costs almost no hashrate
(`DGB_DISPLAY_BATCH_MS=60` turns it off, `-i` sets fixed batches instead).
Every 60 seconds the log prints each GPU's hashrate and the rig total. If
one GPU fails (driver reset, unstable overclock, out of memory) it is reset and
retried after 5 s, then 10, 20 ... up to 5 minutes while it keeps failing; the
others keep mining, and the log says "recovered" when it is back.

### Power limit

`--power-limit=PCT` sets every GPU the miner uses to PCT% (1-100) of that
card's default power limit, before mining starts; 100 is the default. The
log shows the result per GPU, e.g. `GPU #0: power limit 360 W (80% of the
450 W default; card allows 150-600 W)`. A value under the card's minimum
is raised to the minimum (an RTX 4090 goes no lower than about a third).

```powershell
.\dgbminer-gpu.exe qubit dgb1qYOURADDRESS --power-limit 85
```

- **Needs administrator rights:** run the command prompt (or the app) as
  administrator. Without them the miner logs a warning and mines at the
  card's current limit.
- **Put back when the miner stops** with Ctrl+C, `--time-limit`, the app's
  Stop button, closing the app, or `POST /1/quit`. A crash, a killed process
  or a power cut leaves the lower limit in place until the next reboot (or
  the next start with `--power-limit 100`).
- Mining GPUs are usually power-bound (an RTX 4090 sits at its 450 W limit
  on qubit), so a lower limit costs some hashrate but often less than the
  watts it saves. Try 80-90% and compare H/s per watt on the dashboard.

### Dashboard

With `-b 4048` the miner also serves a dashboard at http://127.0.0.1:4048/ :
total hashrate, shares and reject rate, total power and efficiency, a
10-minute chart with one line per GPU, a card per GPU (hashrate, status,
temperature, power, fan, clock; "Heat-limited" when the card is throttling
on temperature), and the pool with its connection, DigiHash's pool fee and
a link to the wallet's stats page on DigiHash. With `--api-token` set,
paste the token under "Switch pool" to use the pause/resume buttons and
switch pools. The page is built into the exe (no internet
needed) and talks only to the miner's own API.

### Desktop app (GUI)

`dgbminer-gpu-gui.exe` (source in `gui/`) is a small Windows app (about
3 MB, uses the WebView2 runtime that ships with Windows 10/11) that runs
`dgbminer-gpu.exe` for you:

- Three tabs: **Dashboard** (the dashboard above), **Settings** and **Log**
  (the miner's output). The top bar shows the algorithm, the miner's
  state and one **Start** / **Stop** button.
- The Log tab shows the last few thousand lines; the whole log is kept in
  `%APPDATA%\org.dgbminergpu.gui\miner.log` (over 50 MB it moves to
  `miner.old.log` at the next start). Send that file when reporting a
  problem.
- Enter your wallet once in **Settings**; the pool is filled in for the
  algorithm. They are saved in `%APPDATA%\org.dgbminergpu.gui\settings.json`.
  Optionally start mining when the app opens.
- The algorithm is chosen in **Settings** only (the top bar shows it; click
  it to get there). Each DigiHash port serves one algorithm, so changing the
  algorithm moves a DigiHash pool to that algorithm's port, and typing a
  DigiHash port picks its algorithm. Any other pool is kept exactly as
  typed. The app applies the same rule when it saves.
- **GPUs** (Settings): a tick box per card, by name ("GPU 0 · RTX 4090
  (monitor)"). The app asks the miner for the list (`--list-gpus`) when it
  opens; if that fails, a text box takes card numbers instead.
- **Desktop** (Settings): "Keep the desktop smooth" (on by default) gives
  the card that runs your monitor short batches; untick it for a little
  more hashrate on that card.
- **Older cards** (GTX 900 / GTX 10 / Titan V): the app shows a one-time
  note: NVIDIA's 580 driver series is their last, so stay on 580.xx and
  skip newer drivers that Windows Update or the NVIDIA app offers; it also
  says whether the installed driver is fine. "Why?" under GPUs shows it
  again.
- **Restore defaults** puts GPUs, power limit, desktop and Advanced back
  (wallet, pool and algorithm stay); nothing is saved until you press Save.
  Intensity, API port and extra options are under Advanced.
- **Power limit** (Settings, GPUs): tick "Limit" and pick 50-100% of each
  card's default power limit; the watts for each card model are shown under
  the slider. Unticked leaves the cards' limits as they are. Windows
  lets only an administrator change it: when the app is not running as
  administrator, Settings and the Dashboard say so and offer **Restart as
  administrator** (Windows asks to confirm; mining stops for a moment and
  starts again in the new window). Or right-click the app and choose *Run as
  administrator*. Each GPU card on the dashboard shows the limit in force
  ("power limit 382 W") and a warning if the miner could not set it. The
  cards' own limits are put back when the miner stops.
- Saving while the miner runs restarts it if a setting it uses changed
  (algorithm, wallet, pool, GPUs, intensity, power limit, ...): the miner reads them only
  when it starts. Changing only the app's own options leaves it running.
- Pause/resume and pool switching are already unlocked (the app makes up an
  API token for each session). "Pool stats for this wallet" opens DigiHash's
  page in your browser.
- If the miner stops (crash, driver reset) it is restarted after 5 s, then
  10, 20 ... 60 s while it keeps failing. Closing the app, or the app
  crashing, also stops the miner.
- **A miner started from a command prompt** shows up in the app too: a miner
  run without `-b` serves read-only status on `127.0.0.1:4048` (`--no-api`
  turns that off), and the app, while it runs no miner of its own, checks
  that port every 2 s. It then shows that miner's dashboard ("started outside
  the app"); **Stop** ends it, and **Start** is off so two miners never share
  the GPUs. Pause and pool switching need the API token, so they work only
  for a miner the app started.
- The window opens at most as large as the screen's work area and can be
  resized and maximized.

Build it with Rust (`cargo`) installed:

```powershell
cd gui
cargo build --release      # gui\target\release\dgbminer-gpu-gui.exe
```

Put `dgbminer-gpu-gui.exe` next to `dgbminer-gpu.exe` (in a source tree it
also finds `build\dgbminer-gpu.exe` on its own), or set the miner's path in
Settings. Mining with the app is the same as running the miner with those
options plus `-b 127.0.0.1:PORT --api-token <random>`.

### Pause and resume (API)

With `-b 4048 --api-token SECRET` the miner accepts:

```powershell
curl.exe -X POST -H "Authorization: Bearer SECRET" http://127.0.0.1:4048/1/pause
curl.exe -X POST -H "Authorization: Bearer SECRET" "http://127.0.0.1:4048/1/resume?gpu=1"
```

`?gpu=N` picks one GPU (the `slot` in `/1/summary`); without it, all of them.
A paused GPU stops within one batch and frees its memory, so you can game on
it; the pool connection stays up and resuming takes a second or two (qubit
re-times its AES layouts, odo recompiles its epoch kernel). Without
`--api-token` the API is read-only.

`POST /1/quit` (same header) ends the miner the way Ctrl+C does, putting
back any power limit it set. The app and `soak.ps1` stop the miner this way.
In `/1/summary` each GPU carries `power_limit` (W, the limit in force) and,
when `--power-limit` could not set it, `power_limit_error`.

### Switch pools (API)

`GET /1/config` shows the algo, the pool list (primary first), the user, the
GPUs and the intensity. To change pool or wallet without a restart:

```powershell
# a new pool (user and pass are optional and keep their old values)
curl.exe -X POST -H "Authorization: Bearer SECRET" -d "{\"url\":\"pool.example.com:3333\",\"user\":\"DWallet.rig2\"}" http://127.0.0.1:4048/1/pool
# one already in the list (index as in /1/config)
curl.exe -X POST -H "Authorization: Bearer SECRET" -d "{\"index\":1}" http://127.0.0.1:4048/1/pool
```

The chosen pool becomes the primary, the others stay as backups, and the
miner reconnects within about a second. Only stratum pools are accepted. To
change the algo or the GPUs, restart the miner.

### First run on new hardware: one command

```powershell
powershell -ExecutionPolicy Bypass -File tools\gpu-bench.ps1
```

Runs `--selftest`, then benchmarks every algo and each kernel variant that
has a `DGB_*` switch (about 12 minutes), and writes
`gpu-bench-<date>.md`: system and driver info, the selftest output, a
hashrate / power / hash-per-watt table per GPU, and what each GPU picked at
startup. `-Quick` skips the variants, `-Full` adds every forced scrypt
gap/layout and qubit AES layout, `-Devices 0,2` limits the GPUs.

### Check every algo on a real pool

```powershell
powershell -ExecutionPolicy Bypass -File tools\pool-test.ps1 -Address dgb1qYOURADDRESS
```

Mines odo, qubit, skein and scrypt for 3 minutes each on the default pool
(`-Algos`, `-Minutes`, `-Pool` to change that) and writes
`pool-test-<date>.md` with accepted and rejected shares per algo. sha256d is
left out by default: on DigiHash a GPU finds a sha256d share only every few
hours.

### Long-run test on one or more rigs

```powershell
powershell -ExecutionPolicy Bypass -File tools\soak.ps1 -Address dgb1qYOURADDRESS -Algo odo -Hours 24
```

Run it on each rig (stop the GUI's miner first). It mines one algo for the
given hours, restarts the miner if it exits, and writes a folder
`soak-<PC>-<algo>-<date>\` with `report.md` (shares, reject rate, restarts,
minutes the pool was down, and per GPU the average hashrate, max temperature
and power, samples heat-limited or failed), `soak.csv` (every GPU every
minute, for Excel), `events.log` (exits, restarts, disconnects, GPU failures)
and `miner.log`. Ctrl+C stops it and still writes the report. The worker
name is the PC's name unless the address has one.

If no share is accepted for 20 minutes (`-StallMin` to change it) it logs a
STALL, saves the end of the miner's log as `stall-N.log` and restarts the
miner. The miner itself reconnects when the pool leaves a share unanswered
for 2 minutes or sends no new job for 10, and a GPU whose thread has not
reported for 90 s shows 0 rather than its last hashrate. Clicking inside the
miner's console window no longer pauses it (QuickEdit is turned off).

### Profile the kernels (for tuning)

```powershell
powershell -ExecutionPolicy Bypass -File tools\profile.ps1 -Algos qubit,scrypt
```

Runs the miner in benchmark mode under NVIDIA Nsight Compute (comes with
the CUDA Toolkit) and profiles a few batches per algo after start-up:
memory and ALU throughput, cache hit rates, what the warps wait on,
registers and occupancy. A few minutes per algo; writes `profile-<date>\`
with one `.ncu-rep` per algo and `summary.txt`. Needs access to the GPU
performance counters (an Administrator PowerShell, or NVIDIA Control Panel,
Developer, Manage GPU Performance Counters, allow all users).

### Verify a new build on your GPUs

```powershell
.\dgbminer-gpu.exe --selftest
```

The test checks the host-side reference code, then runs every kernel on
**each** GPU against an easy target and re-hashes every nonce it returns on the
CPU. Every line should end in `OK` and the last line should be `ALL PASSED`.

---

## Config file

Instead of passing everything on the command line, drop the flags into a
JSON file and point the miner at it with `-c`:

```powershell
.\dgbminer-gpu.exe -c dgbminergpu.json
```

Without `-c`, the miner looks for `%APPDATA%\dgbminergpu\dgbminergpu.json`, then
`dgbminergpu.json` next to the exe.

Example `dgbminergpu.json`:
```json
{
    "algo": "odo",
    "url": "stratum+tcp://pool.example:3333",
    "user": "dgb1qYOURADDRESS.rig1",
    "pass": "x",
    "devices": "0,1",
    "gpu-intensity": "auto"
}
```

Any option key matches the long option name (without the leading `--`).

---


## Troubleshooting

Set `DGBMINERGPU_DEBUG=1` to have the miner write a diagnostic trace
to `dgbminergpu_tui.log` in the current directory:

```powershell
$env:DGBMINERGPU_DEBUG=1; .\dgbminer-gpu.exe -a sha256d ...
```

This captures TUI init state, header repaints, and every log line routed
through the scrolling region — useful if the TUI is misbehaving.

---

## GPU implementation notes

| Algo | Kernel | Notes |
|---|---|---|
| **odo** | `gpu/odo/odocrypt_gpu.cu` | S-boxes staged in shared memory (constant memory serializes data-dependent lookups); state in registers; funnel-shift rotations, with per-epoch rotation amounts handled by one warp-uniform branch per rotation instead of per-word selects. At each key change (10 days on mainnet, 1 day on testnet) the rotations and masks are written into an embedded PTX copy of the kernel and the driver compiles a specialised kernel for that epoch: no branches or register spills, and each masked swap of the pbox is one `lop3` with the mask as an immediate (written as plain C, ptxas split it into two, which made the epoch kernel lose to the generic one on an RTX 4090). Per round on sm_89: generic 1208 instructions, epoch 793 (sm_61: 682). The S-box outputs are joined with multiply-adds, which run on the otherwise idle IMAD pipe, since odo is limited by the integer ALU pipe. A second per-epoch form, `epoch-mh`, also extracts the S-box indices with `mul.hi` (80 fewer ALU instructions a round, good on Volta and newer, worse on Pascal). Every kernel is checked against the CPU hash; those that pass are timed on alternating batches and the fastest mines (logged as `odo kernel ...`). Each GPU holds two epochs: an hour before the key changes, the next epoch's tables and kernels are built on a background thread, so the switch (and pool jobs flipping between the two keys around it) costs a table upload, and the kernel choice carries over without timing again. Measured on 2x RTX 4090 at 400 W: epoch 359/363 MH/s, epoch-mh 357/360, generic 286/291 (before this change: generic 254/258, old epoch 238/246). `DGB_ODO_GENERIC=1` forces the generic kernel, `DGB_ODO_EPOCH=1` the plain per-epoch one, `DGB_ODO_EPOCH=mh` the mh one. Batches are queued one ahead (`DGB_ODO_SERIAL=1`: one at a time). |
| **sha256d** | `gpu/sha256/sha256d_gpu.cu` | Midstate, the first 4 rounds of block 2 (the nonce only adds to two words of round 3), h+K+W of rounds 4-6 and most of W16-W19 precomputed per header; K constants as immediates; second hash stops after round 60. Batches are queued one ahead (`DGB_SHA_SERIAL=1`: one at a time). |
| **scrypt** | `gpu/scrypt/scrypt_gpu.cu` | PBKDF2 and ROMix fully on the GPU; the batch is one full resident wave (as free VRAM allows). Lookup gap 1 to 16 (store every block and read it back, or store fewer and recompute) and two scratchpad layouts: `thread` (each thread moves its own 128-byte blocks) and `warp` (blocks interleaved by step and moved through shared memory so every memory instruction carries whole sectors). For gap 2 and up each layout also comes compiled for 6 blocks per SM instead of 5 (`thread6`, `warp6`: 80 registers instead of 94-96, with ~100 bytes of spill to L1), timed with a batch sized for that occupancy. Each GPU checks every gap/layout pair against the CPU (gap 8 only when gap 4 wins so far, 16 only when 8 does; on an RTX 4090 gap 8 `thread` won), times them once at startup and keeps the fastest (logged as `scrypt gap N, layout ...`); `DGB_SCRYPT_GAP=1\|2\|4\|8\|16` and `DGB_SCRYPT_LAYOUT=thread\|warp\|thread6\|warp6` force a choice. Batches are queued one ahead, so the GPU runs the next batch while the CPU re-hashes the last one's hits (`DGB_SCRYPT_SERIAL=1`: one at a time). |
| **skein** | `gpu/skein/fast/sf_skein.cu` | Fused Skein-512 + SHA-256 kernel from alexis78/ccminer: nonce-independent key schedule and part of round 1 precomputed on the host, early exit on the last SHA-256 word; every hit it reports (up to 15 per batch) is re-checked on the CPU. Batches are queued one ahead and grow to the 60 ms target. `DGB_SKEIN_LEGACY=1` switches back to the tpruvot kernel. |
| **qubit** | `gpu/qubit/fast/*.cu` | alexis78/ccminer kernels: 3 launches instead of 5 (luffa-80 with midstate, fused cubehash+shavite, fused simd+echo with the target test folded into echo's last round). Shavite and echo come in three AES table layouts: alexis78's 4 tables (`4t`), and sp-hash's single table copied 32 times (`sp32`, no shared-memory bank conflicts) or 16 times (`sp16`, half the shared memory). Each layout also comes in a `+x` form (`4t+x`, `sp32+x`, `sp16+x`, and `sp16+x6`: sp16+x with cubehash+shavite and simd+echo compiled for 6 blocks per SM instead of 5, 80 registers instead of 96) where simd's message expansion runs inside the simd+echo kernel: each warp expands its own 32 hashes and reads the 1 KB per hash straight back from L2, then drops it there (sm_80+), instead of a separate kernel writing it to VRAM and the next one reading it back. Each GPU checks every variant against the CPU hash, times them at startup (after a warm-up, rotating the order each round, scoring each by its median batch) and keeps the fastest (logged as `qubit AES layout ...`). A batch after that is timed kernel by kernel and logged as `qubit stages ...` (share of time per kernel). Batches are queued one ahead, so the GPU never waits on the host. `DGB_QUBIT_AES=4t\|sp32\|sp16\|4t+x\|sp32+x\|sp16+x\|sp16+x6` forces one. `DGB_QUBIT_LEGACY=1` switches back to the 5-kernel tpruvot pipeline. |

Every candidate nonce from the GPU is re-hashed on the CPU before it is submitted.

To compare old and new kernels on your card, run the same benchmark twice:

```powershell
.\dgbminer-gpu.exe -a qubit --benchmark
$env:DGB_QUBIT_LEGACY=1; .\dgbminer-gpu.exe -a qubit --benchmark; Remove-Item Env:DGB_QUBIT_LEGACY
```

GPU mining economics: sha256d and scrypt are dominated by ASICs, so GPUs earn
little on them. odo is designed to resist ASICs and is the best fit for a GPU,
followed by skein and qubit.

## Notes

- The CPU fallback is built with the **SSE2 baseline**; the upstream AVX2/AVX-512 paths have missing includes and are disabled.
- Binary is statically linked: no DLLs to distribute.

## License and credits

Licensed under **GPL v3** (see LICENSE). DGBMiner GPU began as a port of
[Jongjan88/dgbminergpu](https://github.com/Jongjan88/dgbminergpu), itself built on
cpuminer-opt (JayDDee) and cpuminer (pooler, Lucas Jones). The GPU kernels,
the multi-GPU and pool code, the GUI and the selftest were written for this
project; some CUDA kernels started from ccminer (tpruvot and contributors).
The GPL requires keeping these credits and the copyright notices in the source
files.

The icon and the dashboard logo use the DigiByte logo from
[DigiByte Core](https://github.com/DigiByte-Core/digibyte) (MIT licence,
copyright DigiByte Developers); the icon adds a GPU badge. DGBMiner GPU is a
community miner for DigiByte, not a DigiByte Foundation or DigiByte Core
product.


