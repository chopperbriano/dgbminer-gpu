# Building dgbminergpu with CUDA (Milestone 1)

This document covers the Milestone 1 build — a CUDA toolchain smoke test
that enumerates NVIDIA devices on startup and launches a trivial probe
kernel. Algorithm kernels land in Milestone 2.

## Prerequisites

- **Windows 10/11 x64**
- **Visual Studio 2019 or 2022** with the "Desktop development with C++"
  workload (MSVC v142 or v143, Windows 10/11 SDK, CMake)
- **NVIDIA CUDA Toolkit 11.8** or **12.x**
  - Download: https://developer.nvidia.com/cuda-downloads
  - During install, confirm the "Visual Studio Integration" component is
    selected so the CUDA MSBuild rules are registered
- **NVIDIA GPU with compute capability 5.0 or newer**
  (GTX 9xx / 10xx / 16xx / 20xx / 30xx / 40xx, or equivalent Tesla/Quadro)
- **vcpkg** with `openssl:x64-windows-static` installed (same as the CPU
  build — see `CMakeLists.txt` for the one-time setup)

Verify CUDA is visible:

```
nvcc --version
nvidia-smi
```

## Configure & build

From a "x64 Native Tools Command Prompt for VS 2022" (or the VS 2019
equivalent), at the repo root:

```
cmake -S . -B build -G Ninja ^
  -DCMAKE_BUILD_TYPE=Release ^
  -DCMAKE_TOOLCHAIN_FILE=C:/vcpkg/scripts/buildsystems/vcpkg.cmake ^
  -DVCPKG_TARGET_TRIPLET=x64-windows-static ^
  -DWITH_CUDA=ON ^
  "-DCUDA_ARCHS=75;86" ^
  "-DCMAKE_CUDA_COMPILER=C:/Program Files/NVIDIA GPU Computing Toolkit/CUDA/v12.6/bin/nvcc.exe"

cmake --build build
```

The binary lands at `build/dgbminergpuwindows.exe` (~6 MB, fully static,
no CUDA DLL dependency).

If your installed MSVC is newer than what your CUDA version officially
supports (e.g. VS 2026 / MSVC 14.5x with CUDA 12.6, which only blesses
VS 2022), add:

```
  "-DCMAKE_CUDA_FLAGS=--allow-unsupported-compiler"
```

A Visual Studio generator also works (`-G "Visual Studio 17 2022" -A x64`,
binary at `build/Release/dgbminergpuwindows.exe`) — Ninja is simply faster
and avoids the VS solution wrapper.

### Build options

| Option | Default | Purpose |
|---|---|---|
| `-DWITH_CUDA=ON` | `ON` | Enable CUDA compilation. Set `OFF` for a CPU-only build matching the original `dgbminer`. |
| `-DCUDA_ARCHS="50;60;70;75;80;86;89"` | shown | Semicolon-separated compute capabilities to embed PTX/SASS for. Trim to just your target GPU's CC for faster builds. |

### Targeting your specific GPU

Look up your card's compute capability at https://developer.nvidia.com/cuda-gpus
and pass only that value, e.g. for an RTX 3080 (CC 8.6):

```
cmake -S . -B build -G "Visual Studio 17 2022" -A x64 ^
  -DCMAKE_TOOLCHAIN_FILE=C:/vcpkg/scripts/buildsystems/vcpkg.cmake ^
  -DVCPKG_TARGET_TRIPLET=x64-windows-static ^
  -DWITH_CUDA=ON -DCUDA_ARCHS="86"
```

## Running the Milestone 1 smoke test

Launch the built executable. At startup, before the TUI draws, you should
see a few lines on stderr like:

```
GPU #0: NVIDIA GeForce RTX 3080 (SM 8.6, 10240 MB)
[cuda_stub] CUDA self-test OK (1 device(s))
```

If you see these lines, **the CUDA toolchain is correctly wired** and we
can proceed to Milestone 2 (skein GPU pipeline).

The miner then continues into its normal CPU paths — GPU mining is not
yet enabled. Pass `-a sha256d ...` to exercise the CPU path as usual.

## Troubleshooting

**`nvcc fatal : Cannot find compiler 'cl.exe' in PATH`**
Launch cmake from the x64 Native Tools prompt, or set
`-DCMAKE_CUDA_HOST_COMPILER="C:/Program Files/Microsoft Visual Studio/2022/Community/VC/Tools/MSVC/<ver>/bin/Hostx64/x64/cl.exe"`.

**`No CUDA toolset found`**
Install the CUDA Toolkit with the "Visual Studio Integration" component,
then re-run cmake from a fresh prompt.

**Self-test prints `no CUDA devices`**
Driver is missing or too old. Install the latest Game Ready / Studio
driver for your GPU from nvidia.com.

**Runtime DLL missing (`cudart64_*.dll`)**
Either install the CUDA Toolkit runtime redistributable on the target
machine, or copy `cudart64_<ver>.dll` from
`%CUDA_PATH%\bin` next to `dgbminergpuwindows.exe`.
