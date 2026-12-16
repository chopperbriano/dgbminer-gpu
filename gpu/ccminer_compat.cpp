// ccminer compat shim — backing storage and function impls.
//
// Defines the symbols cuda_helper.h declares (device_map, device_sm,
// cuda_arch, MyStreamSynchronize, cuda_get_arch, cudaReportHardwareFailure)
// and the helpers ccminer_compat.h declares (gpulog, throughput2intensity).

#include "ccminer_compat.h"

#include <cuda_runtime.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <math.h>

// ---------------------------------------------------------------------------
// Sizes and storage types chosen to match cuda_helper.h's external decls:
//   extern "C" short device_map[MAX_GPUS];
//   extern "C"  long device_sm[MAX_GPUS];
//   extern "C" short device_mpcount[MAX_GPUS];
//   extern int cuda_arch[MAX_GPUS];
// ---------------------------------------------------------------------------
#ifndef MAX_GPUS
#define MAX_GPUS 16
#endif

// gpu_manager.cpp owns the ground-truth device table; we copy from it.
extern int g_gpu_device_map[MAX_GPUS];
extern int g_gpu_device_sm[MAX_GPUS];

extern "C" {
    short device_map[MAX_GPUS]     = { 0 };
    long  device_sm[MAX_GPUS]      = { 0 };
    short device_mpcount[MAX_GPUS] = { 0 };
}
// cuda_arch[] and cuda_get_arch() are defined in gpu/cuda_checkhash.cu
// (ccminer's original location). We leave those alone here.

int gpu_threads            = 1;
int opt_cudaschedule       = -1;
int opt_benchmark_ccminer  = 0;
int opt_quiet_ccminer      = 0;
int opt_debug_ccminer      = 0;
int have_stratum_ccminer   = 1;
int have_longpoll_ccminer  = 0;
int bench_algo             = -1;  // -1 disables ccminer's benchmark gate

extern "C" void ccminer_compat_sync(int benchmark, int quiet, int debug,
                                    int stratum, int longpoll)
{
    for (int i = 0; i < MAX_GPUS; i++) {
        device_map[i] = (short)g_gpu_device_map[i];
        device_sm[i]  = (long)g_gpu_device_sm[i];
        // device_mpcount populated on first use via cudaGetDeviceProperties
    }
    opt_benchmark_ccminer = benchmark ? 1 : 0;
    opt_quiet_ccminer     = quiet     ? 1 : 0;
    opt_debug_ccminer     = debug     ? 1 : 0;
    have_stratum_ccminer  = stratum   ? 1 : 0;
    have_longpoll_ccminer = longpoll  ? 1 : 0;
}

// ---------------------------------------------------------------------------
// cuda_helper.h function implementations. Note: these are declared with
// C++ linkage in cuda_helper.h (no extern "C"), so our definitions must
// match to resolve the mangled names the callers use.
// ---------------------------------------------------------------------------
cudaError_t MyStreamSynchronize(cudaStream_t stream, int /*order*/, int /*thr_id*/)
{
    return cudaStreamSynchronize(stream);
}

// Non-zero if a CUDA call on this thread's device has failed since the last
// check (clears non-sticky errors; sticky ones such as a lost device keep
// failing). Used by the ccminer-kernel scan loops (skein, qubit).
static thread_local char g_err_text[160];

extern "C" int dgb_gpu_check_error(void)
{
    const cudaError_t e = cudaGetLastError();
    if (e == cudaSuccess) return 0;
    snprintf(g_err_text, sizeof(g_err_text), "%s (%s)",
             cudaGetErrorName(e), cudaGetErrorString(e));
    return 1;
}

// The error dgb_gpu_check_error() last saw on this thread ("" if none);
// reading it clears it.
extern "C" const char *dgb_gpu_error_text(void)
{
    static thread_local char out[160];
    memcpy(out, g_err_text, sizeof(out));
    g_err_text[0] = 0;
    return out;
}

// Destroy the device's CUDA context after a failure (sticky errors such as
// a driver reset / TDR, an illegal address from an unstable overclock), so
// the worker can start over. Every allocation on it is gone afterwards.
extern "C" void dgb_gpu_reset_device(int device_id)
{
    if (cudaSetDevice(device_id) == cudaSuccess) {
        cudaDeviceReset();
        // The reset can drop the primary context's flags (driver dependent);
        // without blocking sync the worker would spin a CPU core at 100%
        // after every pause/resume or error recovery.
        cudaSetDeviceFlags(cudaDeviceScheduleBlockingSync);
    }
    cudaGetLastError();
}

void cudaReportHardwareFailure(int thr_id, cudaError_t error, const char *func)
{
    fprintf(stderr, "GPU #%d: hardware failure in %s: %s\n",
            thr_id, func ? func : "?", cudaGetErrorString(error));
}

// ---------------------------------------------------------------------------
// ccminer_compat.h helper implementations.
// ---------------------------------------------------------------------------
extern "C" void gpulog(int /*prio*/, int thr_id, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "GPU #%d: ", thr_id);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
}

extern "C" void gpu_increment_reject(int thr_id)
{
    fprintf(stderr, "GPU #%d: rejected nonce\n", thr_id);
}

extern "C" uint32_t cuda_default_throughput(int /*thr_id*/, uint32_t defcount)
{
    return defcount;
}

extern "C" double throughput2intensity(uint32_t throughput)
{
    double intensity = 0.;
    uint32_t ws = throughput;
    uint8_t i = 0;
    while (ws > 1) { i++; ws >>= 1; }
    intensity = (double)i;
    if (throughput > (1U << i))
        intensity += ((double)(throughput - (1U << i)) / (1U << i));
    return intensity;
}
