// sha256d GPU entry — thin wrapper around ccminer's cuda_sha256d.cu
// kernels, exposing a clean C API for algo/sha/sha256d-gpu.c.

#include <cuda_runtime.h>
#include <stdint.h>
#include <stdio.h>

#include "ccminer_compat.h"
#include "cuda_helper.h"

// Defined in cuda_sha256d.cu.
void sha256d_init(int thr_id);
void sha256d_free(int thr_id);
void sha256d_setBlock_80(uint32_t *pdata, uint32_t *ptarget);
void sha256d_hash_80(int thr_id, uint32_t threads, uint32_t startNonce,
                     uint32_t *resNonces);

static int g_init[MAX_GPUS] = { 0 };

extern "C" int dgb_sha256d_gpu_init(int thr_id, int device_id)
{
    if (g_init[thr_id]) return 0;
    cudaError_t err = cudaSetDevice(device_id);
    if (err != cudaSuccess) {
        fprintf(stderr, "GPU #%d: cudaSetDevice(%d) failed: %s\n",
                thr_id, device_id, cudaGetErrorString(err));
        return -1;
    }
    sha256d_init(thr_id);
    g_init[thr_id] = 1;
    return 0;
}

extern "C" void dgb_sha256d_gpu_free(int thr_id)
{
    if (!g_init[thr_id]) return;
    cudaDeviceSynchronize();
    sha256d_free(thr_id);
    g_init[thr_id] = 0;
}

extern "C" void dgb_sha256d_gpu_set_block_80(int /*thr_id*/, const void *pdata80,
                                             const void *ptarget)
{
    sha256d_setBlock_80((uint32_t*)pdata80, (uint32_t*)ptarget);
}

// Returns the pair of winning nonces (0xFFFFFFFF if none).
extern "C" void dgb_sha256d_gpu_scan(int thr_id, uint32_t throughput,
                                     uint32_t startNonce, uint32_t *resNonces)
{
    sha256d_hash_80(thr_id, throughput, startNonce, resNonces);
}
