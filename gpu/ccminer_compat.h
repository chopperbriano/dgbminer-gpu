// ccminer compatibility shim — minimal glue that lets ccminer-style
// CUDA kernel .cu files compile and run against our cpuminer-opt derived
// host runtime. Scope: just enough to support the five DGB algos.
//
// This header is only included from .cu/.cpp translation units under gpu/.
// It MUST NOT be pulled into the host C/CXX sources, which already use
// our miner.h / algo-gate-api.h.
//
// cuda_helper.h (also included from the kernels) provides MAX_GPUS,
// device_map/device_sm/cuda_arch declarations, CUDA_SAFE_CALL, etc. We
// just supply *definitions* for those symbols plus a handful of helper
// functions the kernels call (gpulog, throughput2intensity, ...).

#ifndef DGB_CCMINER_COMPAT_H
#define DGB_CCMINER_COMPAT_H

#include <stdint.h>
#include <stdio.h>
#include <cuda_runtime.h>

// Alignment macro ccminer sprinkles over stack buffers.
#ifndef _ALIGN
#define _ALIGN(x) __declspec(align(x))
#endif

// __thread -> __declspec(thread) on MSVC (nvcc host compiler). This is
// normally provided by compat.h, but that header is not force-included
// into CUDA translation units.
#if defined(_MSC_VER) && !defined(__thread)
#define __thread __declspec(thread)
#endif

// applog() stub that forwards to gpulog() (host-thread 0 tag). Defining
// this as a macro avoids the need to link against the host miner.h's
// applog, which has a different signature and pulls in BOOL/windows.h.
#define applog(prio, ...) gpulog((prio), 0, __VA_ARGS__)

// Log priority levels used by gpulog().
#ifndef LOG_ERR
#define LOG_ERR     3
#define LOG_WARNING 4
#define LOG_NOTICE  5
#define LOG_INFO    6
#define LOG_DEBUG   7
#endif

// ---------------------------------------------------------------------------
// Integer mirrors of our BOOL host globals. Populated by
// ccminer_compat_sync() at init time.
// ---------------------------------------------------------------------------
#ifdef __cplusplus
extern "C" {
#endif

extern int gpu_threads;
extern int opt_cudaschedule;
extern int opt_benchmark_ccminer;
extern int opt_quiet_ccminer;
extern int opt_debug_ccminer;
extern int have_stratum_ccminer;
extern int have_longpoll_ccminer;
extern int bench_algo;

// Called from host init once opt_* / have_* are known.
void ccminer_compat_sync(int benchmark, int quiet, int debug,
                         int stratum, int longpoll);

// Runtime helpers ccminer kernels call.
void gpulog(int prio, int thr_id, const char *fmt, ...);
void gpu_increment_reject(int thr_id);
uint32_t cuda_default_throughput(int thr_id, uint32_t defcount);
double throughput2intensity(uint32_t throughput);

#ifdef __cplusplus
}
#endif

// MyStreamSynchronize, cuda_get_arch, and cudaReportHardwareFailure are
// declared in cuda_helper.h with C++ linkage and defined in
// ccminer_compat.cpp / cuda_checkhash.cu. We do NOT re-declare them here.

// Aliases so verbatim ccminer kernel code sees the names it expects.
// (Our host runtime has opt_benchmark / opt_quiet / have_stratum /
// have_longpoll as BOOL with the ccminer names already — these aliases
// point the kernel code at our int mirrors instead, avoiding the type
// mismatch in direct comparisons.)
#define opt_benchmark   opt_benchmark_ccminer
#define opt_quiet       opt_quiet_ccminer
#define opt_debug       opt_debug_ccminer
#define have_stratum    have_stratum_ccminer
#define have_longpoll   have_longpoll_ccminer

#endif // DGB_CCMINER_COMPAT_H
