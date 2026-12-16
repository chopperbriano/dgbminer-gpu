# Drivers, power and hardware notes

What we have learned about NVIDIA drivers, CUDA versions, power limits and the
ways a GPU rig can fail. Add to this list whenever a new problem turns up.

## Driver and CUDA versions

| Item | Requirement | Why |
|---|---|---|
| NVIDIA driver | **R525 or newer**; **R575+ recommended** | The exe carries the CUDA 12.9 runtime (statically linked). Older 12.x drivers run it through CUDA minor-version compatibility, but the driver cannot JIT-compile PTX newer than itself. |
| GTX 900 / GTX 10 / Titan V | stay on the **R580** branch | R580 is the last driver branch for Maxwell, Pascal and Volta. Later drivers drop these cards. |
| RTX 50 (Blackwell) | R570+ driver, and an exe built with **CUDA 12.8+** | sm_120 code needs a 12.8+ toolkit. |
| Cards newer than RTX 50 | a driver that knows the card | They run the embedded compute_120 PTX through the driver's JIT. The first start is slower while the driver compiles and caches it. |
| Build toolkit | **CUDA 12.x** (12.8+), **not 13.x** | CUDA 13 dropped sm_52/sm_61/sm_70 (GTX 900, GTX 10, Titan V). |

Tested: 2x RTX 4090 on driver 621.47 (reports CUDA 13.5) with the 12.9 runtime.
A newer driver running an older runtime is the normal, supported case.

### The odo per-epoch kernel needs the driver's JIT

At each odo key change (every 10 days on mainnet) the miner writes that epoch's
constants into an embedded PTX kernel and has the driver compile it. If the
driver is too old to compile the PTX, or the result fails the CPU check, the
miner logs it and keeps using the generic kernel. Mining continues either way;
only the timing pick (`odo kernel ...` in the log) is skipped.

## Startup errors

| Message | Meaning | Fix |
|---|---|---|
| `CUDA failed to start: cudaErrorInsufficientDriver` | No NVIDIA driver, or one too old for the CUDA 12.9 runtime. Also seen in a VM with no GPU passed through (e.g. Hyper-V). | Install or update the driver. The miner falls back to the CPU. |
| `CUDA failed to start: cudaErrorNoDevice` / `No CUDA devices detected` | Driver present, no usable NVIDIA GPU | Check Device Manager; reseat the card or riser. |
| `CUDA failed to start: ...` after a crash | A GPU fell off the bus (below) | Restart the PC. |

`dgbminer-gpu --selftest` fails (exit code 1) when CUDA cannot start, so a broken
driver is caught before mining.

## "GPU is lost": cards dropping off the bus

Seen on 2x RTX 4090 at the stock **450 W** limit during long runs:
`nvidia-smi` reported `GPU 0000:0D:00.0: GPU is lost. Reboot the system to
recover this GPU` (Windows Event Log: Xid 79 class). First the card in the x4
slot, later the x16 card. The miner reports the CUDA error and stops using that
GPU; only a **reboot** brings the card back.

Likely causes, in order: transient power spikes (PSU or cables), riser or slot
signal integrity, heat. Fix that worked: **cap the power at 400 W**. With 400 W
both cards ran a full bench of all five algos with no errors and lost about 1-3%
hashrate on scrypt and skein.

### Setting the power limit

```powershell
nvidia-smi -pl 400          # all GPUs
nvidia-smi -i 1 -pl 400     # only GPU 1
```

- Needs an **Administrator** PowerShell. Without it: `Failed to set power
  management limit ... Insufficient Permissions`.
- **Resets to the default on every reboot.** To keep it, add a scheduled task
  that runs at startup with highest privileges:

  ```powershell
  # run once, as Administrator
  $a = New-ScheduledTaskAction -Execute "nvidia-smi.exe" -Argument "-pl 400"
  $t = New-ScheduledTaskTrigger -AtStartup
  Register-ScheduledTask -TaskName "GPU power limit 400W" -Action $a -Trigger $t -User SYSTEM -RunLevel Highest
  ```
- Check it: `nvidia-smi --query-gpu=index,pci.bus_id,power.limit --format=csv`
- The bench report shows each card's limit and "Limited by: power" when the
  limit holds the clock down. At 400 W scrypt, skein and qubit all run at 100%
  load against the power limit, so for those algos hash per watt is what
  matters.

## GPU numbering

The miner's GPU numbers (`-d 0,1`) match `nvidia-smi`. Both list GPUs in PCI
bus order. The miner prints each GPU's PCI address at startup and in the
selftest (`GPU #1: ... PCI 0D:00.0`), so compare it with
`nvidia-smi --query-gpu=index,pci.bus_id --format=csv` to be sure which card is
which.

### Task Manager numbers GPUs differently

Windows Task Manager counts every graphics adapter, including a CPU's
integrated GPU (e.g. AMD Radeon on a Ryzen 7000). On such a PC Task Manager's
"GPU 0" is the integrated one and the NVIDIA cards are GPU 1, 2, ..., while
the miner and `nvidia-smi` count only NVIDIA cards from 0. Match them by
name and PCI address, not by number.

Task Manager's GPU graph also shows the **3D** engine by default, so a card
mining at full power can read 0-15% there. Pick the **Compute** or **Cuda**
graph from one of the engine drop-downs, or use `nvidia-smi`, to see the
real load.

## PCIe slots and risers

Mining sends almost no data over PCIe. A card in an x4 slot (or an x1 riser)
hashes the same as one in x16. In our tests the x4 card was slightly faster
because it ran cooler. A riser can still cause the "GPU is lost" errors above.

## Windows watchdog (TDR)

Windows resets the display driver when one GPU launch runs longer than 2 s. The
miner keeps each batch near 60 ms (`--gpu-intensity auto`), well clear of that.
A fixed high `--gpu-intensity` on a slow card can hit it. Do not raise
`TdrDelay` in the registry to work around that; lower the intensity or use
`auto`.

## When a GPU fails while mining

On any CUDA error (driver reset, illegal address, out of memory) the miner logs
`GPU #N: <what>: <CUDA error name>`, resets that GPU's CUDA context and retries
after 5 s, doubling the wait with each failure in a row up to 5 minutes. The
other GPUs keep mining. A GPU that is lost (above) keeps failing until the PC
is restarted.

## Overclocks

An unstable memory or core overclock shows up as `cudaErrorIllegalAddress`,
`cudaErrorLaunchFailure`, or shares rejected as low difficulty. The miner checks
every GPU result on the CPU before submitting, so a bad hash is never sent; it
is logged as `GPU #N: ... failed CPU check`. Back off the overclock until
`--selftest` passes and the errors stop.

## CUDA module loading

The miner uses the CUDA default (lazy loading): a kernel is loaded the first
time it runs, which keeps startup fast and VRAM use low. `CUDA_MODULE_LOADING=EAGER`
loads everything at startup and is only useful for debugging.

## Development without a GPU

A VM without GPU passthrough builds the CUDA code fine, but every CUDA call
returns `cudaErrorInsufficientDriver` (35). `--selftest` then runs only the host
checks (CPU references and host emulation of the kernels) and fails the GPU
part. Kernel changes must be checked on real hardware.
