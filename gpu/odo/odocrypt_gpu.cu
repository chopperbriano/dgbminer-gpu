// Odocrypt GPU kernel (DigiByte "odo"). Written against the DigiByte CPU
// reference in algo/odo/ (MIT).
//
// The OdoCrypt key changes every nOdoShapechangeInterval seconds of block
// ntime (10 days on mainnet, 1 day on testnet). On a key change the host
// rebuilds the tables and uploads them with dgb_odo_gpu_set_tables().
//
// Per nonce:
//   1. state = 80-byte header (canonical serialization, nonce in bytes 76..79)
//   2. OdoCrypt.Encrypt(state)  -- 84 rounds of pbox/sbox/pbox/rotate/key
//   3. Keccak-P-800, 12 rounds, over state || 0x01 || 0^19
//   4. hash = first 32 bytes; compare with the target as 8 LE words
//
// Performance notes:
//   * The S-boxes are indexed by data, so every thread of a warp reads a
//     different entry. In __constant__ memory those reads are serialized
//     (up to 32x). They are staged into __shared__ memory per block instead
//     (23,040 bytes), copied from a global-memory copy with coalesced
//     16-byte loads.
//   * Everything indexed only by round/position (pbox masks and rotations,
//     word rotations, round keys) stays in __constant__ memory: all threads
//     read the same address, which the constant cache broadcasts.
//   * The state lives in registers as 10 x uint64. No byte arrays: byte
//     arrays with computed indices spill to local memory.
//   * 64-bit rotations by a runtime amount use two funnel shifts.
//   * The core functions are __host__ __device__, so dgb_odo_hash_emul()
//     runs the exact same code on the CPU for validation (--odo-test).

#include <cuda_runtime.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "odocrypt_gpu.h"

#ifndef MAX_GPUS
#define MAX_GPUS 16
#endif

#define ODO_ROUNDS          DGB_ODO_ROUNDS
#define ODO_STATE_SIZE      DGB_ODO_STATE_SIZE
#define ODO_SUBROUNDS       DGB_ODO_PBOX_SUBROUNDS
#define ODO_ROTATION_COUNT  DGB_ODO_ROTATION_COUNT

// Shared-memory copy of sbox1 (40 x 64 bytes) followed by sbox2
// (10 x 1024 x uint16). These are the first two members of DgbOdoTables,
// so the global copy is just the first ODO_SBOX_BYTES of that struct.
#define ODO_SBOX1_BYTES     (DGB_ODO_SMALL_SBOX_COUNT * 64)
#define ODO_SBOX_BYTES      (ODO_SBOX1_BYTES + DGB_ODO_LARGE_SBOX_COUNT * 1024 * 2)
#define ODO_SBOX_UINT4      (ODO_SBOX_BYTES / 16)

static_assert(ODO_SBOX1_BYTES % 16 == 0, "sbox1 must be 16-byte aligned");
static_assert(ODO_SBOX_BYTES % 16 == 0, "sbox block must be a multiple of 16");
static_assert(offsetof(DgbOdoTables, sbox2) == ODO_SBOX1_BYTES, "table layout");

#define ODO_TPB 256

#define ODO_HD static __host__ __device__ __forceinline__

// Per-epoch uniform tables (only the pbox/rotation/roundKey parts are read
// on the device; the sboxes come from shared memory).
__constant__ static DgbOdoTables d_odo;
__constant__ static uint32_t     d_header[20];   // canonical header, LE words
__constant__ static uint32_t     d_target[8];

// Host copy used by dgb_odo_hash_emul(). Not thread-safe; test-only.
static const DgbOdoTables *g_emul_tables = NULL;

#ifdef __CUDA_ARCH__
#define ODO_U d_odo
#else
#define ODO_U (*g_emul_tables)
#endif

// ---------------------------------------------------------------------------
// Bit helpers
// ---------------------------------------------------------------------------
ODO_HD uint32_t odo_fsl(uint32_t lo, uint32_t hi, uint32_t s)
{
#ifdef __CUDA_ARCH__
    return __funnelshift_l(lo, hi, s);
#else
    s &= 31;
    return s ? (hi << s) | (lo >> (32 - s)) : hi;
#endif
}

// 64-bit rotate left by r in [0, 63] (r may be a runtime value).
ODO_HD uint64_t odo_rotl64(uint64_t x, uint32_t r)
{
    const uint32_t lo = (uint32_t)x, hi = (uint32_t)(x >> 32);
    const uint32_t a = (r & 32) ? lo : hi;
    const uint32_t b = (r & 32) ? hi : lo;
    const uint32_t nhi = odo_fsl(b, a, r);
    const uint32_t nlo = odo_fsl(a, b, r);
    return ((uint64_t)nhi << 32) | nlo;
}

ODO_HD uint32_t odo_rotl32(uint32_t x, uint32_t r)
{
    return odo_fsl(x, x, r);
}

ODO_HD uint32_t odo_swab32(uint32_t x)
{
#ifdef __CUDA_ARCH__
    return __byte_perm(x, 0, 0x0123);
#else
    return (x << 24) | ((x << 8) & 0x00ff0000u) | ((x >> 8) & 0x0000ff00u) | (x >> 24);
#endif
}

// ---------------------------------------------------------------------------
// OdoCrypt
// ---------------------------------------------------------------------------
ODO_HD void odo_apply_pbox(uint64_t s[ODO_STATE_SIZE], const int p)
{
    #pragma unroll
    for (int sub = 0; sub < ODO_SUBROUNDS; sub++) {
        // Masked swaps between word pairs (2i, 2i+1): a bitwise select.
        #pragma unroll
        for (int i = 0; i < ODO_STATE_SIZE / 2; i++) {
            const uint64_t m = ODO_U.pbox[p].mask[sub][i];
            const uint64_t a = s[2*i], b = s[2*i+1];
            s[2*i]   = (a & ~m) | (b & m);
            s[2*i+1] = (b & ~m) | (a & m);
        }
        if (sub == ODO_SUBROUNDS - 1) break;

        // Word shuffle new[3i mod 10] = old[i]: pure register renaming.
        uint64_t t[ODO_STATE_SIZE];
        #pragma unroll
        for (int i = 0; i < ODO_STATE_SIZE; i++) t[(3*i) % ODO_STATE_SIZE] = s[i];

        // Rotate the even words.
        #pragma unroll
        for (int i = 0; i < ODO_STATE_SIZE; i++) {
            s[i] = (i & 1) ? t[i]
                           : odo_rotl64(t[i], (uint32_t)ODO_U.pbox[p].rotation[sub][i/2]);
        }
    }
}

// 40 small (6-bit) and 10 large (10-bit) sboxes. Word i uses small sboxes
// 4i..4i+3 at bit offsets 0,16,32,48 and large sbox i at 6,22,38,54.
ODO_HD void odo_apply_sboxes(uint64_t s[ODO_STATE_SIZE],
                             const uint8_t *__restrict__ sb1,
                             const uint16_t *__restrict__ sb2)
{
    #pragma unroll
    for (int i = 0; i < ODO_STATE_SIZE; i++) {
        const uint32_t lo = (uint32_t)s[i];
        const uint32_t hi = (uint32_t)(s[i] >> 32);
        const uint8_t  *b1 = sb1 + (4*i) * 64;
        const uint16_t *b2 = sb2 + i * 1024;

        uint32_t nlo = (uint32_t)b1[      lo        & 63]
                     | (uint32_t)b2[(lo >>  6) & 1023] <<  6
                     | (uint32_t)b1[64 + ((lo >> 16) & 63)] << 16
                     | (uint32_t)b2[(lo >> 22)       ] << 22;
        uint32_t nhi = (uint32_t)b1[128 + ( hi        & 63)]
                     | (uint32_t)b2[(hi >>  6) & 1023] <<  6
                     | (uint32_t)b1[192 + ((hi >> 16) & 63)] << 16
                     | (uint32_t)b2[(hi >> 22)       ] << 22;
        s[i] = ((uint64_t)nhi << 32) | nlo;
    }
}

// next[i] = s[i+1] ^ XOR_j rotl(s[i], R[j])
//
// The rotation amounts are the same for every thread (per-epoch constants),
// so the loop runs j-outer: one warp-uniform branch per rotation picks
// whether the 32-bit halves swap (R[j] >= 32), and each word then needs only
// two funnel shifts. Looping i-outer with odo_rotl64 costs two extra selects
// per word and rotation (120 per round).
ODO_HD void odo_apply_rotations(uint64_t s[ODO_STATE_SIZE])
{
    uint32_t lo[ODO_STATE_SIZE], hi[ODO_STATE_SIZE];
    uint32_t nlo[ODO_STATE_SIZE], nhi[ODO_STATE_SIZE];
    #pragma unroll
    for (int i = 0; i < ODO_STATE_SIZE; i++) {
        lo[i] = (uint32_t)s[i];
        hi[i] = (uint32_t)(s[i] >> 32);
        nlo[i] = (uint32_t)s[(i + 1) % ODO_STATE_SIZE];
        nhi[i] = (uint32_t)(s[(i + 1) % ODO_STATE_SIZE] >> 32);
    }

    #pragma unroll
    for (int j = 0; j < ODO_ROTATION_COUNT; j++) {
        const uint32_t r = (uint32_t)ODO_U.rotations[j];
        if (r & 32) {
            #pragma unroll
            for (int i = 0; i < ODO_STATE_SIZE; i++) {
                nhi[i] ^= odo_fsl(hi[i], lo[i], r);
                nlo[i] ^= odo_fsl(lo[i], hi[i], r);
            }
        } else {
            #pragma unroll
            for (int i = 0; i < ODO_STATE_SIZE; i++) {
                nhi[i] ^= odo_fsl(lo[i], hi[i], r);
                nlo[i] ^= odo_fsl(hi[i], lo[i], r);
            }
        }
    }
    #pragma unroll
    for (int i = 0; i < ODO_STATE_SIZE; i++)
        s[i] = ((uint64_t)nhi[i] << 32) | nlo[i];
}

ODO_HD void odo_encrypt(uint64_t s[ODO_STATE_SIZE],
                        const uint8_t *__restrict__ sb1,
                        const uint16_t *__restrict__ sb2)
{
    // Premix
    uint64_t total = 0;
    #pragma unroll
    for (int i = 0; i < ODO_STATE_SIZE; i++) total ^= s[i];
    total ^= total >> 32;
    #pragma unroll
    for (int i = 0; i < ODO_STATE_SIZE; i++) s[i] ^= total;

    #pragma unroll 1
    for (int round = 0; round < ODO_ROUNDS; round++) {
        odo_apply_pbox(s, 0);
        odo_apply_sboxes(s, sb1, sb2);
        odo_apply_pbox(s, 1);
        odo_apply_rotations(s);
        const uint32_t rk = ODO_U.roundKey[round];
        #pragma unroll
        for (int i = 0; i < ODO_STATE_SIZE; i++) s[i] ^= (uint64_t)((rk >> i) & 1u);
    }
}

// ---------------------------------------------------------------------------
// Keccak-P-800, 12 rounds (Keccak-f[800] rounds 10..21)
// ---------------------------------------------------------------------------
ODO_HD void keccakp800_12(uint32_t A[25])
{
    const uint32_t RC[12] = {
        0x80008009u, 0x8000000au, 0x8000808bu, 0x0000008bu,
        0x00008089u, 0x00008003u, 0x00008002u, 0x00000080u,
        0x0000800au, 0x8000000au, 0x80008081u, 0x00008080u
    };
    const uint32_t RHO[25] = {
         0,  1, 30, 28, 27,  4, 12,  6, 23, 20,
         3, 10, 11, 25,  7,  9, 13, 15, 21,  8,
        18,  2, 29, 24, 14
    };

    #pragma unroll
    for (int r = 0; r < 12; r++) {
        uint32_t C[5], B[25];
        #pragma unroll
        for (int x = 0; x < 5; x++)
            C[x] = A[x] ^ A[x+5] ^ A[x+10] ^ A[x+15] ^ A[x+20];
        #pragma unroll
        for (int x = 0; x < 5; x++) {
            const uint32_t D = C[(x+4)%5] ^ odo_rotl32(C[(x+1)%5], 1);
            #pragma unroll
            for (int y = 0; y < 25; y += 5) A[x+y] ^= D;
        }
        // rho + pi
        #pragma unroll
        for (int x = 0; x < 5; x++) {
            #pragma unroll
            for (int y = 0; y < 5; y++)
                B[y + 5*((2*x + 3*y) % 5)] = odo_rotl32(A[x + 5*y], RHO[x + 5*y]);
        }
        // chi
        #pragma unroll
        for (int y = 0; y < 25; y += 5) {
            #pragma unroll
            for (int x = 0; x < 5; x++)
                A[x+y] = B[x+y] ^ (~B[(x+1)%5 + y] & B[(x+2)%5 + y]);
        }
        A[0] ^= RC[r];
    }
}

// Full odo hash of a header given as 20 canonical LE words (word 19 = nonce
// bytes). Writes the 8 LE hash words.
ODO_HD void odo_hash_words(const uint32_t hdr[20], uint32_t out[8],
                           const uint8_t *__restrict__ sb1,
                           const uint16_t *__restrict__ sb2)
{
    uint64_t s[ODO_STATE_SIZE];
    #pragma unroll
    for (int i = 0; i < ODO_STATE_SIZE; i++)
        s[i] = ((uint64_t)hdr[2*i+1] << 32) | hdr[2*i];

    odo_encrypt(s, sb1, sb2);

    uint32_t A[25];
    #pragma unroll
    for (int i = 0; i < ODO_STATE_SIZE; i++) {
        A[2*i]   = (uint32_t)s[i];
        A[2*i+1] = (uint32_t)(s[i] >> 32);
    }
    A[20] = 1;
    A[21] = A[22] = A[23] = A[24] = 0;
    keccakp800_12(A);

    #pragma unroll
    for (int i = 0; i < 8; i++) out[i] = A[i];
}

// ---------------------------------------------------------------------------
// Kernels
// ---------------------------------------------------------------------------
__device__ __forceinline__ void odo_load_sboxes(uint4 *s_tab, const uint4 *__restrict__ g_sbox)
{
    for (int i = threadIdx.x; i < ODO_SBOX_UINT4; i += blockDim.x)
        s_tab[i] = __ldg(&g_sbox[i]);
    __syncthreads();
}

#define ODO_MAX_RESULTS 8   // d_res[0] = count, d_res[1..8] = nonces

__global__ __launch_bounds__(ODO_TPB, 2)
void odo_gpu_hash_80(uint32_t threads, uint32_t startNonce,
                     const uint4 *__restrict__ g_sbox, uint32_t *__restrict__ d_res)
{
    __shared__ uint4 s_tab[ODO_SBOX_UINT4];
    odo_load_sboxes(s_tab, g_sbox);

    const uint32_t tid = blockDim.x * blockIdx.x + threadIdx.x;
    if (tid >= threads) return;
    const uint32_t nonce = startNonce + tid;

    uint32_t hdr[20];
    #pragma unroll
    for (int i = 0; i < 19; i++) hdr[i] = d_header[i];
    hdr[19] = odo_swab32(nonce);

    uint32_t h[8];
    odo_hash_words(hdr, h, (const uint8_t *)s_tab,
                   (const uint16_t *)(s_tab + ODO_SBOX1_BYTES / 16));

    if (h[7] > d_target[7]) return;
    #pragma unroll
    for (int i = 6; i >= 0; i--) {
        if (h[i] > d_target[i]) return;
        if (h[i] < d_target[i]) break;
    }
    const uint32_t slot = atomicAdd(&d_res[0], 1u);
    if (slot < ODO_MAX_RESULTS) d_res[1 + slot] = nonce;
}

__global__ void odo_gpu_hash_one_k(uint32_t nonce, const uint4 *__restrict__ g_sbox,
                                   uint32_t *__restrict__ d_out)
{
    __shared__ uint4 s_tab[ODO_SBOX_UINT4];
    odo_load_sboxes(s_tab, g_sbox);
    if (threadIdx.x != 0) return;

    uint32_t hdr[20];
    for (int i = 0; i < 19; i++) hdr[i] = d_header[i];
    hdr[19] = odo_swab32(nonce);
    uint32_t h[8];
    odo_hash_words(hdr, h, (const uint8_t *)s_tab,
                   (const uint16_t *)(s_tab + ODO_SBOX1_BYTES / 16));
    for (int i = 0; i < 8; i++) d_out[i] = h[i];
}

// ---------------------------------------------------------------------------
// Host API
// ---------------------------------------------------------------------------
static uint32_t *g_d_res[MAX_GPUS]   = { NULL };
static uint4    *g_d_sbox[MAX_GPUS]  = { NULL };
static uint32_t *g_h_res[MAX_GPUS]   = { NULL };   // pinned
static int       g_init[MAX_GPUS]    = { 0 };

static int odo_check(const char *what)
{
    cudaError_t e = cudaGetLastError();
    if (e == cudaSuccess) return 0;
    fprintf(stderr, "[odo-gpu] %s: %s\n", what, cudaGetErrorString(e));
    return -1;
}

extern "C" int dgb_odo_gpu_init(int thr_id, int device_id)
{
    if (thr_id < 0 || thr_id >= MAX_GPUS) return -1;
    if (g_init[thr_id]) return 0;
    if (cudaSetDevice(device_id) != cudaSuccess) return odo_check("cudaSetDevice");
    // Prefer shared memory over L1: each block needs ~23 KB of sbox.
    cudaFuncSetAttribute(odo_gpu_hash_80, cudaFuncAttributePreferredSharedMemoryCarveout,
                         cudaSharedmemCarveoutMaxShared);
    cudaGetLastError();  // carveout is a hint; ignore failure on old arches
    if (cudaMalloc(&g_d_res[thr_id], (1 + ODO_MAX_RESULTS) * sizeof(uint32_t)) != cudaSuccess ||
        cudaMalloc(&g_d_sbox[thr_id], ODO_SBOX_BYTES) != cudaSuccess ||
        cudaMallocHost(&g_h_res[thr_id], (1 + ODO_MAX_RESULTS) * sizeof(uint32_t)) != cudaSuccess)
        return odo_check("alloc");
    g_init[thr_id] = 1;
    return 0;
}

extern "C" void dgb_odo_gpu_free(int thr_id)
{
    if (thr_id < 0 || thr_id >= MAX_GPUS || !g_init[thr_id]) return;
    cudaDeviceSynchronize();
    cudaFree(g_d_res[thr_id]);      g_d_res[thr_id] = NULL;
    cudaFree(g_d_sbox[thr_id]);     g_d_sbox[thr_id] = NULL;
    cudaFreeHost(g_h_res[thr_id]);  g_h_res[thr_id] = NULL;
    g_init[thr_id] = 0;
}

extern "C" int dgb_odo_gpu_set_tables(int thr_id, const DgbOdoTables *t)
{
    cudaMemcpyToSymbol(d_odo, t, sizeof(*t), 0, cudaMemcpyHostToDevice);
    cudaMemcpy(g_d_sbox[thr_id], t, ODO_SBOX_BYTES, cudaMemcpyHostToDevice);
    return odo_check("set_tables");
}

extern "C" void dgb_odo_gpu_set_header(const uint32_t header[20])
{
    cudaMemcpyToSymbol(d_header, header, 80, 0, cudaMemcpyHostToDevice);
}

extern "C" void dgb_odo_gpu_set_target(const uint32_t target[8])
{
    cudaMemcpyToSymbol(d_target, target, 32, 0, cudaMemcpyHostToDevice);
}

extern "C" int dgb_odo_gpu_scan(int thr_id, uint32_t throughput, uint32_t startNonce,
                                uint32_t *nonces, int max_nonces)
{
    cudaMemsetAsync(g_d_res[thr_id], 0, sizeof(uint32_t));
    const dim3 block(ODO_TPB);
    const dim3 grid((throughput + ODO_TPB - 1) / ODO_TPB);
    odo_gpu_hash_80<<<grid, block>>>(throughput, startNonce, g_d_sbox[thr_id], g_d_res[thr_id]);
    if (odo_check("hash_80 launch")) return -1;
    if (cudaMemcpy(g_h_res[thr_id], g_d_res[thr_id], (1 + ODO_MAX_RESULTS) * sizeof(uint32_t),
                   cudaMemcpyDeviceToHost) != cudaSuccess)
        return odo_check("hash_80 result copy");

    int count = (int)g_h_res[thr_id][0];
    if (count > ODO_MAX_RESULTS) count = ODO_MAX_RESULTS;
    if (count > max_nonces) count = max_nonces;
    for (int i = 0; i < count; i++) nonces[i] = g_h_res[thr_id][1 + i];
    return count;
}

extern "C" int dgb_odo_gpu_hash_one(int thr_id, uint32_t nonce, uint32_t out[8])
{
    uint32_t *d_tmp = NULL;
    if (cudaMalloc(&d_tmp, 8 * sizeof(uint32_t)) != cudaSuccess) return odo_check("hash_one alloc");
    odo_gpu_hash_one_k<<<1, ODO_TPB>>>(nonce, g_d_sbox[thr_id], d_tmp);
    cudaMemcpy(out, d_tmp, 8 * sizeof(uint32_t), cudaMemcpyDeviceToHost);
    cudaFree(d_tmp);
    return odo_check("hash_one");
}

// Run the device hash code on the host (same source, portable intrinsics).
extern "C" void dgb_odo_hash_emul(const DgbOdoTables *t, const uint32_t header[20],
                                  uint32_t out[8])
{
    g_emul_tables = t;
    odo_hash_words(header, out, &t->sbox1[0][0], &t->sbox2[0][0]);
    g_emul_tables = NULL;
}
