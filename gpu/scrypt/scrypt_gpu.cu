// scrypt GPU kernel for DigiByte (scrypt N=1024 by default, r=1, p=1;
// password = salt = 80-byte block header).
//
// Three kernels per batch:
//   1. pbkdf_in : X = PBKDF2-HMAC-SHA256(header, header, 1, 128)
//   2. romix    : X = ROMix_N(X)          (memory-bound, 128 B x N per hash)
//   3. pbkdf_out: hash = PBKDF2-HMAC-SHA256(header, X, 1, 32), target check
// Keeping ROMix in its own kernel keeps its register count low, so more
// warps are resident to hide scratchpad latency.
//
// Optimizations:
//   * SHA-256 of the header's first 64 bytes (the HMAC key hash's first
//     block) is precomputed on the host once per header.
//   * Two scratchpad layouts, checked and timed per GPU by the miner:
//     0 "thread": each hash's 128-byte blocks are contiguous and every
//       thread reads/writes its own block with 8 16-byte accesses, so one
//       warp instruction touches 32 lines and half of each 32-byte sector.
//     1 "warp": blocks are interleaved by step ([step][hash][128 B]) and a
//       warp moves its 32 blocks through shared memory, half a block (64 B)
//       per thread at a time: each instruction then moves 8 whole
//       half-blocks (4 lanes each), every sector used in full, and the
//       fill phase writes 4 KB contiguous runs. 64 B of shared memory per
//       thread, laid out so neither side has bank conflicts.
//   * Lookup gap (time/memory trade-off): only every GAP-th block is stored
//     and the others are recomputed on demand. The host picks the smallest
//     gap that lets a full SM wave of hashes fit in VRAM.
//   * The batch size comes from the occupancy API (one full resident wave).
//
// All hashing code is __host__ __device__; dgb_scrypt_hash_emul() runs it
// on the CPU for validation (--selftest).

#include <cuda_runtime.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include "scrypt_gpu.h"
#include "../sha256/sha256_core.cuh"

#ifndef MAX_GPUS
#define MAX_GPUS 16
#endif

#define SC_TPB_SHA      128
#define SC_TPB_ROMIX    128
#define SC_MAX_RESULTS  8

// ---------------------------------------------------------------------------
// Per-header precomputation
// ---------------------------------------------------------------------------
struct ScryptPre {
    uint32_t M[19];      // header words 0..18 (SHA big-endian words)
    uint32_t hmid[8];    // SHA-256 state after header bytes 0..63
    uint32_t target7;
};

__constant__ static ScryptPre c_spre;
// Host emulation only. Device passes never read it (SC_PRE is c_spre there).
#pragma nv_diag_suppress 550
static const ScryptPre *g_emul_spre = NULL;
#pragma nv_diag_default 550

#ifdef __CUDA_ARCH__
#define SC_PRE c_spre
#else
#define SC_PRE (*g_emul_spre)
#endif

// HMAC key = SHA256(header) (the header is longer than one block), then
// the ipad/opad states.
SHA_HD void sc_hmac_states(uint32_t nonce, uint32_t istate[8], uint32_t ostate[8])
{
    uint32_t key[8], W[16];
    #pragma unroll
    for (int i = 0; i < 8; i++) key[i] = SC_PRE.hmid[i];
    W[0] = SC_PRE.M[16]; W[1] = SC_PRE.M[17]; W[2] = SC_PRE.M[18]; W[3] = nonce;
    W[4] = 0x80000000u;
    #pragma unroll
    for (int i = 5; i < 15; i++) W[i] = 0;
    W[15] = 640;
    sha_transform(key, W);

    #pragma unroll
    for (int i = 0; i < 8; i++) { istate[i] = sha_iv(i); ostate[i] = sha_iv(i); }
    #pragma unroll
    for (int i = 0; i < 16; i++) W[i] = (i < 8 ? key[i] : 0) ^ 0x36363636u;
    sha_transform(istate, W);
    #pragma unroll
    for (int i = 0; i < 16; i++) W[i] = (i < 8 ? key[i] : 0) ^ 0x5c5c5c5cu;
    sha_transform(ostate, W);
}

// outer = SHA256(opad || inner digest)
SHA_HD void sc_hmac_outer(const uint32_t ostate[8], const uint32_t inner[8], uint32_t out[8])
{
    uint32_t W[16];
    #pragma unroll
    for (int i = 0; i < 8; i++) { out[i] = ostate[i]; W[i] = inner[i]; }
    W[8] = 0x80000000u;
    #pragma unroll
    for (int i = 9; i < 15; i++) W[i] = 0;
    W[15] = 768;
    sha_transform(out, W);
}

// X (32 salsa words, little-endian) = PBKDF2(header, header, 1, 128)
SHA_HD void sc_pbkdf_in(uint32_t nonce, uint32_t X[32])
{
    uint32_t istate[8], ostate[8], ia[8], W[16];
    sc_hmac_states(nonce, istate, ostate);

    // Inner hash, first block = header bytes 0..63 (same for all 4 blocks)
    #pragma unroll
    for (int i = 0; i < 8; i++) ia[i] = istate[i];
    #pragma unroll
    for (int i = 0; i < 16; i++) W[i] = SC_PRE.M[i];
    sha_transform(ia, W);

    #pragma unroll
    for (int k = 0; k < 4; k++) {
        uint32_t st[8], o[8];
        #pragma unroll
        for (int i = 0; i < 8; i++) st[i] = ia[i];
        W[0] = SC_PRE.M[16]; W[1] = SC_PRE.M[17]; W[2] = SC_PRE.M[18]; W[3] = nonce;
        W[4] = (uint32_t)(k + 1);
        W[5] = 0x80000000u;
        #pragma unroll
        for (int i = 6; i < 15; i++) W[i] = 0;
        W[15] = (64 + 80 + 4) * 8;
        sha_transform(st, W);
        sc_hmac_outer(ostate, st, o);
        #pragma unroll
        for (int i = 0; i < 8; i++) X[8*k + i] = sha_swab32(o[i]);
    }
}

// hash (8 SHA words) = PBKDF2(header, X, 1, 32)
SHA_HD void sc_pbkdf_out(uint32_t nonce, const uint32_t X[32], uint32_t hash[8])
{
    uint32_t istate[8], ostate[8], W[16];
    sc_hmac_states(nonce, istate, ostate);

    #pragma unroll
    for (int i = 0; i < 16; i++) W[i] = sha_swab32(X[i]);
    sha_transform(istate, W);
    #pragma unroll
    for (int i = 0; i < 16; i++) W[i] = sha_swab32(X[16 + i]);
    sha_transform(istate, W);
    W[0] = 1;
    W[1] = 0x80000000u;
    #pragma unroll
    for (int i = 2; i < 15; i++) W[i] = 0;
    W[15] = (64 + 128 + 4) * 8;
    sha_transform(istate, W);
    sc_hmac_outer(ostate, istate, hash);
}

// ---------------------------------------------------------------------------
// Salsa20/8 and ROMix
// ---------------------------------------------------------------------------
SHA_HD uint32_t sc_rotl(uint32_t x, uint32_t n)
{
#ifdef __CUDA_ARCH__
    return __funnelshift_l(x, x, n);
#else
    return (x << n) | (x >> (32 - n));
#endif
}

// B = Salsa20/8(B ^ C)
SHA_HD void sc_xor_salsa8(uint32_t B[16], const uint32_t C[16])
{
    uint32_t x[16];
    #pragma unroll
    for (int i = 0; i < 16; i++) x[i] = (B[i] ^= C[i]);
    #pragma unroll
    for (int r = 0; r < 4; r++) {
        x[ 4] ^= sc_rotl(x[ 0] + x[12],  7);  x[ 9] ^= sc_rotl(x[ 5] + x[ 1],  7);
        x[14] ^= sc_rotl(x[10] + x[ 6],  7);  x[ 3] ^= sc_rotl(x[15] + x[11],  7);
        x[ 8] ^= sc_rotl(x[ 4] + x[ 0],  9);  x[13] ^= sc_rotl(x[ 9] + x[ 5],  9);
        x[ 2] ^= sc_rotl(x[14] + x[10],  9);  x[ 7] ^= sc_rotl(x[ 3] + x[15],  9);
        x[12] ^= sc_rotl(x[ 8] + x[ 4], 13);  x[ 1] ^= sc_rotl(x[13] + x[ 9], 13);
        x[ 6] ^= sc_rotl(x[ 2] + x[14], 13);  x[11] ^= sc_rotl(x[ 7] + x[ 3], 13);
        x[ 0] ^= sc_rotl(x[12] + x[ 8], 18);  x[ 5] ^= sc_rotl(x[ 1] + x[13], 18);
        x[10] ^= sc_rotl(x[ 6] + x[ 2], 18);  x[15] ^= sc_rotl(x[11] + x[ 7], 18);

        x[ 1] ^= sc_rotl(x[ 0] + x[ 3],  7);  x[ 6] ^= sc_rotl(x[ 5] + x[ 4],  7);
        x[11] ^= sc_rotl(x[10] + x[ 9],  7);  x[12] ^= sc_rotl(x[15] + x[14],  7);
        x[ 2] ^= sc_rotl(x[ 1] + x[ 0],  9);  x[ 7] ^= sc_rotl(x[ 6] + x[ 5],  9);
        x[ 8] ^= sc_rotl(x[11] + x[10],  9);  x[13] ^= sc_rotl(x[12] + x[15],  9);
        x[ 3] ^= sc_rotl(x[ 2] + x[ 1], 13);  x[ 4] ^= sc_rotl(x[ 7] + x[ 6], 13);
        x[ 9] ^= sc_rotl(x[ 8] + x[11], 13);  x[14] ^= sc_rotl(x[13] + x[12], 13);
        x[ 0] ^= sc_rotl(x[ 3] + x[ 2], 18);  x[ 5] ^= sc_rotl(x[ 4] + x[ 7], 18);
        x[10] ^= sc_rotl(x[ 9] + x[ 8], 18);  x[15] ^= sc_rotl(x[14] + x[13], 18);
    }
    #pragma unroll
    for (int i = 0; i < 16; i++) B[i] += x[i];
}

// BlockMix with r = 1
SHA_HD void sc_blockmix(uint32_t X[32])
{
    sc_xor_salsa8(&X[0], &X[16]);
    sc_xor_salsa8(&X[16], &X[0]);
}

SHA_HD void sc_store(uint32_t *dst, const uint32_t X[32])
{
#ifdef __CUDA_ARCH__
    uint4 *d = (uint4 *)dst;
    #pragma unroll
    for (int q = 0; q < 8; q++) d[q] = make_uint4(X[4*q], X[4*q+1], X[4*q+2], X[4*q+3]);
#else
    for (int i = 0; i < 32; i++) dst[i] = X[i];
#endif
}

SHA_HD void sc_load(uint32_t T[32], const uint32_t *src)
{
#ifdef __CUDA_ARCH__
    const uint4 *s = (const uint4 *)src;
    #pragma unroll
    for (int q = 0; q < 8; q++) {
        const uint4 v = s[q];
        T[4*q] = v.x; T[4*q+1] = v.y; T[4*q+2] = v.z; T[4*q+3] = v.w;
    }
#else
    for (int i = 0; i < 32; i++) T[i] = src[i];
#endif
}

// V holds N/GAP blocks of 32 words for this hash.
template <int GAP>
SHA_HD void sc_romix(uint32_t X[32], uint32_t *V, uint32_t N)
{
    #pragma unroll 1
    for (uint32_t i = 0; i < N; i++) {
        if (GAP == 1 || (i % GAP) == 0) sc_store(V + (size_t)(i / GAP) * 32, X);
        sc_blockmix(X);
    }
    #pragma unroll 1
    for (uint32_t i = 0; i < N; i++) {
        const uint32_t j = X[16] & (N - 1);
        uint32_t T[32];
        sc_load(T, V + (size_t)(j / GAP) * 32);
        if (GAP > 1) {
            #pragma unroll 1
            for (uint32_t k = 0; k < j % GAP; k++) sc_blockmix(T);
        }
        #pragma unroll
        for (int w = 0; w < 32; w++) X[w] ^= T[w];
        sc_blockmix(X);
    }
}

// ---------------------------------------------------------------------------
// "warp" layout: half-block transposes through shared memory.
// Shared memory per warp: 32 rows (one per lane) of 4 uint4 slots; lane l
// keeps slot s at position s ^ sc_swz(l). Writing (8 lanes per 128-bit
// phase, same s) and reading (lanes 4h..4h+3 read row h) are then both
// conflict-free. These index helpers are shared with the host test.
// ---------------------------------------------------------------------------
SHA_HD uint32_t sc_swz(uint32_t row) { return (row >> 1) & 3; }
// Output r (0..3) of a half-block transpose, lane l: hash row and slot.
SHA_HD uint32_t sc_t_row(uint32_t r, uint32_t lane) { return r * 8 + (lane >> 2); }
SHA_HD uint32_t sc_t_slot(uint32_t lane) { return lane & 3; }

#ifdef __CUDA_ARCH__
// Store X (this lane's block) at step idx: Vw points at hash 0 of this
// warp's 32 blocks for that step (uint4 units, blocks 8 uint4 apart).
__device__ __forceinline__ void sc_store_w(uint4 *sh, uint32_t lane, const uint32_t X[32],
                                           uint4 *Vw)
{
    #pragma unroll
    for (int k = 0; k < 2; k++) {
        #pragma unroll
        for (int s = 0; s < 4; s++)
            sh[lane * 4 + (s ^ sc_swz(lane))] =
                make_uint4(X[16*k + 4*s], X[16*k + 4*s + 1], X[16*k + 4*s + 2], X[16*k + 4*s + 3]);
        __syncwarp();
        #pragma unroll
        for (int r = 0; r < 4; r++) {
            const uint32_t h = sc_t_row(r, lane), u = sc_t_slot(lane);
            Vw[h * 8 + 4 * k + u] = sh[h * 4 + (u ^ sc_swz(h))];
        }
        __syncwarp();
    }
}

// Load each lane's block number idx (per lane) into D (XOR = D ^= block).
// V0 = g_V + first hash of this warp (uint4 units); block idx of hash h is
// at V0 + (idx * stride + h) * 8.
template <bool XOR>
__device__ __forceinline__ void sc_load_w(uint4 *sh, uint32_t lane, uint32_t D[32],
                                          const uint4 *V0, uint32_t idx, uint32_t stride)
{
    // uint4 offsets fit 32 bits: init only offers this layout below 64 GB.
    uint32_t off[4];
    #pragma unroll
    for (int r = 0; r < 4; r++) {
        const uint32_t h = sc_t_row(r, lane);
        off[r] = (__shfl_sync(0xffffffffu, idx, h) * stride + h) * 8 + sc_t_slot(lane);
    }
    #pragma unroll
    for (int k = 0; k < 2; k++) {
        #pragma unroll
        for (int r = 0; r < 4; r++) {
            const uint32_t h = sc_t_row(r, lane), u = sc_t_slot(lane);
            sh[h * 4 + (u ^ sc_swz(h))] = V0[off[r] + 4 * k];
        }
        __syncwarp();
        #pragma unroll
        for (int s = 0; s < 4; s++) {
            const uint4 v = sh[lane * 4 + (s ^ sc_swz(lane))];
            uint32_t *d = &D[16*k + 4*s];
            if (XOR) { d[0] ^= v.x; d[1] ^= v.y; d[2] ^= v.z; d[3] ^= v.w; }
            else     { d[0]  = v.x; d[1]  = v.y; d[2]  = v.z; d[3]  = v.w; }
        }
        __syncwarp();
    }
}
#endif

// ---------------------------------------------------------------------------
// Kernels
// ---------------------------------------------------------------------------
__global__ __launch_bounds__(SC_TPB_SHA)
void scrypt_pbkdf_in_k(uint32_t threads, uint32_t startNonce, uint4 *__restrict__ g_X)
{
    const uint32_t tid = blockDim.x * blockIdx.x + threadIdx.x;
    if (tid >= threads) return;
    uint32_t X[32];
    sc_pbkdf_in(startNonce + tid, X);
    sc_store((uint32_t *)(g_X + (size_t)tid * 8), X);
}

// MB: blocks per SM to compile for; 6 = "thread6" (80 registers).
template <int GAP, int MB = 1>
__global__ __launch_bounds__(SC_TPB_ROMIX, MB)
void scrypt_romix_k(uint32_t threads, uint32_t N, uint4 *__restrict__ g_X, uint32_t *__restrict__ g_V)
{
    const uint32_t tid = blockDim.x * blockIdx.x + threadIdx.x;
    if (tid >= threads) return;
    uint32_t X[32];
    sc_load(X, (const uint32_t *)(g_X + (size_t)tid * 8));
    sc_romix<GAP>(X, g_V + (size_t)tid * (N / GAP) * 32, N);
    sc_store((uint32_t *)(g_X + (size_t)tid * 8), X);
}

// "warp" layout. Every lane of a warp must run the whole loop (shuffles,
// __syncwarp), so lanes past `threads` hash garbage and skip the final
// store; the grid never exceeds the allocated batch, so they stay in bounds.
// Resident blocks per SM the "warp" kernel is compiled for (register cap):
// gap 1: 72 registers (a few bytes of spill, L1-resident), the same 7
// blocks/SM as the "thread" kernel on Pascal; uncapped it takes 93-126.
// "warp6" and "thread6" build gaps 2-16 for 6 blocks/SM instead of 5 (80
// registers instead of 94-96, ~100 bytes of spill to L1 on sm_89): more
// warps to hide the scratchpad reads, if the spills cost less than that
// gains. The miner times them like the other layouts.
#define SC_W_MINB(GAP) ((GAP) == 1 ? 7 : 5)
template <int GAP, int MB = SC_W_MINB(GAP)>
__global__ __launch_bounds__(SC_TPB_ROMIX, MB)
void scrypt_romix_w(uint32_t threads, uint32_t N, uint32_t stride, uint4 *__restrict__ g_X,
                    uint4 *__restrict__ g_V)
{
#ifdef __CUDA_ARCH__
    __shared__ uint4 sh_all[SC_TPB_ROMIX * 4];
    const uint32_t tid = blockDim.x * blockIdx.x + threadIdx.x;
    const uint32_t lane = threadIdx.x & 31;
    uint4 *sh = sh_all + (threadIdx.x & ~31u) * 4;
    const uint4 *V0r = g_V + (size_t)(tid - lane) * 8;
    uint4 *V0 = g_V + (size_t)(tid - lane) * 8;
    uint32_t X[32];
    sc_load(X, (const uint32_t *)(g_X + (size_t)tid * 8));

    #pragma unroll 1
    for (uint32_t i = 0; i < N; i++) {
        if (GAP == 1 || (i % GAP) == 0)
            sc_store_w(sh, lane, X, V0 + (size_t)(i / GAP) * stride * 8);
        sc_blockmix(X);
    }
    #pragma unroll 1
    for (uint32_t i = 0; i < N; i++) {
        const uint32_t j = X[16] & (N - 1);
        if (GAP == 1) {
            sc_load_w<true>(sh, lane, X, V0r, j, stride);
        } else {
            uint32_t T[32];
            sc_load_w<false>(sh, lane, T, V0r, j / GAP, stride);
            #pragma unroll 1
            for (uint32_t k = 0; k < j % GAP; k++) sc_blockmix(T);
            #pragma unroll
            for (int w = 0; w < 32; w++) X[w] ^= T[w];
        }
        sc_blockmix(X);
    }
    if (tid < threads) sc_store((uint32_t *)(g_X + (size_t)tid * 8), X);
#endif
}

// Check path: hash word 7 (LE, as compared with the target) of every nonce.
__global__ __launch_bounds__(SC_TPB_SHA)
void scrypt_pbkdf_out_h7_k(uint32_t threads, uint32_t startNonce, const uint4 *__restrict__ g_X,
                           uint32_t *__restrict__ h7)
{
    const uint32_t tid = blockDim.x * blockIdx.x + threadIdx.x;
    if (tid >= threads) return;
    uint32_t X[32], h[8];
    sc_load(X, (const uint32_t *)(g_X + (size_t)tid * 8));
    sc_pbkdf_out(startNonce + tid, X, h);
    h7[tid] = sha_swab32(h[7]);
}

__global__ __launch_bounds__(SC_TPB_SHA)
void scrypt_pbkdf_out_k(uint32_t threads, uint32_t startNonce, const uint4 *__restrict__ g_X,
                        uint32_t *__restrict__ d_res)
{
    const uint32_t tid = blockDim.x * blockIdx.x + threadIdx.x;
    if (tid >= threads) return;
    uint32_t X[32], h[8];
    sc_load(X, (const uint32_t *)(g_X + (size_t)tid * 8));
    const uint32_t nonce = startNonce + tid;
    sc_pbkdf_out(nonce, X, h);
    if (sha_swab32(h[7]) > c_spre.target7) return;
    const uint32_t slot = atomicAdd(&d_res[0], 1u);
    if (slot < SC_MAX_RESULTS) d_res[1 + slot] = nonce;
}

// ---------------------------------------------------------------------------
// Host side
// ---------------------------------------------------------------------------
struct ScryptThr {
    int       init;
    int       layout;   // 0 "thread", 1 "warp"
    int       w_ok;     // "warp" usable (its 32-bit offsets cover the scratchpad)
    uint32_t  N, gap, batch;
    uint4    *d_X;
    uint32_t *d_V;
    uint32_t *d_res;    // [2][SC_RES_WORDS]: batch k+1 runs while the host reads k
    uint32_t *h_res;    // pinned, same shape
    cudaEvent_t ev[2];
};
#define SC_RES_WORDS (1 + SC_MAX_RESULTS)
static ScryptThr g_thr[MAX_GPUS];
// Layout the next init sizes the batch for (-1: either, smaller wave).
static int g_pref[MAX_GPUS] = { -1, -1, -1, -1, -1, -1, -1, -1,
                                -1, -1, -1, -1, -1, -1, -1, -1 };

static int sc_check(const char *what)
{
    cudaError_t e = cudaGetLastError();
    if (e == cudaSuccess) return 0;
    fprintf(stderr, "[scrypt-gpu] %s: %s\n", what, cudaGetErrorString(e));
    return -1;
}

static void sc_precompute(ScryptPre *p, const uint32_t pdata[20], const uint32_t target[8])
{
    for (int i = 0; i < 19; i++) p->M[i] = pdata[i];
    uint32_t W[16];
    for (int i = 0; i < 8; i++) p->hmid[i] = sha_iv(i);
    for (int i = 0; i < 16; i++) W[i] = pdata[i];
    sha_transform(p->hmid, W);
    p->target7 = target ? target[7] : 0;
}

static const char *const g_layout_name[DGB_SCRYPT_LAYOUTS] = { "thread", "warp", "warp6", "thread6" };

template <int GAP>
static int sc_occ(int layout)
{
    int nb = 0;
    if (layout == 2 && GAP > 1)
        cudaOccupancyMaxActiveBlocksPerMultiprocessor(&nb, scrypt_romix_w<GAP, 6>, SC_TPB_ROMIX, 0);
    else if (layout == 3 && GAP > 1)
        cudaOccupancyMaxActiveBlocksPerMultiprocessor(&nb, scrypt_romix_k<GAP, 6>, SC_TPB_ROMIX, 0);
    else if (layout == 1 || layout == 2)
        cudaOccupancyMaxActiveBlocksPerMultiprocessor(&nb, scrypt_romix_w<GAP>, SC_TPB_ROMIX, 0);
    else
        cudaOccupancyMaxActiveBlocksPerMultiprocessor(&nb, scrypt_romix_k<GAP>, SC_TPB_ROMIX, 0);
    return nb;
}

// Resident ROMix blocks per SM for layout pref, or with pref -1 the smaller
// of the two, so one batch is a full wave whichever layout is used.
static int sc_romix_blocks_per_sm(uint32_t gap, int pref)
{
    int nb = 0;
    for (int l = 0; l < DGB_SCRYPT_LAYOUTS; l++) {
        if (pref >= 0 && l != pref) continue;
        int b;
        switch (gap) {
        case 1:  b = sc_occ<1>(l); break;
        case 2:  b = sc_occ<2>(l); break;
        case 4:  b = sc_occ<4>(l); break;
        case 8:  b = sc_occ<8>(l); break;
        default: b = sc_occ<16>(l); break;
        }
        if (b > 0 && (nb == 0 || b < nb)) nb = b;
    }
    cudaGetLastError();
    return nb > 0 ? nb : 4;
}

extern "C" const char *dgb_scrypt_layout_name(int layout)
{
    return (layout >= 0 && layout < DGB_SCRYPT_LAYOUTS) ? g_layout_name[layout] : "?";
}

extern "C" int dgb_scrypt_layout_parse(const char *s)
{
    if (!s || !*s) return -1;
    for (int l = 0; l < DGB_SCRYPT_LAYOUTS; l++)
        if (!strcmp(s, g_layout_name[l])) return l;
    if (s[0] >= '0' && s[0] < '0' + DGB_SCRYPT_LAYOUTS && !s[1]) return s[0] - '0';
    return -1;
}

// Returns 0, or -1 if that layout cannot be used on this worker.
extern "C" int dgb_scrypt_gpu_set_layout(int thr_id, int layout)
{
    if (thr_id < 0 || thr_id >= MAX_GPUS || layout < 0 || layout >= DGB_SCRYPT_LAYOUTS) return -1;
    if ((layout == 1 || layout == 2) && g_thr[thr_id].init && !g_thr[thr_id].w_ok) return -1;
    if (layout >= 2 && g_thr[thr_id].init && g_thr[thr_id].gap < 2) return -1;   // same as warp/thread
    g_thr[thr_id].layout = layout;
    return 0;
}

extern "C" int dgb_scrypt_gpu_layout(int thr_id)
{
    return (thr_id >= 0 && thr_id < MAX_GPUS) ? g_thr[thr_id].layout : 0;
}

extern "C" void dgb_scrypt_gpu_prefer_layout(int thr_id, int layout)
{
    if (thr_id >= 0 && thr_id < MAX_GPUS)
        g_pref[thr_id] = (layout >= 0 && layout < DGB_SCRYPT_LAYOUTS) ? layout : -1;
}

// Smallest lookup gap the next init may use (0 or 1: the smallest that fits).
static uint32_t g_min_gap[MAX_GPUS];

extern "C" void dgb_scrypt_gpu_prefer_gap(int thr_id, uint32_t gap)
{
    if (thr_id >= 0 && thr_id < MAX_GPUS)
        g_min_gap[thr_id] = (gap == 2 || gap == 4 || gap == 8 || gap == 16) ? gap : 1;
}

extern "C" uint32_t dgb_scrypt_gpu_gap(int thr_id)
{
    return (thr_id >= 0 && thr_id < MAX_GPUS) ? g_thr[thr_id].gap : 0;
}

// Blocks per SM the worker's batch was sized for, and what layout alone
// would allow (the miner re-inits when the winner fits more).
extern "C" int dgb_scrypt_gpu_occupancy(int thr_id, int layout)
{
    if (thr_id < 0 || thr_id >= MAX_GPUS || !g_thr[thr_id].init) return 0;
    return sc_romix_blocks_per_sm(g_thr[thr_id].gap, layout);
}

extern "C" int dgb_scrypt_gpu_init(int thr_id, int device_id, uint32_t N, uint32_t max_batch,
                                   char *desc, int desc_len)
{
    if (thr_id < 0 || thr_id >= MAX_GPUS) return -1;
    ScryptThr *t = &g_thr[thr_id];
    if (t->init) return 0;
    if (N < 2 || (N & (N - 1))) return -1;
    if (cudaSetDevice(device_id) != cudaSuccess) return sc_check("cudaSetDevice");

    cudaDeviceProp prop;
    size_t free_b = 0, total_b = 0;
    if (cudaGetDeviceProperties(&prop, device_id) != cudaSuccess ||
        cudaMemGetInfo(&free_b, &total_b) != cudaSuccess)
        return sc_check("device query");
    const size_t budget = free_b / 100 * 85;

    // One full resident wave of ROMix threads; then the smallest lookup gap
    // (from the preferred one up) whose scratchpad fits. If even gap 16 does
    // not fit, shrink the batch.
    uint32_t gap = 1, batch = 0;
    for (gap = g_min_gap[thr_id] ? g_min_gap[thr_id] : 1; gap <= 16; gap <<= 1) {
        uint64_t wave = (uint64_t)prop.multiProcessorCount *
                        (uint64_t)sc_romix_blocks_per_sm(gap, g_pref[thr_id]) * SC_TPB_ROMIX;
        if (max_batch && wave > max_batch) wave = max_batch;
        const uint64_t per_hash = (uint64_t)128 * (N / gap) + 128;
        if (wave * per_hash <= budget || gap == 16) {
            batch = (uint32_t)wave;
            while (batch > SC_TPB_ROMIX && (uint64_t)batch * per_hash > budget) batch >>= 1;
            break;
        }
    }
    batch -= batch % SC_TPB_ROMIX;
    if (batch < SC_TPB_ROMIX) batch = SC_TPB_ROMIX;

    const size_t v_bytes = (size_t)batch * (N / gap) * 128;
    if (cudaMalloc(&t->d_V, v_bytes) != cudaSuccess ||
        cudaMalloc(&t->d_X, (size_t)batch * 128) != cudaSuccess ||
        cudaMalloc(&t->d_res, 2 * SC_RES_WORDS * sizeof(uint32_t)) != cudaSuccess ||
        cudaMallocHost(&t->h_res, 2 * SC_RES_WORDS * sizeof(uint32_t)) != cudaSuccess)
        return sc_check("alloc");
    for (int s = 0; s < 2; s++)
        if (cudaEventCreateWithFlags(&t->ev[s], cudaEventDisableTiming | cudaEventBlockingSync)
                != cudaSuccess)
            return sc_check("event");

    t->N = N; t->gap = gap; t->batch = batch; t->init = 1;
    t->w_ok = v_bytes / 16 < ((uint64_t)1 << 32);
    t->layout = (g_pref[thr_id] >= 0) ? g_pref[thr_id] : 1;
    if (t->layout >= 2 && gap < 2) t->layout -= 2;           // warp6 -> warp, thread6 -> thread
    if ((t->layout == 1 || t->layout == 2) && !t->w_ok) t->layout = 0;
    if (desc && desc_len > 0)
        snprintf(desc, desc_len, "batch %u, lookup-gap %u, %d blocks/SM, scratchpad %.2f GB",
                 batch, gap, sc_romix_blocks_per_sm(gap, g_pref[thr_id]), (double)v_bytes / (1024.0 * 1024.0 * 1024.0));
    return 0;
}

extern "C" uint32_t dgb_scrypt_gpu_batch(int thr_id)
{
    return (thr_id >= 0 && thr_id < MAX_GPUS) ? g_thr[thr_id].batch : 0;
}

extern "C" void dgb_scrypt_gpu_free(int thr_id)
{
    if (thr_id < 0 || thr_id >= MAX_GPUS || !g_thr[thr_id].init) return;
    ScryptThr *t = &g_thr[thr_id];
    cudaDeviceSynchronize();
    cudaFree(t->d_V); cudaFree(t->d_X); cudaFree(t->d_res); cudaFreeHost(t->h_res);
    for (int s = 0; s < 2; s++)
        if (t->ev[s]) cudaEventDestroy(t->ev[s]);
    memset(t, 0, sizeof(*t));
}

extern "C" void dgb_scrypt_gpu_set_block_80(int thr_id, const uint32_t pdata[20],
                                            const uint32_t target[8])
{
    (void)thr_id;
    ScryptPre p;
    sc_precompute(&p, pdata, target);
    cudaMemcpyToSymbol(c_spre, &p, sizeof(p), 0, cudaMemcpyHostToDevice);
}

// pbkdf_in and ROMix for throughput hashes, in the worker's layout.
static void sc_launch_in_romix(ScryptThr *t, uint32_t throughput, uint32_t startNonce)
{
    const dim3 gs((throughput + SC_TPB_SHA - 1) / SC_TPB_SHA), bs(SC_TPB_SHA);
    const dim3 gr((throughput + SC_TPB_ROMIX - 1) / SC_TPB_ROMIX), br(SC_TPB_ROMIX);
    uint4 *V4 = (uint4 *)t->d_V;
    scrypt_pbkdf_in_k<<<gs, bs>>>(throughput, startNonce, t->d_X);
    if (t->layout == 3) {
        switch (t->gap) {
        case 2:  scrypt_romix_k<2, 6><<<gr, br>>>(throughput, t->N, t->d_X, t->d_V); break;
        case 4:  scrypt_romix_k<4, 6><<<gr, br>>>(throughput, t->N, t->d_X, t->d_V); break;
        case 8:  scrypt_romix_k<8, 6><<<gr, br>>>(throughput, t->N, t->d_X, t->d_V); break;
        default: scrypt_romix_k<16, 6><<<gr, br>>>(throughput, t->N, t->d_X, t->d_V); break;
        }
        return;
    }
    if (t->layout == 2) {
        switch (t->gap) {
        case 2:  scrypt_romix_w<2, 6><<<gr, br>>>(throughput, t->N, t->batch, t->d_X, V4); break;
        case 4:  scrypt_romix_w<4, 6><<<gr, br>>>(throughput, t->N, t->batch, t->d_X, V4); break;
        case 8:  scrypt_romix_w<8, 6><<<gr, br>>>(throughput, t->N, t->batch, t->d_X, V4); break;
        default: scrypt_romix_w<16, 6><<<gr, br>>>(throughput, t->N, t->batch, t->d_X, V4); break;
        }
        return;
    }
    if (t->layout == 1) {
        switch (t->gap) {
        case 1:  scrypt_romix_w<1><<<gr, br>>>(throughput, t->N, t->batch, t->d_X, V4); break;
        case 2:  scrypt_romix_w<2><<<gr, br>>>(throughput, t->N, t->batch, t->d_X, V4); break;
        case 4:  scrypt_romix_w<4><<<gr, br>>>(throughput, t->N, t->batch, t->d_X, V4); break;
        case 8:  scrypt_romix_w<8><<<gr, br>>>(throughput, t->N, t->batch, t->d_X, V4); break;
        default: scrypt_romix_w<16><<<gr, br>>>(throughput, t->N, t->batch, t->d_X, V4); break;
        }
        return;
    }
    switch (t->gap) {
    case 1:  scrypt_romix_k<1><<<gr, br>>>(throughput, t->N, t->d_X, t->d_V); break;
    case 2:  scrypt_romix_k<2><<<gr, br>>>(throughput, t->N, t->d_X, t->d_V); break;
    case 4:  scrypt_romix_k<4><<<gr, br>>>(throughput, t->N, t->d_X, t->d_V); break;
    case 8:  scrypt_romix_k<8><<<gr, br>>>(throughput, t->N, t->d_X, t->d_V); break;
    default: scrypt_romix_k<16><<<gr, br>>>(throughput, t->N, t->d_X, t->d_V); break;
    }
}

extern "C" int dgb_scrypt_gpu_check(int thr_id, uint32_t throughput, uint32_t startNonce,
                                    uint32_t *h7_out)
{
    ScryptThr *t = &g_thr[thr_id];
    if (throughput > t->batch) throughput = t->batch;
    uint32_t *d_h7 = NULL;
    if (cudaMalloc(&d_h7, (size_t)throughput * 4) != cudaSuccess) return sc_check("check alloc");
    sc_launch_in_romix(t, throughput, startNonce);
    const dim3 gs((throughput + SC_TPB_SHA - 1) / SC_TPB_SHA), bs(SC_TPB_SHA);
    scrypt_pbkdf_out_h7_k<<<gs, bs>>>(throughput, startNonce, t->d_X, d_h7);
    int rc = sc_check("check kernels");
    if (!rc && cudaMemcpy(h7_out, d_h7, (size_t)throughput * 4, cudaMemcpyDeviceToHost) != cudaSuccess)
        rc = sc_check("check copy");
    cudaFree(d_h7);
    return rc ? -1 : (int)throughput;
}

// Queue one batch into result slot (0 or 1) and return without waiting.
// The next batch's pbkdf_in overwrites X only after this one's pbkdf_out
// (one stream), so only the results need two slots.
extern "C" int dgb_scrypt_gpu_launch(int thr_id, int slot, uint32_t throughput, uint32_t startNonce)
{
    ScryptThr *t = &g_thr[thr_id];
    if (throughput > t->batch) throughput = t->batch;
    slot &= 1;
    uint32_t *d_res = t->d_res + slot * SC_RES_WORDS;
    cudaMemsetAsync(d_res, 0, sizeof(uint32_t));
    const dim3 gs((throughput + SC_TPB_SHA - 1) / SC_TPB_SHA), bs(SC_TPB_SHA);
    sc_launch_in_romix(t, throughput, startNonce);
    scrypt_pbkdf_out_k<<<gs, bs>>>(throughput, startNonce, t->d_X, d_res);
    cudaMemcpyAsync(t->h_res + slot * SC_RES_WORDS, d_res, SC_RES_WORDS * sizeof(uint32_t),
                    cudaMemcpyDeviceToHost, 0);
    cudaEventRecord(t->ev[slot], 0);
    return sc_check("kernel launch");
}

// Wait for slot's batch; its winning nonces, or -1 on a CUDA error.
extern "C" int dgb_scrypt_gpu_collect(int thr_id, int slot, uint32_t *nonces, int max_nonces)
{
    ScryptThr *t = &g_thr[thr_id];
    slot &= 1;
    if (cudaEventSynchronize(t->ev[slot]) != cudaSuccess) return sc_check("kernel wait");
    const uint32_t *res = t->h_res + slot * SC_RES_WORDS;
    int count = (int)res[0];
    if (count > SC_MAX_RESULTS) count = SC_MAX_RESULTS;
    if (count > max_nonces) count = max_nonces;
    for (int i = 0; i < count; i++) nonces[i] = res[1 + i];
    return count;
}

extern "C" int dgb_scrypt_gpu_scan(int thr_id, uint32_t throughput, uint32_t startNonce,
                                   uint32_t *nonces, int max_nonces)
{
    if (dgb_scrypt_gpu_launch(thr_id, 0, throughput, startNonce) < 0) return -1;
    return dgb_scrypt_gpu_collect(thr_id, 0, nonces, max_nonces);
}

// Kernel hashing code run on the host. out = hash as 8 LE words.
extern "C" void dgb_scrypt_hash_emul(const uint32_t pdata[20], uint32_t N, uint32_t gap,
                                     uint32_t out[8])
{
    ScryptPre p;
    sc_precompute(&p, pdata, NULL);
    g_emul_spre = &p;
    uint32_t X[32], h[8];
    sc_pbkdf_in(pdata[19], X);
    uint32_t *V = (uint32_t *)malloc((size_t)(N / gap) * 128);
    switch (gap) {
    case 1:  sc_romix<1>(X, V, N); break;
    case 2:  sc_romix<2>(X, V, N); break;
    case 4:  sc_romix<4>(X, V, N); break;
    case 8:  sc_romix<8>(X, V, N); break;
    default: sc_romix<16>(X, V, N); break;
    }
    free(V);
    sc_pbkdf_out(pdata[19], X, h);
    g_emul_spre = NULL;
    for (int i = 0; i < 8; i++) out[i] = sha_swab32(h[i]);
}
