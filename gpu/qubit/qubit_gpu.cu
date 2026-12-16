// qubit GPU entry — luffa → cubehash → shavite → simd → echo pipeline.
// Ported from tpruvot/ccminer qubit/qubit.cu (GPLv3).

#include <cuda_runtime.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <mutex>

#include "ccminer_compat.h"
#include "cuda_helper.h"
#include "qubit_gpu.h"

// Per-stage kernels.
void qubit_luffa512_cpu_init(int thr_id, uint32_t threads);
void qubit_luffa512_cpu_setBlock_80(void *pdata);
void qubit_luffa512_cpu_hash_80(int thr_id, uint32_t threads,
                                uint32_t startNounce, uint32_t *d_hash, int order);

void x11_cubehash512_cpu_init(int thr_id, uint32_t threads);
void x11_cubehash512_cpu_hash_64(int thr_id, uint32_t threads, uint32_t startNounce,
                                 uint32_t *d_nonceVector, uint32_t *d_hash, int order);

void x11_shavite512_cpu_init(int thr_id, uint32_t threads);
void x11_shavite512_cpu_hash_64(int thr_id, uint32_t threads, uint32_t startNounce,
                                uint32_t *d_nonceVector, uint32_t *d_hash, int order);

int  x11_simd512_cpu_init(int thr_id, uint32_t threads);
void x11_simd512_cpu_free(int thr_id);
void x11_simd512_cpu_hash_64(int thr_id, uint32_t threads, uint32_t startNounce,
                             uint32_t *d_nonceVector, uint32_t *d_hash, int order);

void x11_echo512_cpu_init(int thr_id, uint32_t threads);
void x11_echo512_cpu_hash_64(int thr_id, uint32_t threads, uint32_t startNounce,
                             uint32_t *d_nonceVector, uint32_t *d_hash, int order);

// Fast path: alexis78/ccminer kernels (gpu/qubit/fast), 3 launches instead
// of 5, with the 64-bit target test fused into the final echo round.
void qf_qubit_luffa512_cpu_setBlock_80(void *pdata);
void qf_qubit_luffa512_cpu_hash_80(int thr_id, uint32_t threads, uint32_t startNounce,
                                   uint32_t *d_outputHash);
void qf_x11_cubehash_shavite512_cpu_hash_64(int thr_id, uint32_t threads, uint32_t *d_hash, int aes);
void qf_x11_simd_echo_512_cpu_init(int thr_id, uint32_t threads);
void qf_x11_simd_echo_512_cpu_free(int thr_id);
void qf_x11_simd_echo512_cpu_hash_64_final(int thr_id, uint32_t threads, uint32_t *d_hash,
                                           uint32_t *d_resNonce, const uint64_t target, int aes);

// cuda_check_cpu_* come from cuda_helper.h.

static uint32_t *g_d_hash[MAX_GPUS] = { NULL };
static int       g_init[MAX_GPUS]   = { 0 };
static int       g_legacy[MAX_GPUS] = { 0 };     // 1 = tpruvot 5-kernel path
static uint32_t *g_d_res[MAX_GPUS]  = { NULL };  // fast path: 2 slots x 2 thread offsets
static uint32_t *g_h_res[MAX_GPUS]  = { NULL };  // pinned, same layout
static cudaEvent_t g_ev[MAX_GPUS][2];            // slot's results are on the host
static uint32_t  g_slot_n[MAX_GPUS][2];          // slot's batch: size, first nonce
static uint32_t  g_slot_start[MAX_GPUS][2];
static uint32_t  g_slot_found[MAX_GPUS][2][2];   // legacy path: results kept here
static uint64_t  g_target64[MAX_GPUS];           // target words 6..7
static int       g_aes[MAX_GPUS];                // fast path AES layout, see below

// --selftest hooks (dgbminergpu.c): name each kernel and wait for it, so a
// kernel that never finishes is reported by name.
extern "C" int dgb_selftest_active;
extern "C" void dgb_selftest_mark(const char *step);
static void st_kernel(const char *name)
{
    if (!dgb_selftest_active) return;
    dgb_selftest_mark(name);
    cudaError_t e = cudaDeviceSynchronize();
    if (e != cudaSuccess) fprintf(stdout, "  %s: %s\n", name, cudaGetErrorString(e));
}

// DGB_QUBIT_LEGACY=1 selects the old 5-kernel pipeline (for A/B benchmarks).
static int qubit_want_legacy(void)
{
    const char *e = getenv("DGB_QUBIT_LEGACY");
    return e && *e && *e != '0';
}

// AES table layouts for shavite and echo (gpu/qubit/fast/qf_aes.cuh).
// Which is fastest depends on the GPU, so the miner times them per card.
static const char *const g_aes_names[DGB_QUBIT_AES_COUNT] = { "4t", "sp32", "sp16" };

extern "C" int dgb_qubit_gpu_aes_count(int thr_id)
{
    return g_legacy[thr_id] ? 1 : DGB_QUBIT_AES_COUNT;
}

extern "C" const char *dgb_qubit_aes_name(int aes)
{
    return (aes >= 0 && aes < DGB_QUBIT_AES_COUNT) ? g_aes_names[aes] : "?";
}

extern "C" int dgb_qubit_aes_parse(const char *s)
{
    if (!s || !*s) return -1;
    for (int i = 0; i < DGB_QUBIT_AES_COUNT; i++)
        if (!strcmp(s, g_aes_names[i])) return i;
    return -1;
}

extern "C" void dgb_qubit_gpu_set_aes(int thr_id, int aes)
{
    g_aes[thr_id] = (aes >= 0 && aes < DGB_QUBIT_AES_COUNT) ? aes : 0;
}

extern "C" int dgb_qubit_gpu_init(int thr_id, int device_id, uint32_t throughput)
{
    if (g_init[thr_id]) return 0;
    cudaError_t err = cudaSetDevice(device_id);
    if (err != cudaSuccess) {
        fprintf(stderr, "GPU #%d: cudaSetDevice(%d) failed: %s\n",
                thr_id, device_id, cudaGetErrorString(err));
        return -1;
    }
    // The fused fast kernels have no bounds check: whole 256-thread blocks only.
    if (throughput < 256 || (throughput & 255) != 0) {
        fprintf(stderr, "GPU #%d: qubit batch %u must be a multiple of 256\n", thr_id, throughput);
        return -1;
    }
    g_legacy[thr_id] = qubit_want_legacy();
    CUDA_SAFE_CALL(cudaMalloc(&g_d_hash[thr_id], 64 * (size_t)throughput));
    if (g_legacy[thr_id]) {
        qubit_luffa512_cpu_init(thr_id, throughput);
        x11_cubehash512_cpu_init(thr_id, throughput);
        x11_shavite512_cpu_init(thr_id, throughput);
        x11_simd512_cpu_init(thr_id, throughput);
        x11_echo512_cpu_init(thr_id, throughput);
        cuda_check_cpu_init(thr_id, throughput);
    } else {
        qf_x11_simd_echo_512_cpu_init(thr_id, throughput);
        CUDA_SAFE_CALL(cudaMalloc(&g_d_res[thr_id], 4 * sizeof(uint32_t)));
        CUDA_SAFE_CALL(cudaMallocHost(&g_h_res[thr_id], 4 * sizeof(uint32_t)));
        for (int s = 0; s < 2; s++)
            CUDA_SAFE_CALL(cudaEventCreateWithFlags(&g_ev[thr_id][s], cudaEventDisableTiming));
    }
    CUDA_SAFE_CALL(cudaDeviceSynchronize());
    if (cudaGetLastError() != cudaSuccess) return -1;
    g_init[thr_id] = 1;
    return 0;
}

extern "C" void dgb_qubit_gpu_free(int thr_id)
{
    if (!g_init[thr_id]) return;
    cudaDeviceSynchronize();
    if (g_d_hash[thr_id]) cudaFree(g_d_hash[thr_id]);
    g_d_hash[thr_id] = NULL;
    if (g_legacy[thr_id]) {
        x11_simd512_cpu_free(thr_id);
        cuda_check_cpu_free(thr_id);
    } else {
        qf_x11_simd_echo_512_cpu_free(thr_id);
        cudaFree(g_d_res[thr_id]);     g_d_res[thr_id] = NULL;
        cudaFreeHost(g_h_res[thr_id]); g_h_res[thr_id] = NULL;
        for (int s = 0; s < 2; s++) cudaEventDestroy(g_ev[thr_id][s]);
    }
    g_init[thr_id] = 0;
}

// Both luffa setBlock implementations stage the header in a single static
// host buffer before copying it to the current device, so GPU threads must
// not run them concurrently.
static std::mutex g_setblock_mtx;

extern "C" void dgb_qubit_gpu_set_block_80(int thr_id, const void *pdata80)
{
    std::lock_guard<std::mutex> lock(g_setblock_mtx);
    if (g_legacy[thr_id]) qubit_luffa512_cpu_setBlock_80((void*)pdata80);
    else                  qf_qubit_luffa512_cpu_setBlock_80((void*)pdata80);
}

extern "C" void dgb_qubit_gpu_set_target(int thr_id, const void *ptarget)
{
    if (g_legacy[thr_id]) cuda_check_cpu_setTarget(ptarget);
    else                  memcpy(&g_target64[thr_id], (const uint32_t*)ptarget + 6, 8);
}

// Device memory per nonce: 64 B hash + simd's 1024 B temp + 128 B state.
#define QUBIT_BYTES_PER_NONCE (64u + 1024u + 128u)

extern "C" uint32_t dgb_qubit_gpu_fit(int device_id, uint32_t want)
{
    size_t free_b = 0, total_b = 0;
    if (cudaSetDevice(device_id) != cudaSuccess ||
        cudaMemGetInfo(&free_b, &total_b) != cudaSuccess) {
        cudaGetLastError();
        return want;
    }
    const size_t budget = free_b / 10 * 6;
    while (want > 256 && (size_t)want * QUBIT_BYTES_PER_NONCE > budget)
        want >>= 1;
    return want;
}

static uint32_t qubit_scan_legacy(int thr_id, uint32_t throughput,
                                  uint32_t startNonce, uint32_t *secNonce);

extern "C" void dgb_qubit_gpu_launch(int thr_id, int slot, uint32_t throughput,
                                     uint32_t startNonce)
{
    slot &= 1;
    g_slot_n[thr_id][slot] = throughput;
    g_slot_start[thr_id][slot] = startNonce;
    if (g_legacy[thr_id]) {
        // The legacy kernels sync internally: run the batch now.
        uint32_t sec;
        g_slot_found[thr_id][slot][0] = qubit_scan_legacy(thr_id, throughput, startNonce, &sec);
        g_slot_found[thr_id][slot][1] = sec;
        return;
    }
    uint32_t *d_res = g_d_res[thr_id] + 2 * slot;
    // The fused kernels only run whole 256-thread blocks. A short final
    // batch is rounded up (it never exceeds the allocated batch) and hits
    // past the requested range are dropped, so this GPU never submits a
    // nonce from a neighbouring GPU's slice.
    const uint32_t launch = (throughput + 255u) & ~255u;
    cudaMemsetAsync(d_res, 0xff, 2 * sizeof(uint32_t));
    st_kernel("qubit: result reset done; launching kernel 1/3 (luffa)");
    qf_qubit_luffa512_cpu_hash_80(thr_id, launch, startNonce, g_d_hash[thr_id]);
    st_kernel("qubit kernel 1/3 (luffa) running");
    qf_x11_cubehash_shavite512_cpu_hash_64(thr_id, launch, g_d_hash[thr_id], g_aes[thr_id]);
    st_kernel("qubit kernel 2/3 (cubehash+shavite) running");
    qf_x11_simd_echo512_cpu_hash_64_final(thr_id, launch, g_d_hash[thr_id],
                                          d_res, g_target64[thr_id], g_aes[thr_id]);
    st_kernel("qubit kernel 3/3 (simd+echo) running");
    cudaMemcpyAsync(g_h_res[thr_id] + 2 * slot, d_res, 2 * sizeof(uint32_t),
                    cudaMemcpyDeviceToHost, 0);
    cudaEventRecord(g_ev[thr_id][slot], 0);
}

extern "C" uint32_t dgb_qubit_gpu_collect(int thr_id, int slot, uint32_t *secNonce)
{
    slot &= 1;
    *secNonce = UINT32_MAX;
    if (g_legacy[thr_id]) {
        *secNonce = g_slot_found[thr_id][slot][1];
        return g_slot_found[thr_id][slot][0];
    }
    if (cudaEventSynchronize(g_ev[thr_id][slot]) != cudaSuccess)
        return UINT32_MAX;                  // caller checks dgb_gpu_check_error()
    const uint32_t throughput = g_slot_n[thr_id][slot];
    const uint32_t startNonce = g_slot_start[thr_id][slot];
    const uint32_t *res = g_h_res[thr_id] + 2 * slot;
    uint32_t r0 = res[0], r1 = res[1];
    if (r0 >= throughput) { r0 = r1; r1 = UINT32_MAX; }
    if (r0 >= throughput) return UINT32_MAX;
    if (r1 < throughput && r1 != r0) *secNonce = startNonce + r1;
    return startNonce + r0;
}

extern "C" uint32_t dgb_qubit_gpu_scan(int thr_id, uint32_t throughput,
                                       uint32_t startNonce, uint32_t *secNonce)
{
    dgb_qubit_gpu_launch(thr_id, 0, throughput, startNonce);
    return dgb_qubit_gpu_collect(thr_id, 0, secNonce);
}

static uint32_t qubit_scan_legacy(int thr_id, uint32_t throughput,
                                  uint32_t startNonce, uint32_t *secNonce)
{
    *secNonce = UINT32_MAX;
    int order = 0;
    qubit_luffa512_cpu_hash_80(thr_id, throughput, startNonce, g_d_hash[thr_id], order++);
    x11_cubehash512_cpu_hash_64(thr_id, throughput, startNonce, NULL, g_d_hash[thr_id], order++);
    x11_shavite512_cpu_hash_64(thr_id, throughput, startNonce, NULL, g_d_hash[thr_id], order++);
    x11_simd512_cpu_hash_64(thr_id, throughput, startNonce, NULL, g_d_hash[thr_id], order++);
    x11_echo512_cpu_hash_64(thr_id, throughput, startNonce, NULL, g_d_hash[thr_id], order++);
    uint32_t found = cuda_check_hash(thr_id, throughput, startNonce, g_d_hash[thr_id]);
    if (found != UINT32_MAX) {
        uint32_t sec = cuda_check_hash_suppl(thr_id, throughput, startNonce, g_d_hash[thr_id], 1);
        if (sec != 0 && sec != found) *secNonce = sec;
    }
    return found;
}
