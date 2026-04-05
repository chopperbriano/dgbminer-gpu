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

extern "C" int gpu_enumerate_devices(int *count)
{
    if (count) *count = 0;
#ifdef USE_CUDA
    int n = 0;
    cudaError_t err = cudaGetDeviceCount(&n);
    if (err != cudaSuccess) {
        return -1;
    }
    if (n > DGB_MAX_GPUS) n = DGB_MAX_GPUS;
    populate_device_sm_table();
    for (int i = 0; i < n; i++) {
        g_gpu_device_map[i] = i;
    }
    g_gpu_active = n;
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
    fprintf(stderr, "dgbminergpu built without CUDA support.\n");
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

    char *tok = strtok(buf, ",");
    while (tok && count < DGB_MAX_GPUS) {
        char *end = NULL;
        long idx = strtol(tok, &end, 10);
        if (end == tok || idx < 0 || idx >= DGB_MAX_GPUS) {
            return -1;
        }
        g_gpu_device_map[count++] = (int)idx;
        tok = strtok(NULL, ",");
    }
    g_gpu_active = count;

#ifdef USE_CUDA
    populate_device_sm_table();
#endif
    return count;
}

extern "C" int  gpu_is_disabled(void)    { return g_gpu_disabled || g_gpu_active == 0; }
extern "C" void gpu_set_disabled(int d)  { g_gpu_disabled = d ? 1 : 0; }
extern "C" int  gpu_active_count(void)   { return g_gpu_disabled ? 0 : g_gpu_active; }

extern "C" int gpu_device_for_thread(int thr_id)
{
    if (thr_id < 0 || thr_id >= g_gpu_active) return -1;
    return g_gpu_device_map[thr_id];
}
