// qubit GPU entry — luffa → cubehash → shavite → simd → echo pipeline.
// Ported from tpruvot/ccminer qubit/qubit.cu (GPLv3).

#include <cuda_runtime.h>
#include <stdint.h>
#include <stdio.h>

#include "ccminer_compat.h"
#include "cuda_helper.h"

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

// cuda_check_cpu_* come from cuda_helper.h.

static uint32_t *g_d_hash[MAX_GPUS] = { NULL };
static int       g_init[MAX_GPUS]   = { 0 };

extern "C" int dgb_qubit_gpu_init(int thr_id, int device_id, uint32_t throughput)
{
    if (g_init[thr_id]) return 0;
    cudaError_t err = cudaSetDevice(device_id);
    if (err != cudaSuccess) {
        fprintf(stderr, "GPU #%d: cudaSetDevice(%d) failed: %s\n",
                thr_id, device_id, cudaGetErrorString(err));
        return -1;
    }
    CUDA_SAFE_CALL(cudaMalloc(&g_d_hash[thr_id], 64 * (size_t)throughput));
    qubit_luffa512_cpu_init(thr_id, throughput);
    x11_cubehash512_cpu_init(thr_id, throughput);
    x11_shavite512_cpu_init(thr_id, throughput);
    x11_simd512_cpu_init(thr_id, throughput);
    x11_echo512_cpu_init(thr_id, throughput);
    cuda_check_cpu_init(thr_id, throughput);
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
    x11_simd512_cpu_free(thr_id);
    cuda_check_cpu_free(thr_id);
    g_init[thr_id] = 0;
}

extern "C" void dgb_qubit_gpu_set_block_80(int /*thr_id*/, const void *pdata80)
{
    qubit_luffa512_cpu_setBlock_80((void*)pdata80);
}

extern "C" void dgb_qubit_gpu_set_target(int /*thr_id*/, const void *ptarget)
{
    cuda_check_cpu_setTarget(ptarget);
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

extern "C" uint32_t dgb_qubit_gpu_scan(int thr_id, uint32_t throughput,
                                       uint32_t startNonce, uint32_t *secNonce)
{
    int order = 0;
    *secNonce = UINT32_MAX;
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
