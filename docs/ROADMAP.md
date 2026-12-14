# dgbminergpu roadmap: efficiency, small core, GUI

Status (2026-12): GPU paths for all 5 DigiByte algos, pool-only stratum,
multi-GPU. Next: make every part faster and smaller, then wrap a GUI around a
small core.

Research sources are listed at the end. We may only reuse GPL-3.0-compatible
code (GPL-3.0, Apache-2.0, MIT, BSD). Keep the original copyright headers on
anything ported.

## Phase 1: build and host loop (no kernel risk)

- [x] Ship SASS for sm_75/80/86/89/90/120 plus compute_120 PTX only. The
      exe used to target 12 architectures, from Maxwell to Hopper. It went
      from 40.2 MB to 12.2 MB, and CUDA 13 removes pre-Turing support anyway.
- [x] Compress the fatbin for size (`--compress-mode=size`, CUDA 12.8+).
- [ ] Double-buffered launches for odo, sha256d and scrypt. While the GPU runs
      batch N+1, the CPU checks batch N's nonces. Low priority: batches run
      for tens of ms, and the host gap between them is about 0.1 ms, so the
      expected gain is about 1%.
- [ ] Auto-tune intensity per GPU on first run. Sweep it for about 2 s per
      step, keep kernel time under 150 ms, and cache the result keyed by GPU
      name and driver.

## Phase 2: kernels

| Algo | Status | Change | Source |
|---|---|---|---|
| qubit | ported, needs GPU benchmark | Collapse 5 launches into 3: deeper luffa-80 midstate, fused cubehash+shavite, fused simd+echo with a 64-bit final-round early exit. A missing `__syncthreads()` in the original final kernel was fixed. | alexis78/ccminer `qubit/qubit_luffa512.cu`, `x11/cuda_x11_cubehash_shavite_512.cu`, `x11/cuda_x11_simd_echo512.cu` (GPL-3.0) |
| qubit | next | Bank-conflict-free AES tables: one T-table copied 32x in shared memory, the other 3 tables made with rotations. sp claims +30-70% on shavite/echo (Turing). | sp-hash/suprminer `x11/cuda_x11_shavite512_sp.cu`, `cuda_x11_echo_sp.cu`, `cuda_x11_aes_sp.cuh` (GPL-3.0) |
| skein | ported, needs GPU benchmark | Precompute the key schedule that doesn't depend on the nonce, plus part of round 1; 32-bit SHA-256 tail early exit | alexis78/ccminer `skein/skein.cu` |
| odo | step 1 done | One warp-uniform branch per rotation instead of per-word selects. Registers drop from 119 to 65 and SELs from 220 to 100; about 8% fewer dynamic instructions per round. Verified by host emulation. | own |
| odo | next | Per-epoch specialization: embed the kernel as PTX with placeholder immediates, patch in the epoch's pbox rotations, and JIT it through the driver. No NVRTC dependency. Compile the next epoch ahead of time. | idea from MentalCollatz/odo-miner `odo_gen.cpp` (FPGA, GPL-3.0); no public GPU odo miner exists |
| scrypt | later | 8-lane transposed scratchpad access (each 8-lane group moves whole 128-byte lines); split ROMix across launches; pick the lookup gap by timing, not VRAM | tpruvot `scrypt/nv_kernel2.cu` design (check provenance before copying verbatim) |
| sha256d | later | Fold K+W constants for the fixed padding words; precompute more of the W16-30 schedule on the host | alexis78 `lbry/cuda_sha256_lbry.cu` ideas |

Every kernel change has to pass `--selftest` on a real GPU and show a
measured hashrate gain before it is merged. The old qubit and skein kernels
can be selected with `DGB_QUBIT_LEGACY=1` / `DGB_SKEIN_LEGACY=1` for A/B
runs.

## Phase 3: small core

- [ ] Replace libcurl and the getwork/GBT leftovers with a small stratum v1
      client: Winsock, line-buffered JSON, TLS through Schannel. This lets us
      drop OpenSSL and libcurl.
- [ ] Pool failover list with exponential backoff, `mining.extranonce.subscribe`
      and `client.reconnect`.
- [ ] Remove the CPU hashing paths that are only for mining (SSE2/AVX
      multi-way code). Keep the scalar CPU hash, which every GPU nonce is
      verified against.
- [ ] Per-GPU temperature, power and fan through NVML, loaded at runtime from
      System32.

## Phase 4: GUI-ready API and GUI

- [ ] Localhost HTTP/JSON API in the same shape as xmrig: `GET /1/summary`
      (per-GPU hashrate, temperature, power, accepted/rejected, pool),
      `GET/PUT /1/config`, pause/resume. A bearer token is required for
      writes. HiveOS (`curl | jq`) and Awesome Miner can read this.
- [ ] `config.json` reloads when the file changes.
- [ ] GUI: Tauri 2 (about 5-10 MB, uses WebView2) runs the miner as a sidecar
      process and polls the API. A miner crash or GPU driver reset can't take
      the GUI down. The same HTML dashboard can be served by the core for
      headless rigs.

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
