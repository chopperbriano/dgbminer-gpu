# dgbminergpu for Windows

A DigiByte miner for **NVIDIA GPUs** (CUDA), Windows x64. GPU kernels for all five
DigiByte algorithms: **sha256d**, **scrypt**, **skein**, **qubit**, and **odo** (odocrypt).
A CPU fallback is built in (`--no-gpu`).

Derived from [Jongjan88/dgbminergpu](https://github.com/Jongjan88/dgbminergpu) (a cpuminer-opt fork).
This fork has been ported to build with **MSVC on Windows x64** via **CMake + VSCode**.

---

## Build (Windows x64)

### Prerequisites

| Tool | Install |
|---|---|
| **Visual Studio 2022+ Build Tools** (with C++ workload) | `winget install Microsoft.VisualStudio.2022.BuildTools --override "--add Microsoft.VisualStudio.Workload.VCTools --includeRecommended"` |
| **vcpkg** (for OpenSSL) | `git clone https://github.com/microsoft/vcpkg C:\vcpkg && C:\vcpkg\bootstrap-vcpkg.bat` |
| **OpenSSL static libs** | `C:\vcpkg\vcpkg install openssl:x64-windows-static` |
| **VSCode** + **CMake Tools** + **C/C++** extensions | (VSCode will prompt via `.vscode/extensions.json`) |

CMake, Ninja, and MSVC are all included with the VS Build Tools C++ workload.

### Build in VSCode (recommended)

1. Open this folder in VSCode.
2. When prompted, select the **Visual Studio Community/BuildTools 2022 Release - amd64** kit.
3. Press **F7** (or Ctrl+Shift+P → `CMake: Build`).
4. The binary lands at `build/dgbminergpuwindows.exe`.

### Build from the command line

From a Developer PowerShell / `x64 Native Tools Command Prompt`:

```powershell
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

The resulting `build/dgbminergpuwindows.exe` is a self-contained ~6 MB executable (statically links libcurl, jansson, OpenSSL, pthread).

---

## Mining

```powershell
# Solo: mine odo to your address through the DigiByte node on this PC, all GPUs
.\dgbminergpuwindows.exe odo dgb1qYOURADDRESS

# Pool: your address is the worker name
.\dgbminergpuwindows.exe odo dgb1qYOURADDRESS --pool stratum+tcp://pool.example:3333
```

`ALGO` is one of `sha256d`, `scrypt`, `skein`, `qubit`, `odo`.

In solo mode the miner fills in everything else:

- node URL `http://127.0.0.1:14022/` (`14023` with `--testnet`), or `rpcport` from `digibyte.conf`
- RPC login from `rpcuser` / `rpcpassword` in `%APPDATA%\DigiByte\digibyte.conf`
  (`[main]` / `[test]` sections are honoured), or the node's `.cookie` file
- getblocktemplate only (`--no-getwork --no-stratum`), paying to your address

Check what it resolved without mining:

```powershell
.\dgbminergpuwindows.exe odo dgb1qYOURADDRESS --dry-run
```

Useful options:

| Option | Meaning |
|---|---|
| `--pool URL` | stratum pool URL (same as `-o`) |
| `-d 0,2` | use only these GPUs (default: all) |
| `--gpu-intensity N` | batch size, 2^N nonces per launch (default 21). Lower it if the GPU also drives your display and the desktop stutters. sha256d/skein use N+2, qubit N-1 (capped by free VRAM); scrypt sizes itself from VRAM. |
| `--testnet` | DigiByte testnet (odo key changes daily instead of every 10 days; RPC port 14023) |
| `--selftest` | check every algorithm's GPU code against the CPU reference, then exit |
| `--no-gpu` | CPU mining |

All the original cpuminer options (`-a`, `-o`, `-O`, `--coinbase-addr`, ...) still work.

### Verify a new build on your GPU

```powershell
.\dgbminergpuwindows.exe --selftest
```

Every line should end in `OK` and the last line should be `ALL PASSED`. The test
runs each kernel against an easy target and re-hashes every nonce it returns
on the CPU.

---

## DigiByte node config

Place this in `%APPDATA%\DigiByte\digibyte.conf` (Windows) to let the miner talk to your local node.

### Mainnet
```ini
maxconnections=300
listen=1
server=1
algo=sha256d
#algo=scrypt
#algo=skein
#algo=qubit
#algo=odo

rpcuser=user
rpcpassword=pass
rpcallowip=127.0.0.1
rpcport=14022
```

### Testnet
```ini
maxconnections=300
testnet=1
listen=1
server=1
algo=sha256d

[test]
rpcuser=user
rpcpassword=pass
rpcallowip=127.0.0.1
rpcport=14022
```

> **Security note:** Never use `rpcallowip=0.0.0.0/0` on a machine reachable from the internet. Keep RPC bound to `127.0.0.1` or a LAN subnet.

---

## Config file

Instead of passing everything on the command line, drop the flags into a
JSON file and point the miner at it with `-c`. An example config is included:

```powershell
.\dgbminergpuwindows.exe -c cpuminer-conf.json
```

Example `cpuminer-conf.json`:
```json
{
    "algo": "sha256d",
    "url": "http://127.0.0.1:14022/",
    "userpass": "user:pass",
    "coinbase-addr": "dgb1q66lmtmlkswlphp5j7fgvg4nar4y8uf24hvlu89",
    "no-getwork": true,
    "no-stratum": true,
    "threads": 4,
    "debug": false
}
```

Any option key matches the long option name (without the leading `--`).

---

## Troubleshooting

Set `DGBMINERGPU_DEBUG=1` to have the miner write a diagnostic trace
to `dgbminergpu_tui.log` in the current directory:

```powershell
$env:DGBMINERGPU_DEBUG=1; .\dgbminergpuwindows.exe -a sha256d ...
```

This captures TUI init state, header repaints, and every log line routed
through the scrolling region — useful if the TUI is misbehaving.

---

## GPU implementation notes

| Algo | Kernel | Notes |
|---|---|---|
| **odo** | `gpu/odo/odocrypt_gpu.cu` | S-boxes staged in shared memory (constant memory serializes data-dependent lookups); state in registers; funnel-shift rotations. Key interval 10 days on mainnet, 1 day on testnet. |
| **sha256d** | `gpu/sha256/sha256d_gpu.cu` | Midstate, first 3 rounds of block 2, and W16/W17 precomputed per header; K constants as immediates; second hash stops after round 60. |
| **scrypt** | `gpu/scrypt/scrypt_gpu.cu` | PBKDF2 and ROMix fully on the GPU; batch from occupancy, lookup gap (1/2/4/8) picked from free VRAM. |
| **skein** | `gpu/skein/cuda_skeincoin.cu` | Fused Skein-512 + SHA-256 kernel (ccminer). |
| **qubit** | `gpu/qubit/*.cu` | luffa → cubehash → shavite → simd → echo (ccminer x11 kernels). |

Every candidate nonce from the GPU is re-hashed on the CPU before it is submitted.

GPU mining economics: sha256d and scrypt are dominated by ASICs, so GPUs earn
little on them. odo is designed to resist ASICs and is the best fit for a GPU,
followed by skein and qubit.

## Notes

- The CPU fallback is built with the **SSE2 baseline**; the upstream AVX2/AVX-512 paths have missing includes and are disabled.
- Binary is statically linked: no DLLs to distribute.
- Licensed under **GPL v3** (see LICENSE).


