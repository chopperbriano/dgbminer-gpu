// sha256d GPU kernel: SHA256(SHA256(80-byte header)).
//
// Per-scan host precomputation (everything that does not depend on the
// nonce):
//   * midstate: compression of header bytes 0..63
//   * block 2 rounds 0..3: rounds 0..2 only use W0..W2 (header bytes
//     64..75), and the nonce (W3) enters round 3 only as an addend of the
//     new d and h, so round 3 runs on the host with W3 = 0 and the device
//     adds the nonce to those two words
//   * h + K + W for rounds 4..6, whose h is still nonce-independent
//   * W16 and W17, and all of W18/W19 except the nonce terms
//     (W18 = c + s0(nonce), W19 = c + nonce)
// On the device:
//   * K constants are literals, so they become instruction immediates
//   * Ch/Maj are plain C so the compiler emits one LOP3 each
//   * the second hash stops after round 60: the hash word checked against
//     the target (H7) only depends on e after round 60
//   * up to 8 candidate nonces per launch are returned; the host re-hashes
//     each one on the CPU before submitting
//
// The round code is __host__ __device__, so dgb_sha256d_hash_emul() runs the
// same code on the CPU for validation without a GPU.

#include <cuda_runtime.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "sha256d_gpu.h"

#ifndef MAX_GPUS
#define MAX_GPUS 16
#endif

#define SHA_TPB          512
#define SHA_MAX_RESULTS  8

#include "sha256_core.cuh"

// Precomputed, nonce-independent values (one header per launch).
struct Sha256dPre {
    uint32_t mid[8];    // midstate after header bytes 0..63
    uint32_t st4[8];    // block-2 state after rounds 0..3 with W3 = 0
    uint32_t hkw[3];    // h + K + W for block-2 rounds 4..6
    uint32_t w[3];      // block-2 W0..W2 (header bytes 64..75, BE)
    uint32_t w16, w17;  // block-2 W16, W17
    uint32_t w18, w19;  // W18 - s0(nonce), W19 - nonce
    uint32_t target7;   // target word 7
};

__constant__ static Sha256dPre c_pre;

// Host copy used by dgb_sha256d_hash_emul(). Not thread-safe; test-only.
static const Sha256dPre *g_emul_pre = NULL;

#ifdef __CUDA_ARCH__
#define SHA_PRE c_pre
#else
#define SHA_PRE (*g_emul_pre)
#endif

// Hash one nonce. Returns H7 of the final hash (big-endian word as SHA
// computes it); full[8] is filled with all 8 words when full != NULL
// (diagnostics only: the mining kernel needs only H7).
SHA_HD uint32_t sha256d_nonce(uint32_t nonce, uint32_t *full)
{
    uint32_t S[8], W[16];

    // Block 2 of the header. Round 3 ran on the host with W3 = 0; the
    // nonce only adds to its new d (S[0]) and h (S[4]).
    #pragma unroll
    for (int i = 0; i < 8; i++) S[i] = SHA_PRE.st4[i];
    S[0] += nonce;
    S[4] += nonce;
    sha_round_hkw(S, 4, SHA_PRE.hkw[0]);
    sha_round_hkw(S, 5, SHA_PRE.hkw[1]);
    sha_round_hkw(S, 6, SHA_PRE.hkw[2]);
    W[0] = SHA_PRE.w[0]; W[1] = SHA_PRE.w[1]; W[2] = SHA_PRE.w[2];
    W[3] = nonce;
    W[4] = 0x80000000u;
    #pragma unroll
    for (int i = 5; i < 15; i++) W[i] = 0;
    W[15] = 640;
    sha_rounds(S, W, 7, 16);
    W[0] = SHA_PRE.w16;
    W[1] = SHA_PRE.w17;
    W[2] = SHA_PRE.w18 + sha_s0(nonce);
    W[3] = SHA_PRE.w19 + nonce;
    sha_rounds(S, W, 16, 20, 20);
    sha_rounds(S, W, 20, 64);

    uint32_t H[8];
    #pragma unroll
    for (int i = 0; i < 8; i++) H[i] = SHA_PRE.mid[i] + S[i];

    // Second SHA256 over the 32-byte digest; only rounds 0..60 are needed
    // for H7 (h after round 63 is e after round 60).
    #pragma unroll
    for (int i = 0; i < 8; i++) { W[i] = H[i]; S[i] = sha_iv(i); }
    W[8] = 0x80000000u;
    #pragma unroll
    for (int i = 9; i < 15; i++) W[i] = 0;
    W[15] = 256;

    if (full) {
        sha_rounds(S, W, 0, 64);
        for (int i = 0; i < 8; i++) full[i] = sha_iv(i) + S[i];
        return full[7];
    }
    sha_rounds(S, W, 0, 61);
    return sha_iv(7) + S[(4 - 61) & 7];
}


__global__ __launch_bounds__(SHA_TPB)
void sha256d_gpu_hash_80(uint32_t threads, uint32_t startNonce, uint32_t *__restrict__ d_res)
{
    const uint32_t tid = blockDim.x * blockIdx.x + threadIdx.x;
    if (tid >= threads) return;
    const uint32_t nonce = startNonce + tid;

    // Hash word 7 as the miner sees it (LE uint32 of the digest bytes).
    const uint32_t h7 = sha_swab32(sha256d_nonce(nonce, NULL));
    if (h7 > c_pre.target7) return;

    const uint32_t slot = atomicAdd(&d_res[0], 1u);
    if (slot < SHA_MAX_RESULTS) d_res[1 + slot] = nonce;
}

// ---------------------------------------------------------------------------
// Host side
// ---------------------------------------------------------------------------
static void sha_precompute(Sha256dPre *p, const uint32_t endiandata[20], const uint32_t target[8])
{
    // SHA message words are big-endian reads of the canonical header
    // bytes; endiandata holds those bytes, so each word is swab32().
    uint32_t M[20];
    for (int i = 0; i < 20; i++) M[i] = sha_swab32(endiandata[i]);

    uint32_t S[8], W[16];
    for (int i = 0; i < 8; i++) S[i] = sha_iv(i);
    for (int i = 0; i < 16; i++) W[i] = M[i];
    sha_rounds(S, W, 0, 64);
    for (int i = 0; i < 8; i++) p->mid[i] = sha_iv(i) + S[i];

    for (int i = 0; i < 8; i++) S[i] = p->mid[i];
    W[0] = M[16]; W[1] = M[17]; W[2] = M[18]; W[3] = 0;   // nonce added on the GPU
    sha_rounds(S, W, 0, 4);
    for (int i = 0; i < 8; i++) p->st4[i] = S[i];
    // h of rounds 4, 5, 6 is S[3], S[2], S[1]: untouched by the nonce.
    p->hkw[0] = S[3] + sha_k(4) + 0x80000000u;
    p->hkw[1] = S[2] + sha_k(5);
    p->hkw[2] = S[1] + sha_k(6);
    p->w[0] = M[16]; p->w[1] = M[17]; p->w[2] = M[18];

    // W16 = s1(W14) + W9 + s0(W1) + W0 ; W17 = s1(W15) + W10 + s0(W2) + W1
    // W18 = s1(W16) + W11 + s0(W3) + W2 ; W19 = s1(W17) + W12 + s0(W4) + W3
    p->w16 = sha_s1(0) + 0 + sha_s0(M[17]) + M[16];
    p->w17 = sha_s1(640) + 0 + sha_s0(M[18]) + M[17];
    p->w18 = sha_s1(p->w16) + 0 + M[18];
    p->w19 = sha_s1(p->w17) + 0 + sha_s0(0x80000000u);
    p->target7 = target[7];
}

// Two result slots, so batch k+1 runs while the host reads batch k.
#define SHA_RES_WORDS (1 + SHA_MAX_RESULTS)
static uint32_t   *g_d_res[MAX_GPUS] = { NULL };   // [2][SHA_RES_WORDS]
static uint32_t   *g_h_res[MAX_GPUS] = { NULL };   // pinned, [2][SHA_RES_WORDS]
static cudaEvent_t g_ev[MAX_GPUS][2];
static int         g_init[MAX_GPUS]  = { 0 };

static int sha_check(const char *what)
{
    cudaError_t e = cudaGetLastError();
    if (e == cudaSuccess) return 0;
    fprintf(stderr, "[sha256d-gpu] %s: %s\n", what, cudaGetErrorString(e));
    return -1;
}

extern "C" int dgb_sha256d_gpu_init(int thr_id, int device_id)
{
    if (thr_id < 0 || thr_id >= MAX_GPUS) return -1;
    if (g_init[thr_id]) return 0;
    if (cudaSetDevice(device_id) != cudaSuccess) return sha_check("cudaSetDevice");
    if (cudaMalloc(&g_d_res[thr_id], 2 * SHA_RES_WORDS * sizeof(uint32_t)) != cudaSuccess ||
        cudaMallocHost(&g_h_res[thr_id], 2 * SHA_RES_WORDS * sizeof(uint32_t)) != cudaSuccess)
        return sha_check("alloc");
    // Blocking sync: the next batch is already queued while the host waits.
    for (int s = 0; s < 2; s++)
        if (cudaEventCreateWithFlags(&g_ev[thr_id][s], cudaEventDisableTiming | cudaEventBlockingSync)
                != cudaSuccess)
            return sha_check("event");
    g_init[thr_id] = 1;
    return 0;
}

extern "C" void dgb_sha256d_gpu_free(int thr_id)
{
    if (thr_id < 0 || thr_id >= MAX_GPUS || !g_init[thr_id]) return;
    cudaDeviceSynchronize();
    cudaFree(g_d_res[thr_id]);     g_d_res[thr_id] = NULL;
    cudaFreeHost(g_h_res[thr_id]); g_h_res[thr_id] = NULL;
    for (int s = 0; s < 2; s++)
        if (g_ev[thr_id][s]) { cudaEventDestroy(g_ev[thr_id][s]); g_ev[thr_id][s] = NULL; }
    g_init[thr_id] = 0;
}

extern "C" void dgb_sha256d_gpu_set_block_80(int thr_id, const void *endiandata,
                                             const void *ptarget)
{
    (void)thr_id;
    Sha256dPre p;
    sha_precompute(&p, (const uint32_t *)endiandata, (const uint32_t *)ptarget);
    cudaMemcpyToSymbol(c_pre, &p, sizeof(p), 0, cudaMemcpyHostToDevice);
}

// Queue one batch into result slot (0 or 1) and return without waiting.
extern "C" int dgb_sha256d_gpu_launch(int thr_id, int slot, uint32_t throughput, uint32_t startNonce)
{
    slot &= 1;
    uint32_t *d_res = g_d_res[thr_id] + slot * SHA_RES_WORDS;
    cudaMemsetAsync(d_res, 0, sizeof(uint32_t));
    const dim3 block(SHA_TPB);
    const dim3 grid((throughput + SHA_TPB - 1) / SHA_TPB);
    sha256d_gpu_hash_80<<<grid, block>>>(throughput, startNonce, d_res);
    cudaMemcpyAsync(g_h_res[thr_id] + slot * SHA_RES_WORDS, d_res, SHA_RES_WORDS * sizeof(uint32_t),
                    cudaMemcpyDeviceToHost, 0);
    cudaEventRecord(g_ev[thr_id][slot], 0);
    return sha_check("hash_80 launch");
}

// Wait for slot's batch; its winning nonces, or -1 on a CUDA error.
extern "C" int dgb_sha256d_gpu_collect(int thr_id, int slot, uint32_t *nonces, int max_nonces)
{
    slot &= 1;
    if (cudaEventSynchronize(g_ev[thr_id][slot]) != cudaSuccess) return sha_check("hash_80 wait");
    const uint32_t *res = g_h_res[thr_id] + slot * SHA_RES_WORDS;
    int count = (int)res[0];
    if (count > SHA_MAX_RESULTS) count = SHA_MAX_RESULTS;
    if (count > max_nonces) count = max_nonces;
    for (int i = 0; i < count; i++) nonces[i] = res[1 + i];
    return count;
}

extern "C" int dgb_sha256d_gpu_scan(int thr_id, uint32_t throughput, uint32_t startNonce,
                                    uint32_t *nonces, int max_nonces)
{
    if (dgb_sha256d_gpu_launch(thr_id, 0, throughput, startNonce) < 0) return -1;
    return dgb_sha256d_gpu_collect(thr_id, 0, nonces, max_nonces);
}

// Same code as the kernel, run on the host. out[8] = digest as LE words
// (the byte layout the CPU reference produces).
extern "C" void dgb_sha256d_hash_emul(const void *endiandata, uint32_t nonce, uint32_t out[8])
{
    uint32_t target[8] = { 0 };
    Sha256dPre p;
    sha_precompute(&p, (const uint32_t *)endiandata, target);
    g_emul_pre = &p;
    uint32_t full[8];
    const uint32_t h7_short = sha256d_nonce(nonce, NULL);
    sha256d_nonce(nonce, full);
    g_emul_pre = NULL;
    for (int i = 0; i < 8; i++) out[i] = sha_swab32(full[i]);
    // The early-exit path must agree with the full computation.
    if (h7_short != full[7]) out[0] ^= 0xdeadbeefu;
}
