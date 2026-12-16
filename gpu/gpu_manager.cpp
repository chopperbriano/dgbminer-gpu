// dgbminergpu GPU manager implementation.
//
// Thin wrapper over cudaGetDeviceCount/cudaGetDeviceProperties that also
// owns the device_map[] array ccminer-style kernels expect. On a build
// without WITH_CUDA, all functions return "no devices" and gpu_is_disabled()
// returns true unconditionally.

#include "gpu_manager.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#ifdef USE_CUDA
#include <cuda_runtime.h>
#endif

// Global device table referenced by ported ccminer kernels.
// device_map is indexed by *slot* (worker thread id) and holds the
// physical CUDA device ordinal. device_sm is indexed by *physical*
// device ordinal (ccminer's convention) — lookup is
// device_sm[device_map[thr_id]].
int  g_gpu_device_map[DGB_MAX_GPUS] = { 0 };
int  g_gpu_device_sm[DGB_MAX_GPUS]  = { 0 };
int  g_gpu_active     = 0;
static int  g_gpu_total    = 0;  // detected count, independent of -d
static int  g_gpu_disabled = 0;

#ifdef USE_CUDA
// Populate g_gpu_device_sm[] for every physical device on the host.
static void populate_device_sm_table(void)
{
    int total = 0;
    if (cudaGetDeviceCount(&total) != cudaSuccess) return;
    if (total > DGB_MAX_GPUS) total = DGB_MAX_GPUS;
    for (int i = 0; i < total; i++) {
        cudaDeviceProp prop;
        if (cudaGetDeviceProperties(&prop, i) == cudaSuccess) {
            g_gpu_device_sm[i] = prop.major * 100 + prop.minor * 10;
        }
    }
}
#else
static void populate_device_sm_table(void) {}
#endif

static char g_enum_err[160];

extern "C" const char *gpu_enumerate_error(void) { return g_enum_err; }

extern "C" int gpu_enumerate_devices(int *count)
{
    if (count) *count = 0;
#ifdef USE_CUDA
    int n = 0;
    cudaError_t err = cudaGetDeviceCount(&n);
    if (err != cudaSuccess) {
        // No GPU, or no NVIDIA driver at all, is not an error: CPU mining.
        int drv = 0;
        cudaDriverGetVersion(&drv);
        cudaGetLastError();
        if (err == cudaErrorNoDevice || (err == cudaErrorInsufficientDriver && drv == 0))
            return -1;
        snprintf(g_enum_err, sizeof(g_enum_err), "%s (%s)",
                 cudaGetErrorName(err), cudaGetErrorString(err));
        return -1;
    }
    if (n > DGB_MAX_GPUS) n = DGB_MAX_GPUS;
    populate_device_sm_table();
    for (int i = 0; i < n; i++) {
        g_gpu_device_map[i] = i;
        // Block (sleep) in CUDA sync calls instead of spin-waiting. With
        // the default spin, every GPU worker pins a CPU core at 100%,
        // which starves the stratum thread on rigs with many GPUs and a
        // small CPU. Batches are several ms long, so the wake-up latency
        // is negligible. Must happen before a context exists on the device.
        if (cudaSetDevice(i) == cudaSuccess)
            cudaSetDeviceFlags(cudaDeviceScheduleBlockingSync);
        cudaGetLastError();
    }
    if (n > 0) cudaSetDevice(0);
    g_gpu_active = n;
    g_gpu_total  = n;
    if (count) *count = n;
    return 0;
#else
    (void)count;
    return 0;
#endif
}

extern "C" void gpu_print_devices(void)
{
#ifdef USE_CUDA
    int n = 0;
    if (cudaGetDeviceCount(&n) != cudaSuccess || n == 0) {
        fprintf(stderr, "No CUDA devices detected.\n");
        return;
    }
    for (int i = 0; i < n && i < DGB_MAX_GPUS; i++) {
        cudaDeviceProp p;
        if (cudaGetDeviceProperties(&p, i) == cudaSuccess) {
            fprintf(stderr, "GPU #%d: %s (SM %d.%d, %zu MB)\n",
                    i, p.name, p.major, p.minor,
                    (size_t)(p.totalGlobalMem >> 20));
        }
    }
#else
    fprintf(stderr, "DGBMiner GPU built without CUDA support.\n");
#endif
}

extern "C" int gpu_parse_device_list(const char *sel)
{
    if (!sel || !*sel) {
        // Use all detected devices.
        int n = 0;
        if (gpu_enumerate_devices(&n) != 0) return -1;
        return n;
    }

    int count = 0;
    char buf[256];
    strncpy(buf, sel, sizeof(buf) - 1);
    buf[sizeof(buf) - 1] = '\0';

    int map[DGB_MAX_GPUS];
    char *tok = strtok(buf, ",");
    while (tok) {
        char *end = NULL;
        long idx = strtol(tok, &end, 10);
        if (end == tok || *end || idx < 0 || idx >= DGB_MAX_GPUS || count >= DGB_MAX_GPUS) {
            fprintf(stderr, "-d: invalid device '%s'\n", tok);
            return -1;
        }
        if (g_gpu_total > 0 && idx >= g_gpu_total) {
            fprintf(stderr, "-d: device %ld does not exist (%d detected: 0..%d)\n",
                    idx, g_gpu_total, g_gpu_total - 1);
            return -1;
        }
        for (int k = 0; k < count; k++) {
            if (map[k] == (int)idx) {
                fprintf(stderr, "-d: device %ld listed twice\n", idx);
                return -1;
            }
        }
        map[count++] = (int)idx;
        tok = strtok(NULL, ",");
    }
    for (int k = 0; k < count; k++) g_gpu_device_map[k] = map[k];
    g_gpu_active = count;

#ifdef USE_CUDA
    populate_device_sm_table();
#endif
    return count;
}

// Driver and runtime CUDA versions as 12090 etc. (0 when unknown).
extern "C" void gpu_cuda_versions(int *driver, int *runtime)
{
    *driver = 0; *runtime = 0;
    if (cudaDriverGetVersion(driver) != cudaSuccess) *driver = 0;
    if (cudaRuntimeGetVersion(runtime) != cudaSuccess) *runtime = 0;
    cudaGetLastError();
}

extern "C" int  gpu_is_disabled(void)    { return g_gpu_disabled || g_gpu_active == 0; }
extern "C" void gpu_set_disabled(int d)  { g_gpu_disabled = d ? 1 : 0; }
extern "C" int  gpu_active_count(void)   { return g_gpu_disabled ? 0 : g_gpu_active; }
extern "C" int  gpu_detected_count(void) { return g_gpu_total; }

extern "C" int gpu_device_for_thread(int thr_id)
{
    if (thr_id < 0 || thr_id >= g_gpu_active) return -1;
    return g_gpu_device_map[thr_id];
}

// PCI address of slot idx's device ("01:00.0"), as nvidia-smi and Device
// Manager show it; CUDA's numbering can differ from nvidia-smi's.
extern "C" void gpu_pci_bus(int idx, char *out, int len)
{
    if (len > 0) out[0] = 0;
#ifdef USE_CUDA
    char bus[32];
    if (idx < 0 || idx >= g_gpu_active ||
        cudaDeviceGetPCIBusId(bus, sizeof(bus), g_gpu_device_map[idx]) != cudaSuccess) {
        cudaGetLastError();
        return;
    }
    const char *p = strchr(bus, ':');          // drop the "0000:" domain
    snprintf(out, len, "%s", p ? p + 1 : bus);
#endif
}

extern "C" int gpu_get_info(int idx, char *name_out, int name_len,
                            int *sm_major, int *sm_minor, int *mem_mb)
{
#ifdef USE_CUDA
    if (idx < 0 || idx >= g_gpu_active) return -1;
    int dev_id = g_gpu_device_map[idx];
    cudaDeviceProp p;
    if (cudaGetDeviceProperties(&p, dev_id) != cudaSuccess) return -1;
    if (name_out && name_len > 0) {
        strncpy(name_out, p.name, name_len - 1);
        name_out[name_len - 1] = '\0';
    }
    if (sm_major) *sm_major = p.major;
    if (sm_minor) *sm_minor = p.minor;
    if (mem_mb)   *mem_mb   = (int)(p.totalGlobalMem >> 20);
    return 0;
#else
    (void)idx; (void)name_out; (void)name_len;
    (void)sm_major; (void)sm_minor; (void)mem_mb;
    return -1;
#endif
}
