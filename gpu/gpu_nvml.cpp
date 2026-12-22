// Per-GPU temperature, power, fan and clock through NVML, and the power
// limit (--power-limit), which is put back when the miner exits.
//
// nvml.dll ships with every NVIDIA driver (System32), so it is loaded at run
// time instead of linking the CUDA toolkit's nvml.lib: the miner still starts
// on a machine where it is missing, and simply reports no sensor data.
// CUDA device ordinals are mapped to NVML handles by PCI bus id, because the
// two libraries may enumerate the cards in different orders.

#include "gpu_manager.h"

#include <stdio.h>
#include <string.h>

#if defined(USE_CUDA) && defined(_WIN32)
#include <windows.h>
#include <mutex>
#include <cuda_runtime.h>

typedef int nvmlReturn_t;              // NVML_SUCCESS = 0
typedef struct nvmlDevice_st *nvmlDevice_t;

typedef nvmlReturn_t (*pfn_init)(void);
typedef nvmlReturn_t (*pfn_by_pci)(const char *, nvmlDevice_t *);
typedef nvmlReturn_t (*pfn_temp)(nvmlDevice_t, int, unsigned int *);
typedef nvmlReturn_t (*pfn_uint)(nvmlDevice_t, unsigned int *);
typedef nvmlReturn_t (*pfn_clock)(nvmlDevice_t, int, unsigned int *);
typedef struct { unsigned int gpu, memory; } nvmlUtilization_t;
typedef nvmlReturn_t (*pfn_util)(nvmlDevice_t, nvmlUtilization_t *);
typedef nvmlReturn_t (*pfn_u64)(nvmlDevice_t, unsigned long long *);
typedef nvmlReturn_t (*pfn_uint2)(nvmlDevice_t, unsigned int *, unsigned int *);
typedef nvmlReturn_t (*pfn_set)(nvmlDevice_t, unsigned int);
typedef nvmlReturn_t (*pfn_str)(char *, unsigned int);

static struct {
    pfn_init   init;
    pfn_by_pci by_pci;
    pfn_temp   temperature;   // nvmlDeviceGetTemperature
    pfn_uint   power;         // nvmlDeviceGetPowerUsage (mW)
    pfn_uint   fan;           // nvmlDeviceGetFanSpeed (%)
    pfn_clock  clock;         // nvmlDeviceGetClockInfo (MHz)
    pfn_util   util;          // nvmlDeviceGetUtilizationRates (%)
    pfn_u64    reasons;       // nvmlDeviceGetCurrentClocksEventReasons / ...ThrottleReasons
    pfn_uint   pl_default;    // nvmlDeviceGetPowerManagementDefaultLimit (mW)
    pfn_uint   pl_get;        // nvmlDeviceGetPowerManagementLimit (mW)
    pfn_uint2  pl_range;      // nvmlDeviceGetPowerManagementLimitConstraints (mW)
    pfn_set    pl_set;        // nvmlDeviceSetPowerManagementLimit (mW; administrator)
    pfn_uint   display;       // nvmlDeviceGetDisplayActive (1 = a display is set up on it)
    pfn_str    driver;        // nvmlSystemGetDriverVersion ("581.15")
} nv;

static std::once_flag g_once;
static int            g_ok = 0;
static nvmlDevice_t   g_dev[DGB_MAX_GPUS];
static int            g_have[DGB_MAX_GPUS];
// The limit each card had before --power-limit (mW; 0 = not touched) and the
// one set. When they are equal the card may still carry the limit of an
// earlier run that was killed, so the card's default is put back instead.
static unsigned int   g_pl_orig[DGB_MAX_GPUS];
static unsigned int   g_pl_set[DGB_MAX_GPUS];
static std::mutex     g_pl_lock;
static char           g_pl_err[DGB_MAX_GPUS][200];  // why the last set failed ("" = it did not)

static void nvml_load(void)
{
    // System32 only (no current-directory DLL planting), then the old
    // driver location.
    HMODULE h = LoadLibraryExA("nvml.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!h)
        h = LoadLibraryExA("C:\\Program Files\\NVIDIA Corporation\\NVSMI\\nvml.dll",
                           NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!h) return;

    nv.init        = (pfn_init)  GetProcAddress(h, "nvmlInit_v2");
    nv.by_pci      = (pfn_by_pci)GetProcAddress(h, "nvmlDeviceGetHandleByPciBusId_v2");
    nv.temperature = (pfn_temp)  GetProcAddress(h, "nvmlDeviceGetTemperature");
    nv.power       = (pfn_uint)  GetProcAddress(h, "nvmlDeviceGetPowerUsage");
    nv.fan         = (pfn_uint)  GetProcAddress(h, "nvmlDeviceGetFanSpeed");
    nv.clock       = (pfn_clock) GetProcAddress(h, "nvmlDeviceGetClockInfo");
    nv.util        = (pfn_util)  GetProcAddress(h, "nvmlDeviceGetUtilizationRates");
    nv.reasons     = (pfn_u64)   GetProcAddress(h, "nvmlDeviceGetCurrentClocksEventReasons");
    if (!nv.reasons)   // the older name, same function
        nv.reasons = (pfn_u64)   GetProcAddress(h, "nvmlDeviceGetCurrentClocksThrottleReasons");
    nv.pl_default  = (pfn_uint)  GetProcAddress(h, "nvmlDeviceGetPowerManagementDefaultLimit");
    nv.pl_get      = (pfn_uint)  GetProcAddress(h, "nvmlDeviceGetPowerManagementLimit");
    nv.pl_range    = (pfn_uint2) GetProcAddress(h, "nvmlDeviceGetPowerManagementLimitConstraints");
    nv.pl_set      = (pfn_set)   GetProcAddress(h, "nvmlDeviceSetPowerManagementLimit");
    nv.display     = (pfn_uint)  GetProcAddress(h, "nvmlDeviceGetDisplayActive");
    nv.driver      = (pfn_str)   GetProcAddress(h, "nvmlSystemGetDriverVersion");
    if (!nv.init || !nv.by_pci || nv.init() != 0) return;

    int n = 0;
    if (cudaGetDeviceCount(&n) != cudaSuccess) { cudaGetLastError(); return; }
    if (n > DGB_MAX_GPUS) n = DGB_MAX_GPUS;
    for (int i = 0; i < n; i++) {
        char bus[32];
        if (cudaDeviceGetPCIBusId(bus, sizeof(bus), i) != cudaSuccess) {
            cudaGetLastError();
            continue;
        }
        if (nv.by_pci(bus, &g_dev[i]) == 0) g_have[i] = 1;
    }
    g_ok = 1;
}

extern "C" int gpu_sensors_read(int device, GpuSensors *out)
{
    memset(out, 0, sizeof(*out));
    out->temp_c = out->power_w = out->fan_pct = out->sm_mhz = out->util_pct = out->power_limit_w = -1;
    std::call_once(g_once, nvml_load);
    if (!g_ok || device < 0 || device >= DGB_MAX_GPUS || !g_have[device]) return -1;

    const nvmlDevice_t d = g_dev[device];
    unsigned int v;
    if (nv.temperature && nv.temperature(d, 0 /* NVML_TEMPERATURE_GPU */, &v) == 0)
        out->temp_c = (int)v;
    if (nv.power && nv.power(d, &v) == 0)
        out->power_w = (int)((v + 500) / 1000);
    if (nv.pl_get && nv.pl_get(d, &v) == 0)
        out->power_limit_w = (int)((v + 500) / 1000);
    if (nv.fan && nv.fan(d, &v) == 0)          // fails on fanless/passive cards
        out->fan_pct = (int)v;
    if (nv.clock && nv.clock(d, 1 /* NVML_CLOCK_SM */, &v) == 0)
        out->sm_mhz = (int)v;
    nvmlUtilization_t u;
    if (nv.util && nv.util(d, &u) == 0)
        out->util_pct = (int)u.gpu;
    unsigned long long r;
    if (nv.reasons && nv.reasons(d, &r) == 0) {
        // nvmlClocksEventReason*: 0x4 SwPowerCap, 0x80 HwPowerBrakeSlowdown,
        // 0x20 SwThermalSlowdown, 0x40 HwThermalSlowdown, 0x8 HwSlowdown.
        if (r & (0x4ull | 0x80ull)) out->throttle |= GPU_THROTTLE_POWER;
        if (r & (0x20ull | 0x40ull)) out->throttle |= GPU_THROTTLE_THERMAL;
        if ((r & 0x8ull) && !(r & (0x40ull | 0x80ull))) out->throttle |= GPU_THROTTLE_OTHER;
    }
    return 0;
}

extern "C" int gpu_display_active(int device)
{
    std::call_once(g_once, nvml_load);
    if (!g_ok || !nv.display || device < 0 || device >= DGB_MAX_GPUS || !g_have[device]) return -1;
    unsigned int v = 0;
    return nv.display(g_dev[device], &v) == 0 ? (v != 0) : -1;
}

extern "C" int gpu_driver_version(char *out, int len)
{
    if (len > 0) out[0] = 0;
    std::call_once(g_once, nvml_load);
    if (!g_ok || !nv.driver || len < 2) return -1;
    return nv.driver(out, (unsigned)len) == 0 ? 0 : -1;
}

extern "C" int gpu_power_range(int device, int *def_w, int *min_w, int *max_w)
{
    *def_w = *min_w = *max_w = -1;
    std::call_once(g_once, nvml_load);
    if (!g_ok || device < 0 || device >= DGB_MAX_GPUS || !g_have[device]) return -1;
    unsigned int d = 0, lo = 0, hi = 0;
    if (nv.pl_default && nv.pl_default(g_dev[device], &d) == 0) *def_w = (int)((d + 500) / 1000);
    if (nv.pl_range && nv.pl_range(g_dev[device], &lo, &hi) == 0) {
        *min_w = (int)((lo + 500) / 1000);
        *max_w = (int)((hi + 500) / 1000);
    }
    return *def_w > 0 ? 0 : -1;
}

static const char *pl_error(nvmlReturn_t r)
{
    switch (r) {
    case 3:  return "this card or driver does not allow changing it";
    case 4:  return "needs administrator rights (run the miner, or the app, as administrator)";
    default: return "NVML refused it";
    }
}

static int pl_set(int device, int pct, char *msg, int len);

extern "C" int gpu_power_limit_set(int device, int pct, char *msg, int len)
{
    const int r = pl_set(device, pct, msg, len);
    if (device >= 0 && device < DGB_MAX_GPUS) {
        std::lock_guard<std::mutex> lk(g_pl_lock);
        snprintf(g_pl_err[device], sizeof(g_pl_err[device]), "%s", r ? msg : "");
    }
    return r;
}

extern "C" const char *gpu_power_limit_error(int device)
{
    if (device < 0 || device >= DGB_MAX_GPUS || !g_pl_err[device][0]) return NULL;
    return g_pl_err[device];
}

static int pl_set(int device, int pct, char *msg, int len)
{
    if (len > 0) msg[0] = 0;
    std::call_once(g_once, nvml_load);
    if (!g_ok || device < 0 || device >= DGB_MAX_GPUS || !g_have[device]) {
        snprintf(msg, len, "power limit not set: NVML (part of the NVIDIA driver) is not available");
        return -1;
    }
    if (!nv.pl_default || !nv.pl_get || !nv.pl_set) {
        snprintf(msg, len, "power limit not set: this driver's NVML has no power limit functions");
        return -1;
    }
    const nvmlDevice_t d = g_dev[device];
    unsigned int def = 0, cur = 0, lo = 0, hi = 0;
    nvmlReturn_t r = nv.pl_default(d, &def);
    if (r == 0) r = nv.pl_get(d, &cur);
    if (r != 0 || def == 0) {
        snprintf(msg, len, "power limit not set: %s", pl_error(r ? r : 3));
        return -1;
    }
    if (!nv.pl_range || nv.pl_range(d, &lo, &hi) != 0) { lo = 0; hi = def; }

    unsigned int want = (unsigned int)((unsigned long long)def * (unsigned)pct / 100);
    const char *note = "";
    if (lo && want < lo) { want = lo; note = ", raised to the card's minimum"; }
    if (hi && want > hi) { want = hi; note = ", lowered to the card's maximum"; }

    std::lock_guard<std::mutex> lk(g_pl_lock);
    if (want != cur) {
        r = nv.pl_set(d, want);
        if (r != 0) {
            snprintf(msg, len, "power limit %u W not set: %s (it stays at %u W)",
                     (want + 500) / 1000, pl_error(r), (cur + 500) / 1000);
            return -1;
        }
    }
    if (!g_pl_orig[device]) g_pl_orig[device] = cur;
    g_pl_set[device] = want;
    snprintf(msg, len, "power limit %u W (%d%% of the %u W default%s; card allows %u-%u W)",
             (want + 500) / 1000, pct, (def + 500) / 1000, note,
             (lo + 500) / 1000, (hi + 500) / 1000);
    return 0;
}

extern "C" int gpu_power_limit_restore(void)
{
    std::lock_guard<std::mutex> lk(g_pl_lock);
    int n = 0;
    for (int i = 0; i < DGB_MAX_GPUS; i++) {
        if (!g_pl_orig[i]) continue;
        unsigned int back = g_pl_orig[i], def = 0;
        if (back == g_pl_set[i] && back != 0 && nv.pl_default && nv.pl_default(g_dev[i], &def) == 0 && def)
            back = def;
        unsigned int cur = 0;
        if (nv.pl_get && nv.pl_get(g_dev[i], &cur) == 0 && cur == back) n++;
        else if (nv.pl_set && nv.pl_set(g_dev[i], back) == 0) n++;
        g_pl_orig[i] = g_pl_set[i] = 0;
    }
    return n;
}

#else

extern "C" int gpu_power_limit_set(int device, int pct, char *msg, int len)
{
    (void)device; (void)pct;
    if (len > 0) snprintf(msg, len, "power limit not set: built without GPU support");
    return -1;
}

extern "C" int gpu_power_limit_restore(void) { return 0; }

extern "C" const char *gpu_power_limit_error(int device) { (void)device; return NULL; }

extern "C" int gpu_display_active(int device) { (void)device; return -1; }

extern "C" int gpu_driver_version(char *out, int len) { if (len > 0) out[0] = 0; return -1; }

extern "C" int gpu_power_range(int device, int *def_w, int *min_w, int *max_w)
{
    (void)device;
    *def_w = *min_w = *max_w = -1;
    return -1;
}

extern "C" int gpu_sensors_read(int device, GpuSensors *out)
{
    (void)device;
    memset(out, 0, sizeof(*out));
    out->temp_c = out->power_w = out->fan_pct = out->sm_mhz = out->util_pct = out->power_limit_w = -1;
    return -1;
}

#endif
