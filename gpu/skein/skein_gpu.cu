// SKEIN512(80) + SHA256(64) GPU pipeline.
//
// Adapted from tpruvot/ccminer's skein.cu (GPLv3). The low-level Skein
// and SHA-256 kernels live in cuda_skein512.cu and cuda_skeincoin.cu —
// this file provides the second SHA-256 pass (sha2_gpu_hash_64) plus the
// dgb_skein_gpu_* C entry points our host adapter calls.
//
// The original ccminer scanhash_skeincoin() has been removed; its logic
// is reimplemented in algo/skein/skein-gpu.c against our struct work.

#include <cuda_runtime.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "ccminer_compat.h"
#include "cuda_helper.h"
#include "skein_gpu.h"

// Defined in cuda_skein512.cu — generic Skein-512 80-byte header hasher.
// No extern "C" here — these match the definitions, which use C++ linkage.
void quark_skein512_cpu_init(int thr_id, uint32_t threads);
void skein512_cpu_setBlock_80(void *pdata);
void skein512_cpu_hash_80(int thr_id, uint32_t threads,
                          uint32_t startNounce, uint32_t *d_hash, int swap);

// Defined in cuda_skeincoin.cu — SM5+ fused Skein+SHA256 path.
void skeincoin_init(int thr_id);
void skeincoin_free(int thr_id);
void skeincoin_setBlock_80(int thr_id, void *pdata);
uint32_t skeincoin_hash_sm5(int thr_id, uint32_t threads,
                            uint32_t startNounce, int swap,
                            uint64_t target64, uint32_t *secNonce);

// Defined in fast/sf_skein.cu: alexis78's fused kernel with a deeper host
// precompute (key schedule that doesn't depend on the nonce, plus part of
// round 1) and a 32-bit early exit on the last SHA-256 word.
void sf_skeincoin_setBlock_80(int thr_id, void *pdata);
void sf_skeincoin_scan(uint32_t threads, uint32_t startNonce, uint32_t *d_res, uint32_t target7);
#define SF_MAX_RESULTS 16

// cuda_check_cpu_* and cuda_check_hash come from cuda_helper.h (included
// transitively via cuda_vectors.h or directly below).

// ---------------------------------------------------------------------------
// GPU-side SHA-256 tables (used by the pre-SM5 fallback path).
// ---------------------------------------------------------------------------
static __device__ uint32_t sha256_hashTable[] = {
    0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
    0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19
};

static __device__ __constant__ uint32_t sha256_constantTable[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2
};

static __device__ __constant__ uint32_t sha256_endingTable[] = {
    0x80000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
    0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000200,
    0x80000000, 0x01400000, 0x00205000, 0x00005088, 0x22000800, 0x22550014, 0x05089742, 0xa0000020,
    0x5a880000, 0x005c9400, 0x0016d49d, 0xfa801f00, 0xd33225d0, 0x11675959, 0xf6e6bfda, 0xb30c1549,
    0x08b2b050, 0x9d7c4c27, 0x0ce2a393, 0x88e6e1ea, 0xa52b4335, 0x67a16f49, 0xd732016f, 0x4eeb2e91,
    0x5dbf55e5, 0x8eee2335, 0xe2bc5ec2, 0xa83f4394, 0x45ad78f7, 0x36f3d0cd, 0xd99c05e8, 0xb0511dc7,
    0x69bc7ac4, 0xbd11375b, 0xe3ba71e5, 0x3b209ff2, 0x18feee17, 0xe25ad9e7, 0x13375046, 0x0515089d,
    0x4f0d0f04, 0x2627484e, 0x310128d2, 0xc668b434, 0x420841cc, 0x62d311b8, 0xe59ba771, 0x85a7a484
};

#define SWAB32(x)     cuda_swab32(x)
#define R(x, n)       ((x) >> (n))
#define Ch(x, y, z)   ((x & (y ^ z)) ^ z)
#define Maj(x, y, z)  ((x & (y | z)) | (y & z))
#define S0(x)         (ROTR32(x, 2) ^ ROTR32(x, 13) ^ ROTR32(x, 22))
#define S1(x)         (ROTR32(x, 6) ^ ROTR32(x, 11) ^ ROTR32(x, 25))
#define s0(x)         (ROTR32(x, 7) ^ ROTR32(x, 18) ^ R(x, 3))
#define s1(x)         (ROTR32(x, 17) ^ ROTR32(x, 19) ^ R(x, 10))

__device__ static void skeincoin_gpu_sha256(uint32_t *message)
{
    uint32_t W1[16];
    uint32_t W2[16];
    uint32_t regs[8];
    uint32_t hash[8];

    #pragma unroll 8
    for (int k = 0; k < 8; k++) {
        hash[k] = regs[k] = sha256_hashTable[k];
    }

    #pragma unroll 16
    for (int k = 0; k < 16; k++)
        W1[k] = SWAB32(message[k]);

    #pragma unroll 16
    for (int j = 0; j < 16; j++) {
        uint32_t T1, T2;
        T1 = regs[7] + S1(regs[4]) + Ch(regs[4], regs[5], regs[6]) + sha256_constantTable[j] + W1[j];
        T2 = S0(regs[0]) + Maj(regs[0], regs[1], regs[2]);
        #pragma unroll 7
        for (int k = 6; k >= 0; k--) regs[k + 1] = regs[k];
        regs[0] = T1 + T2;
        regs[4] += T1;
    }

    #pragma unroll 2
    for (int j = 0; j < 2; j++)
        W2[j] = s1(W1[14 + j]) + W1[9 + j] + s0(W1[1 + j]) + W1[j];
    #pragma unroll 5
    for (int j = 2; j < 7; j++)
        W2[j] = s1(W2[j - 2]) + W1[9 + j] + s0(W1[1 + j]) + W1[j];
    #pragma unroll 8
    for (int j = 7; j < 15; j++)
        W2[j] = s1(W2[j - 2]) + W2[j - 7] + s0(W1[1 + j]) + W1[j];
    W2[15] = s1(W2[13]) + W2[8] + s0(W2[0]) + W1[15];

    #pragma unroll 16
    for (int j = 0; j < 16; j++) {
        uint32_t T1, T2;
        T1 = regs[7] + S1(regs[4]) + Ch(regs[4], regs[5], regs[6]) + sha256_constantTable[j + 16] + W2[j];
        T2 = S0(regs[0]) + Maj(regs[0], regs[1], regs[2]);
        #pragma unroll 7
        for (int l = 6; l >= 0; l--) regs[l + 1] = regs[l];
        regs[0] = T1 + T2;
        regs[4] += T1;
    }

    #pragma unroll 2
    for (int j = 0; j < 2; j++)
        W1[j] = s1(W2[14 + j]) + W2[9 + j] + s0(W2[1 + j]) + W2[j];
    #pragma unroll 5
    for (int j = 2; j < 7; j++)
        W1[j] = s1(W1[j - 2]) + W2[9 + j] + s0(W2[1 + j]) + W2[j];
    #pragma unroll 8
    for (int j = 7; j < 15; j++)
        W1[j] = s1(W1[j - 2]) + W1[j - 7] + s0(W2[1 + j]) + W2[j];
    W1[15] = s1(W1[13]) + W1[8] + s0(W1[0]) + W2[15];

    #pragma unroll 16
    for (int j = 0; j < 16; j++) {
        uint32_t T1, T2;
        T1 = regs[7] + S1(regs[4]) + Ch(regs[4], regs[5], regs[6]) + sha256_constantTable[j + 32] + W1[j];
        T2 = S0(regs[0]) + Maj(regs[0], regs[1], regs[2]);
        #pragma unroll 7
        for (int l = 6; l >= 0; l--) regs[l + 1] = regs[l];
        regs[0] = T1 + T2;
        regs[4] += T1;
    }

    #pragma unroll 2
    for (int j = 0; j < 2; j++)
        W2[j] = s1(W1[14 + j]) + W1[9 + j] + s0(W1[1 + j]) + W1[j];
    #pragma unroll 5
    for (int j = 2; j < 7; j++)
        W2[j] = s1(W2[j - 2]) + W1[9 + j] + s0(W1[1 + j]) + W1[j];
    #pragma unroll 8
    for (int j = 7; j < 15; j++)
        W2[j] = s1(W2[j - 2]) + W2[j - 7] + s0(W1[1 + j]) + W1[j];
    W2[15] = s1(W2[13]) + W2[8] + s0(W2[0]) + W1[15];

    #pragma unroll 16
    for (int j = 0; j < 16; j++) {
        uint32_t T1, T2;
        T1 = regs[7] + S1(regs[4]) + Ch(regs[4], regs[5], regs[6]) + sha256_constantTable[j + 48] + W2[j];
        T2 = S0(regs[0]) + Maj(regs[0], regs[1], regs[2]);
        #pragma unroll 7
        for (int l = 6; l >= 0; l--) regs[l + 1] = regs[l];
        regs[0] = T1 + T2;
        regs[4] += T1;
    }

    #pragma unroll 8
    for (int k = 0; k < 8; k++)
        hash[k] += regs[k];

    #pragma unroll 8
    for (int k = 0; k < 8; k++)
        regs[k] = hash[k];

    #pragma unroll 64
    for (int j = 0; j < 64; j++) {
        uint32_t T1, T2;
        T1 = regs[7] + S1(regs[4]) + Ch(regs[4], regs[5], regs[6]) + sha256_constantTable[j] + sha256_endingTable[j];
        T2 = S0(regs[0]) + Maj(regs[0], regs[1], regs[2]);
        #pragma unroll 7
        for (int k = 6; k >= 0; k--) regs[k + 1] = regs[k];
        regs[0] = T1 + T2;
        regs[4] += T1;
    }

    #pragma unroll 8
    for (int k = 0; k < 8; k++)
        hash[k] += regs[k];

    #pragma unroll 8
    for (int k = 0; k < 8; k++)
        message[k] = SWAB32(hash[k]);
}

__global__ static void sha2_gpu_hash_64(uint32_t threads, uint32_t startNounce, uint32_t *hashBuffer)
{
    uint32_t thread = (blockDim.x * blockIdx.x + threadIdx.x);
    if (thread < threads) {
        uint32_t *hash = &hashBuffer[thread << 4];
        skeincoin_gpu_sha256(hash);
    }
}

__host__ static void sha2_cpu_hash_64(int thr_id, uint32_t threads,
                                      uint32_t startNounce, uint32_t *d_outputHashes)
{
    uint32_t threadsperblock = 128;
    dim3 block(threadsperblock);
    dim3 grid((threads + threadsperblock - 1) / threadsperblock);
    sha2_gpu_hash_64<<<grid, block>>>(threads, startNounce, d_outputHashes);
    MyStreamSynchronize(NULL, 0, thr_id);
}

// ---------------------------------------------------------------------------
// Public C API consumed by algo/skein/skein-gpu.c
// ---------------------------------------------------------------------------

static uint32_t *g_d_hash[MAX_GPUS] = { NULL };
static int       g_init[MAX_GPUS]   = { 0 };
static int       g_sm5[MAX_GPUS]    = { 0 };

static int       g_fast[MAX_GPUS]  = { 0 };     // 1 = alexis78 kernel
static uint32_t *g_d_sres[MAX_GPUS] = { NULL };  // fast path: 2 slots of count + nonces
static uint32_t *g_h_sres[MAX_GPUS] = { NULL };  // pinned, same layout
static cudaEvent_t g_sev[MAX_GPUS][2];           // slot's results are on the host
static uint32_t  g_sfound[MAX_GPUS][2][2];       // other paths: results kept here

// DGB_SKEIN_LEGACY=1 selects the tpruvot kernel (for A/B benchmarks).
static int skein_want_legacy(void)
{
    const char *e = getenv("DGB_SKEIN_LEGACY");
    return e && *e && *e != '0';
}

extern "C" int dgb_skein_gpu_init(int thr_id, int device_id, uint32_t throughput)
{
    if (g_init[thr_id]) return 0;

    cudaError_t err = cudaSetDevice(device_id);
    if (err != cudaSuccess) {
        fprintf(stderr, "GPU #%d: cudaSetDevice(%d) failed: %s\n",
                thr_id, device_id, cudaGetErrorString(err));
        return -1;
    }

    // Dispatch to SM5+ fast path if supported, otherwise the generic
    // Skein + separate SHA kernel + target-check path.
    int dev_id = device_map[thr_id];
    g_sm5[thr_id] = (device_sm[dev_id] >= 500) ? 1 : 0;

    g_fast[thr_id] = g_sm5[thr_id] && !skein_want_legacy();

    if (g_fast[thr_id]) {
        CUDA_SAFE_CALL(cudaMalloc(&g_d_sres[thr_id], 2 * SF_MAX_RESULTS * sizeof(uint32_t)));
        CUDA_SAFE_CALL(cudaMallocHost(&g_h_sres[thr_id], 2 * SF_MAX_RESULTS * sizeof(uint32_t)));
        for (int s = 0; s < 2; s++)
            CUDA_SAFE_CALL(cudaEventCreateWithFlags(&g_sev[thr_id][s], cudaEventDisableTiming));
    } else if (g_sm5[thr_id]) {
        skeincoin_init(thr_id);
    } else {
        CUDA_SAFE_CALL(cudaMalloc(&g_d_hash[thr_id], 64 * (size_t)throughput));
        quark_skein512_cpu_init(thr_id, throughput);
        cuda_check_cpu_init(thr_id, throughput);
        CUDA_SAFE_CALL(cudaDeviceSynchronize());
    }

    if (cudaGetLastError() != cudaSuccess) return -1;
    g_init[thr_id] = 1;
    return 0;
}

extern "C" void dgb_skein_gpu_free(int thr_id)
{
    if (!g_init[thr_id]) return;
    cudaDeviceSynchronize();
    if (g_fast[thr_id]) {
        cudaFree(g_d_sres[thr_id]);     g_d_sres[thr_id] = NULL;
        cudaFreeHost(g_h_sres[thr_id]); g_h_sres[thr_id] = NULL;
        for (int s = 0; s < 2; s++) cudaEventDestroy(g_sev[thr_id][s]);
    } else if (g_sm5[thr_id]) {
        skeincoin_free(thr_id);
    } else {
        if (g_d_hash[thr_id]) cudaFree(g_d_hash[thr_id]);
        g_d_hash[thr_id] = NULL;
        cuda_check_cpu_free(thr_id);
    }
    g_init[thr_id] = 0;
    cudaDeviceSynchronize();
}

extern "C" void dgb_skein_gpu_set_block_80(int thr_id, const void *pdata80)
{
    if (g_fast[thr_id]) {
        sf_skeincoin_setBlock_80(thr_id, (void*)pdata80);
    } else if (g_sm5[thr_id]) {
        skeincoin_setBlock_80(thr_id, (void*)pdata80);
    } else {
        skein512_cpu_setBlock_80((void*)pdata80);
    }
}

extern "C" void dgb_skein_gpu_set_target(int thr_id, const void *ptarget)
{
    if (!g_sm5[thr_id]) {
        cuda_check_cpu_setTarget(ptarget);
    }
    // SM5+ path reads target64 directly from the scan() call.
}

// Run one scan of `throughput` nonces starting at `startNonce`.
// Returns the winning nonce, or 0xFFFFFFFF if no match; *secNonce gets a
// second winner (0xFFFFFFFF if none). target64 is only used by the SM5+
// fused path.
extern "C" uint32_t dgb_skein_gpu_scan(int thr_id, uint32_t throughput,
                                       uint32_t startNonce, uint64_t target64,
                                       uint32_t *secNonce)
{
    *secNonce = UINT32_MAX;
    if (g_fast[thr_id]) {
        uint32_t hits[DGB_SKEIN_MAX_HITS];
        dgb_skein_gpu_launch(thr_id, 0, throughput, startNonce, target64);
        const int n = dgb_skein_gpu_collect(thr_id, 0, hits);
        if (n == 0) return UINT32_MAX;
        if (n >= 2) *secNonce = hits[1];
        return hits[0];
    }
    if (g_sm5[thr_id]) {
        return skeincoin_hash_sm5(thr_id, throughput, startNonce, 1,
                                  target64, secNonce);
    } else {
        skein512_cpu_hash_80(thr_id, throughput, startNonce,
                             g_d_hash[thr_id], 1);
        sha2_cpu_hash_64(thr_id, throughput, startNonce, g_d_hash[thr_id]);
        return cuda_check_hash(thr_id, throughput, startNonce,
                               g_d_hash[thr_id]);
    }
}

extern "C" void dgb_skein_gpu_launch(int thr_id, int slot, uint32_t throughput,
                                     uint32_t startNonce, uint64_t target64)
{
    slot &= 1;
    if (!g_fast[thr_id]) {
        // The other paths sync internally: run the batch now.
        uint32_t sec;
        g_sfound[thr_id][slot][0] = dgb_skein_gpu_scan(thr_id, throughput, startNonce, target64, &sec);
        g_sfound[thr_id][slot][1] = sec;
        return;
    }
    uint32_t *d_res = g_d_sres[thr_id] + slot * SF_MAX_RESULTS;
    cudaMemsetAsync(d_res, 0, sizeof(uint32_t));
    sf_skeincoin_scan(throughput, startNonce, d_res, (uint32_t)(target64 >> 32));
    cudaMemcpyAsync(g_h_sres[thr_id] + slot * SF_MAX_RESULTS, d_res,
                    SF_MAX_RESULTS * sizeof(uint32_t), cudaMemcpyDeviceToHost, 0);
    cudaEventRecord(g_sev[thr_id][slot], 0);
}

extern "C" int dgb_skein_gpu_collect(int thr_id, int slot, uint32_t *out)
{
    slot &= 1;
    int n = 0;
    if (!g_fast[thr_id]) {
        const uint32_t *f = g_sfound[thr_id][slot];
        if (f[0] != UINT32_MAX) out[n++] = f[0];
        if (f[1] != UINT32_MAX && f[1] != f[0]) out[n++] = f[1];
        return n;
    }
    if (cudaEventSynchronize(g_sev[thr_id][slot]) != cudaSuccess)
        return 0;                           // caller checks dgb_gpu_check_error()
    // res[0] counts hits on word 7 alone (it can exceed the slots); the
    // caller re-checks each on the CPU.
    const uint32_t *res = g_h_sres[thr_id] + slot * SF_MAX_RESULTS;
    n = res[0] < (uint32_t)DGB_SKEIN_MAX_HITS ? (int)res[0] : DGB_SKEIN_MAX_HITS;
    for (int i = 0; i < n; i++) out[i] = res[1 + i];
    return n;
}
