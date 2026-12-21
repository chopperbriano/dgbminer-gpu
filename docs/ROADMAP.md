# DGBMiner GPU roadmap: efficiency, small core, GUI

Status (2026-12): GPU paths for all 5 DigiByte algos, pool-only stratum,
multi-GPU. Next: make every part faster and smaller, then wrap a GUI around a
small core.

Research sources are listed at the end. We may only reuse GPL-3.0-compatible
code (GPL-3.0, Apache-2.0, MIT, BSD). Keep the original copyright headers on
anything ported.

## Phase 1: build and host loop (no kernel risk)

- [x] Target every consumer card from GTX 900 (sm_52) through RTX 50
      (sm_120), plus Titan V, A100 and H100, and a compute_120 PTX layer for
      future cards. One exe covers them all; flexibility beats exe size.
      Stay on the CUDA 12.x toolkit: 13.x drops sm_52/61/70.
- [x] Compress the fatbin for size (`--compress-mode=size`, CUDA 12.8+).
- [x] Double-buffered launches for qubit and skein (2x RTX 4090 bench:
      92-98% GPU load). Batch k+1 is queued before batch k's result is read;
      the qubit batch cap went from 2^21 to 2^22 and skein's from 2^25 to
      2^28 (both were well under the 60 ms target). `--selftest` checks two
      queued batches against one-at-a-time runs.
- [x] Double-buffered launches for odo, sha256d and scrypt. While the GPU runs
      batch N+1, the CPU checks batch N's nonces (for scrypt a full scrypt
      hash each). Expected gain about 1% (batches run tens of ms, the host
      gap was about 0.1 ms); the waits are blocking syncs, so no CPU core
      spins per GPU. `--selftest` checks two queued batches against
      one-at-a-time runs; `DGB_ODO_SERIAL`, `DGB_SHA_SERIAL`,
      `DGB_SCRYPT_SERIAL` run one batch at a time, and tools/gpu-bench.ps1
      benchmarks both. Needs GPU benchmark.
- [x] Adaptive batch size per GPU (default; `--gpu-intensity N` turns it
      off). Each launch is timed and the next batch is the power of two that
      takes at most 60 ms. That fills a big card, keeps a small one responsive
      and far from the 2 s Windows TDR watchdog, and follows thermal
      throttling. No sweep or cache needed. Applies to odo, sha256d, skein and
      qubit; scrypt sizes from VRAM.

## Phase 2: kernels

| Algo | Status | Change | Source |
|---|---|---|---|
| qubit | ported, needs GPU benchmark | Collapse 5 launches into 3: deeper luffa-80 midstate, fused cubehash+shavite, fused simd+echo with a 64-bit final-round early exit. A missing `__syncthreads()` in the original final kernel was fixed. | alexis78/ccminer `qubit/qubit_luffa512.cu`, `x11/cuda_x11_cubehash_shavite_512.cu`, `x11/cuda_x11_simd_echo512.cu` (GPL-3.0) |
| qubit | done, needs GPU benchmark | Bank-conflict-free AES tables: one T-table copied 32x (`sp32`, 256-thread blocks, 32 KB) or 16x (`sp16`, 128 threads, 16 KB) in shared memory, the other 3 tables made with byte rotations. Fewer registers than the 4-table kernels (shavite 96 vs 123-142, echo 80-96 vs 96 with a spill). The miner checks each layout against the CPU and times them per GPU, keeping the fastest; `DGB_QUBIT_AES` forces one; `--selftest` checks all three. sp claims +30-70% on shavite/echo. | sp-hash/suprminer `x11/cuda_x11_shavite512_sp.cu`, `cuda_x11_echo_sp.cu`, `cuda_x11_aes_sp.cuh` (GPL-3.0) |
| qubit | done, measured | **2026-12-16, 2x RTX 4090 at 400 W: `sp16+x` wins (startup timing 345k/350k kH/s vs 4t 240k, +44%); mining 296 + 317 = 613 MH/s, up from 463 (+33%). Stage split for sp16+x: luffa 10%, cubehash+shavite 34%, simd+echo 56%, 3.0 ms per M hashes; simd+echo is next.** Before: measured 2x RTX 4090: `4t` wins (~244k kH/s vs sp16 ~210k, sp32 ~174k), so Ada is not short of ALU here. Offline SASS per hash on sm_89 (4t): luffa ~6.8k instructions, cubehash ~20k + shavite ~7.7k, simd expand 13.6k (8 lanes x 1696, 320 shuffles each), simd+echo ~18.9k: about 67k, which issue-bound would allow ~600 MH/s per card, so qubit is bound by table lookups, latency and memory, not ALU. The separate expand kernel writes 1 KB per hash to VRAM and does little else: ~1 ns per hash at ~1 TB/s of the ~4.3 ns a hash takes, and the next kernel reads it back. New `+x` variants run the expansion inside the simd+echo kernel per warp (8 lanes per hash, 4 hashes at a time), read the vector back while it is in L2 (ordinary loads after `__syncwarp`, not the read-only path) and `discard.global.L2` it afterwards so it is never written back (with the expand gone, the shared-table layouts sp16/sp32 now beat 4t). CPU-checked and timed with the other variants; the miner logs a per-kernel time split once (`qubit stages`), to aim the next step. | own |
| qubit | done, needs GPU benchmark | `sp16+x6`: sp16+x with cubehash+shavite and simd+echo compiled for 6 resident 128-thread blocks per SM instead of 5. Offline on sm_89: 96 to 80 registers in both kernels, no spill in cubehash+shavite and 4 bytes in simd+echo; 6 x 16 KB of tables fit Ampere/Ada shared memory (carve-out set to max shared). 20% more warps to hide the table lookups that bound qubit. A seventh variant: CPU-checked, timed and picked like the others; `--selftest` runs it. | own |
| skein | ported, needs GPU benchmark | Precompute the key schedule that doesn't depend on the nonce, plus part of round 1; 32-bit SHA-256 tail early exit | alexis78/ccminer `skein/skein.cu` |
| odo | step 1 done | One warp-uniform branch per rotation instead of per-word selects. Registers drop from 119 to 65 and SELs from 220 to 100; about 8% fewer dynamic instructions per round. Verified by host emulation. | own |
| odo | step 2 done, needs GPU test | Per-epoch specialization: the kernel is embedded as PTX (compute_52) with 176 placeholder immediates; at each key change the epoch's pbox rotations, word rotations and pbox masks are written in and the driver JITs it (max 64 registers). First version lost to the generic kernel on an RTX 4090: ptxas split each masked swap into two LOP3s once the mask was an immediate. Now one `lop3` per swap, S-box outputs joined with IMAD (odo is integer-ALU bound), and a second form `epoch-mh` with the S-box index shifts as `mul.hi`. Offline SASS per round on sm_89: generic 1208, epoch 793 (ALU 646), epoch-mh 793 (ALU 566); sm_61 epoch 682; 60-62 registers, no spills. All three are CPU-checked and timed, fastest mines. Measured 2x RTX 4090 at 400 W: epoch 359/363 MH/s (was 236/265 mining), epoch-mh 357/360 (mul.hi gains nothing on Ada), generic 286/291. `--selftest` checks the patching (704 values, 2 kernels) and runs each kernel; `DGB_ODO_PTX_DUMP=<file>` saves the patched PTX for ptxas. Falls back to the generic kernel on JIT failure or a GPU/CPU mismatch; `DGB_ODO_GENERIC=1` forces generic. Each GPU holds two epochs: an hour before the key changes (by the job's time or the PC clock) the next epoch's tables and kernels are built on a background thread, so the switch, and pool jobs flipping between the old and new key around it, cost a table upload instead of a JIT, and the kernel choice carries over without a new race. `--selftest` builds the next epoch in the background and switches there and back. | idea from MentalCollatz/odo-miner `odo_gen.cpp` (FPGA, GPL-3.0); no public GPU odo miner exists |
| scrypt | step 1 done, needs GPU benchmark | `warp` layout: scratchpad interleaved by step ([step][hash][128 B]); each warp moves its 32 blocks through 8 KB of shared memory, half a block per thread at a time, so every global instruction carries 8 whole 64-byte half-blocks (full sectors) instead of 32 scattered 16-byte pieces, and the fill phase writes 4 KB runs. Swizzled so neither shared-memory side has bank conflicts (checked by a model of the index math). Gap 1 is capped at 72 registers (7 blocks/SM, as the old kernel on Pascal; a few bytes of L1 spill). Every gap (1, 2, 4) and layout pair is checked against the CPU per GPU (64 nonces covering every lane position) and timed (at least 3 batches and 100 ms); the fastest is kept, the batch is sized for it, and the pick is kept across pause/resume. Higher gaps trade memory traffic for recompute, so they can win on cards with much more compute than bandwidth. `DGB_SCRYPT_GAP` and `DGB_SCRYPT_LAYOUT` force a choice; `--selftest` checks all six. In auto intensity the batch is no longer capped at 65,536 hashes, which left RTX 3090-class and bigger cards with part of a wave empty. `thread6`/`warp6` (gap 2 and up): the same kernels compiled for 6 blocks per SM instead of 5 (80 registers instead of 94-96; ~100 bytes of spill to L1 on sm_89), timed with their own batch sized for that occupancy; needs GPU benchmark. Splitting ROMix across launches (cudaminer's design) is dropped: it kept each launch under the Windows TDR limit with multi-wave batches, but here a batch is one resident wave and runs a few ms. | own; design after Andersen's notes and tpruvot `scrypt/nv_kernel2.cu` (no code copied) |
| sha256d | done, needs GPU benchmark | The compiler already folds K+W for the constant padding words. What was left: the nonce enters round 3 only as an addend, so round 3 now runs on the host and the GPU adds the nonce to two words; h+K+W for rounds 4-6 and all of W18/W19 except the nonce terms are precomputed too. SASS: 2526 to 2496 instructions (-1.2%) on sm_61, 2528 to 2504 (-0.9%) on sm_86. The rest is at the floor for SHA-256 (about 4 adds, 8 shifts, 5 logic ops per round). | own; alexis78 `lbry/cuda_sha256_lbry.cu` ideas |

Every kernel change has to pass `--selftest` on a real GPU and show a
measured hashrate gain before it is merged. The old qubit and skein kernels
can be selected with `DGB_QUBIT_LEGACY=1` / `DGB_SKEIN_LEGACY=1` for A/B
runs.

## Phase 3: small core

- [x] Replace libcurl with net.c: Winsock for TCP, Schannel for
      stratum+ssl:// (TLS 1.2, pool certificates not verified, as in other
      miners). OpenSSL and libcurl are gone, along with all getwork/GBT/
      longpoll/getmininginfo code and remote (http) config files. Tested
      against a mock pool that verifies every share: plain TCP, TLS, and a
      pool restart. The exe went from 18.8 MB to 13.2 MB.
- [x] The full-screen console UI only starts on a real console. When output
      is piped or redirected (GUI wrapper, HiveOS, `> log`), plain uncoloured
      log lines go to stdout.
- [x] Backup pools: `POOL` takes `a,b,c` and `--pool` can repeat (up to 8).
      After 3 failed connects in a row the miner moves to the next pool. On a
      backup, a probe thread checks the primary every 2 minutes and switches
      back when it answers. The old session id is never sent to another
      pool. The API reports the pool index and count. Tested with mock
      pools: fail over, mine on the backup, return to the primary.
- [x] Remove the multi-way CPU hashing for sha256d and scrypt (about 4,800
      lines). `--no-gpu` now uses the scalar reference hashes, the same code
      that checks every GPU share.
- [x] GPU recovery: on any GPU error (driver reset / TDR, unstable
      overclock, out of memory) the worker frees its buffers, resets that
      device's CUDA context and starts over after 5 s, doubling up to 5
      minutes while it keeps failing. The other GPUs keep mining; the first
      good batch logs "recovered". Before, a failed GPU stayed idle until
      the miner was restarted.
- [x] Per-GPU temperature, power, fan and SM clock through NVML, loaded at
      runtime from System32 and matched to CUDA devices by PCI bus id. Shown
      in the 60 s log line and the API.
- [x] `--power-limit=PCT` (1-100% of each card's default) and a slider in the
      app. Set through NVML before mining (needs administrator), put back on
      Ctrl+C, `--time-limit` and `POST /1/quit`, which the app now uses to
      stop the miner, and soak.ps1. `/1/summary` reports each GPU's limit
      in force and why it could not be set; the dashboard shows both. The
      app knows whether it runs as administrator, warns in Settings and on
      the dashboard when it does not, and can restart itself as
      administrator (mining resumes in the new window). Not verified on a
      GPU yet.

## Phase 4: GUI-ready API and GUI

- [x] `GET /1/summary` on the existing API port (`-b 127.0.0.1:4048`): version,
      algo, uptime, total hashrate, pool url/connected/difficulty, shares,
      and per GPU: name, sm, VRAM, hashrate, batch, failed, temp, power, fan,
      clock, hash per watt.
- [x] Pause/resume: `POST /1/pause` and `/1/resume`, optionally `?gpu=N`.
      Writes need `--api-token` and `Authorization: Bearer <token>`
      (without a token the API is read-only; the header also blocks
      cross-site posts from a browser). A paused GPU stops within one batch,
      frees its memory and resets its context, so the card is free for
      games; the pool connection stays up. `--paused` starts paused, for a
      GUI that starts the miner before the user presses Start. `/1/summary`
      reports `paused` for the rig and per GPU. Tested on the CPU path.
- [x] `GET /1/config`: algo, pool list (primary first), active pool, user,
      GPUs, intensity, API port and whether writes are on. Never the pool
      password or the token.
- [x] `POST /1/pool` (same token) with `{"index":N}` or
      `{"url":"host:port","user":"...","pass":"..."}`: the chosen pool
      becomes the primary (failover won't switch back to the old one). The
      stratum thread applies it within about a second, also while it is
      stuck retrying a dead pool. Tested against two mock pools: 0 invalid
      shares, split header/body packets handled.
- [x] Algo or GPU changes: the GUI restarts the sidecar (re-initing every
      gate in place isn't worth the risk). Saving settings while the miner
      runs restarts it when anything it was started with changed; the
      app's own options (autostart, restart) leave it running.
- [-] Dropped: `config.json` reloads when the file changes. The API
      switches pools live and the app restarts the miner on a settings
      change, which covers it.
- [x] Dashboard at `/` on the API port (web/dashboard.html, embedded at
      build time, about 17 KB): hashrate hero figure and 10-minute chart
      with crosshair, share/difficulty/uptime tiles, per-GPU table with
      status and pause/resume, pool list and switch form. Light and dark.
      Strict CSP (connects only to its own origin) and no framing.
- [x] GUI: Tauri 2 app in gui/ (3.3 MB exe, uses WebView2) runs the miner
      as a child process with no console window. The window is
      web/dashboard.html plus gui/ui/gui.js, which adds Start/Stop, Settings
      and Log and sends the page's /1/* calls through Rust (loopback only,
      per-session token added there). Restarts the miner with 5-60 s
      backoff; a Windows job object kills the miner if the GUI dies.
      Tested with the real miner (CPU mode, mock pool): autostart, restart
      after the miner was killed, miner gone after the GUI was killed,
      0 invalid shares.
- [x] Settings for non-technical users: GPUs as tick boxes by name
      (miner `--list-gpus`: cards, driver, power ranges, which drives the
      monitor), power limit as "Limit" + 50-100% with watts per card model,
      "Keep the desktop smooth" (display GPU batches), intensity moved to
      Advanced, Restore defaults (keeps wallet, pool, algorithm). One-time
      driver note for GTX 900/10 / Titan V (stay on R580). Checked on the
      dev VM with a stand-in miner listing an RTX 4090 and a GTX 1080.
- [ ] GUI installer (Tauri bundler / NSIS) shipping both exes; tray icon
      and "start with Windows".

## Sources

- tpruvot/ccminer: https://github.com/tpruvot/ccminer (GPL-3.0)
- alexis78/ccminer: https://github.com/alexis78/ccminer (GPL-3.0)
- sp-hash/suprminer: https://github.com/sp-hash/suprminer (GPL-3.0)
- KlausT/ccminer: https://github.com/KlausT/ccminer (GPL-3.0)
- sgminer: https://github.com/sgminer-dev/sgminer (GPL-3.0)
- Andersen's scrypt notes: https://da-data.blogspot.com/2013/12/inside-better-cuda-based-scrypt-miner.html
- MentalCollatz/odo-miner: https://github.com/MentalCollatz/odo-miner (GPL-3.0)
- xmrig API: https://github.com/xmrig/xmrig/blob/master/doc/API.md
- T-Rex API: https://github.com/trexminer/T-Rex/wiki/API
- HiveOS custom miners: https://forum.hiveos.farm/t/custom-miner-integration/4521
