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
// on the device; the sboxes come from shared memory). In the ODO_TEMPLATE
// build these are module globals with plain names, so the host can find them
// in the per-epoch module by name.
#ifdef ODO_TEMPLATE
#define ODO_CONST __constant__
#else
#define ODO_CONST __constant__ static
#endif
ODO_CONST DgbOdoTables d_odo;
ODO_CONST uint32_t     d_header[20];   // canonical header, LE words
ODO_CONST uint32_t     d_target[8];

// Host copy used by dgb_odo_hash_emul(). Not thread-safe; test-only.
static const DgbOdoTables *g_emul_tables = NULL;

#ifdef __CUDA_ARCH__
#define ODO_U d_odo
#else
#define ODO_U (*g_emul_tables)
#endif

// ---------------------------------------------------------------------------
// Per-epoch constants: pbox rotations and masks, word rotations.
//
// The generic kernel reads them from __constant__ memory, so every 64-bit
// rotation needs two selects to pick the half order (r >= 32 or not). The
// ODO_TEMPLATE build (compiled to PTX and embedded in the exe, see
// the host code further down) emits each one as a placeholder immediate instead: once an
// epoch's key is known the host writes the real values into the PTX and the
// driver compiles it, so the rotations become immediate funnel shifts and
// the selects fold away (per round: 1280 -> 1117 instructions on sm_61,
// 1229 -> 1117 on sm_86, and no spills under the 64-register cap).
//
// Placeholder ids (value = ODO_PH_BASE + id):
//   pbox rotation [p][sub][k]  p*25 + sub*5 + k                 0..49
//   word rotation [j]          50 + j                           50..55
//   pbox mask [p][sub][i]      56 + (p*30 + sub*5 + i)*2 + hi   56..175
// ---------------------------------------------------------------------------
#define ODO_PH_BASE  0xD0D00000u
#define ODO_PH_COUNT 176
static_assert(DGB_ODO_PBOX_SUBROUNDS == 6 && DGB_ODO_STATE_SIZE == 10 &&
              DGB_ODO_ROTATION_COUNT == 6, "placeholder layout");

#if defined(ODO_TEMPLATE) && defined(__CUDA_ARCH__)
// After unrolling, id is a compile-time constant and the switch folds to one
// asm statement carrying that placeholder.
#define ODO_PHC(n)  case (n): { uint32_t v; asm volatile("mov.b32 %0, %1;" : "=r"(v) : "n"(ODO_PH_BASE + (n))); return v; }
#define ODO_PHC4(n)  ODO_PHC(n) ODO_PHC((n)+1) ODO_PHC((n)+2) ODO_PHC((n)+3)
#define ODO_PHC16(n) ODO_PHC4(n) ODO_PHC4((n)+4) ODO_PHC4((n)+8) ODO_PHC4((n)+12)
static __device__ __forceinline__ uint32_t odo_ph(const unsigned id)
{
    switch (id) {
        ODO_PHC16(0)   ODO_PHC16(16)  ODO_PHC16(32)  ODO_PHC16(48)
        ODO_PHC16(64)  ODO_PHC16(80)  ODO_PHC16(96)  ODO_PHC16(112)
        ODO_PHC16(128) ODO_PHC16(144) ODO_PHC16(160)
    }
    return 0;
}
#define ODO_PROT(p,sub,k) odo_ph((p)*25 + (sub)*5 + (k))
#define ODO_ROT(j)        odo_ph(50 + (j))
#define ODO_MASK(p,sub,i) (((uint64_t)odo_ph(56 + ((p)*30 + (sub)*5 + (i))*2 + 1) << 32) \
                          | odo_ph(56 + ((p)*30 + (sub)*5 + (i))*2))
#else
#define ODO_PROT(p,sub,k) ((uint32_t)ODO_U.pbox[p].rotation[sub][k])
#define ODO_ROT(j)        ((uint32_t)ODO_U.rotations[j])
#define ODO_MASK(p,sub,i) (ODO_U.pbox[p].mask[sub][i])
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

// (a & ~m) | (b & m): take the bits of b where m is set, else those of a.
// On the GPU this is written as one lop3 (lookup 0xB8 for inputs a, m, b).
// Plain C lets ptxas split it into two LOP3s when m is an immediate (the
// per-epoch kernel: m and ~m are two different immediates, and LOP3 takes
// only one), which doubled the pbox cost there.
ODO_HD uint32_t odo_mux(uint32_t a, uint32_t b, uint32_t m)
{
#ifdef __CUDA_ARCH__
    uint32_t d;
    asm("lop3.b32 %0, %1, %2, %3, 0xB8;" : "=r"(d) : "r"(a), "r"(m), "r"(b));
    return d;
#else
    return (a & ~m) | (b & m);
#endif
}

// a * k + b on the multiply-add pipe. The odo round is limited by the
// integer ALU pipe (LOP3, SHF), while the IMAD pipe is mostly idle, so
// joining the S-box outputs (fields that do not overlap) with mad instead of
// shift+or moves that work off the busy pipe.
ODO_HD uint32_t odo_mad(uint32_t a, uint32_t k, uint32_t b)
{
#ifdef __CUDA_ARCH__
    uint32_t d;
    asm("mad.lo.u32 %0, %1, %2, %3;" : "=r"(d) : "r"(a), "r"(k), "r"(b));
    return d;
#else
    return a * k + b;
#endif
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
            const uint64_t m = ODO_MASK(p, sub, i);
            const uint32_t mlo = (uint32_t)m, mhi = (uint32_t)(m >> 32);
            const uint32_t alo = (uint32_t)s[2*i],   ahi = (uint32_t)(s[2*i] >> 32);
            const uint32_t blo = (uint32_t)s[2*i+1], bhi = (uint32_t)(s[2*i+1] >> 32);
            s[2*i]   = ((uint64_t)odo_mux(ahi, bhi, mhi) << 32) | odo_mux(alo, blo, mlo);
            s[2*i+1] = ((uint64_t)odo_mux(bhi, ahi, mhi) << 32) | odo_mux(blo, alo, mlo);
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
                           : odo_rotl64(t[i], ODO_PROT(p, sub, i/2));
        }
    }
}

// 40 small (6-bit) and 10 large (10-bit) sboxes. Word i uses small sboxes
// 4i..4i+3 at bit offsets 0,16,32,48 and large sbox i at 6,22,38,54.
//
// MH (GPU only): extract the table indices with mul.hi by 2^(32-s) (= >> s)
// instead of shifts, which moves 80 instructions a round from the busy
// integer ALU pipe to the multiply pipe. That pays on GPUs with a full-rate
// 32-bit IMAD (Volta and newer) and costs on Maxwell/Pascal, so both are
// built into the per-epoch kernel and timed (odo_gpu_hash_80 / _mh).
template <bool MH>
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

#ifdef __CUDA_ARCH__
        if (MH) {
        const uint8_t *c2 = (const uint8_t *)b2;
        #define ODO_SB2(x, k) (*(const uint16_t *)(c2 + (k)))
        const uint32_t l1 = __umulhi(lo, 1u << 27) & 0x7FEu;
        const uint32_t l2 = __umulhi(lo, 1u << 16) & 63u;
        const uint32_t l3 = odo_mad(__umulhi(lo, 1u << 10), 2u, 0u);
        const uint32_t h1 = __umulhi(hi, 1u << 27) & 0x7FEu;
        const uint32_t h2 = __umulhi(hi, 1u << 16) & 63u;
        const uint32_t h3 = odo_mad(__umulhi(hi, 1u << 10), 2u, 0u);
        uint32_t nlo = odo_mad(ODO_SB2(lo, l3), 1u << 22,
                       odo_mad(b1[64 + l2], 1u << 16,
                       odo_mad(ODO_SB2(lo, l1), 1u << 6, b1[lo & 63])));
        uint32_t nhi = odo_mad(ODO_SB2(hi, h3), 1u << 22,
                       odo_mad(b1[192 + h2], 1u << 16,
                       odo_mad(ODO_SB2(hi, h1), 1u << 6, b1[128 + (hi & 63)])));
        #undef ODO_SB2
        s[i] = ((uint64_t)nhi << 32) | nlo;
        continue;
        }
#endif
        // Fields at bits 0, 6, 16, 22 do not overlap, so + is |.
        uint32_t nlo = odo_mad(b2[(lo >> 22)], 1u << 22,
                       odo_mad(b1[64 + ((lo >> 16) & 63)], 1u << 16,
                       odo_mad(b2[(lo >>  6) & 1023], 1u << 6,
                               b1[lo & 63])));
        uint32_t nhi = odo_mad(b2[(hi >> 22)], 1u << 22,
                       odo_mad(b1[192 + ((hi >> 16) & 63)], 1u << 16,
                       odo_mad(b2[(hi >>  6) & 1023], 1u << 6,
                               b1[128 + (hi & 63)])));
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
        const uint32_t r = ODO_ROT(j);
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

template <bool MH>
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
        odo_apply_sboxes<MH>(s, sb1, sb2);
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
template <bool MH = false>
ODO_HD void odo_hash_words(const uint32_t hdr[20], uint32_t out[8],
                           const uint8_t *__restrict__ sb1,
                           const uint16_t *__restrict__ sb2)
{
    uint64_t s[ODO_STATE_SIZE];
    #pragma unroll
    for (int i = 0; i < ODO_STATE_SIZE; i++)
        s[i] = ((uint64_t)hdr[2*i+1] << 32) | hdr[2*i];

    odo_encrypt<MH>(s, sb1, sb2);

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

template <bool MH>
__device__ __forceinline__ void odo_scan_body(uint32_t threads, uint32_t startNonce,
                                              const uint4 *__restrict__ g_sbox,
                                              uint32_t *__restrict__ d_res, uint4 *s_tab)
{
    odo_load_sboxes(s_tab, g_sbox);

    const uint32_t tid = blockDim.x * blockIdx.x + threadIdx.x;
    if (tid >= threads) return;
    const uint32_t nonce = startNonce + tid;

    uint32_t hdr[20];
    #pragma unroll
    for (int i = 0; i < 19; i++) hdr[i] = d_header[i];
    hdr[19] = odo_swab32(nonce);

    uint32_t h[8];
    odo_hash_words<MH>(hdr, h, (const uint8_t *)s_tab,
                       (const uint16_t *)(s_tab + ODO_SBOX1_BYTES / 16));

    // hash <= target, most significant word first. (This used to skip the
    // "h[7] < target[7]: accept" step and went on to word 6, so at a pool
    // difficulty such as 0.01, whose target has word 6 = 0, nearly every
    // share was dropped.)
    #pragma unroll
    for (int i = 7; i >= 0; i--) {
        if (h[i] > d_target[i]) return;
        if (h[i] < d_target[i]) break;
    }
    const uint32_t slot = atomicAdd(&d_res[0], 1u);
    if (slot < ODO_MAX_RESULTS) d_res[1 + slot] = nonce;
}

template <bool MH>
__device__ __forceinline__ void odo_one_body(uint32_t nonce, const uint4 *__restrict__ g_sbox,
                                             uint32_t *__restrict__ d_out, uint4 *s_tab)
{
    odo_load_sboxes(s_tab, g_sbox);
    if (threadIdx.x != 0) return;

    uint32_t hdr[20];
    for (int i = 0; i < 19; i++) hdr[i] = d_header[i];
    hdr[19] = odo_swab32(nonce);
    uint32_t h[8];
    odo_hash_words<MH>(hdr, h, (const uint8_t *)s_tab,
                       (const uint16_t *)(s_tab + ODO_SBOX1_BYTES / 16));
    for (int i = 0; i < 8; i++) d_out[i] = h[i];
}

extern "C" __global__ __launch_bounds__(ODO_TPB, 4)
void odo_gpu_hash_80(uint32_t threads, uint32_t startNonce,
                     const uint4 *__restrict__ g_sbox, uint32_t *__restrict__ d_res)
{
    __shared__ uint4 s_tab[ODO_SBOX_UINT4];
    odo_scan_body<false>(threads, startNonce, g_sbox, d_res, s_tab);
}

extern "C" __global__ void odo_gpu_hash_one_k(uint32_t nonce, const uint4 *__restrict__ g_sbox,
                                   uint32_t *__restrict__ d_out)
{
    __shared__ uint4 s_tab[ODO_SBOX_UINT4];
    odo_one_body<false>(nonce, g_sbox, d_out, s_tab);
}

#ifdef ODO_TEMPLATE
// The multiply-pipe S-box variant, only in the per-epoch kernel (timed
// against the plain one there).
extern "C" __global__ __launch_bounds__(ODO_TPB, 4)
void odo_gpu_hash_80_mh(uint32_t threads, uint32_t startNonce,
                        const uint4 *__restrict__ g_sbox, uint32_t *__restrict__ d_res)
{
    __shared__ uint4 s_tab[ODO_SBOX_UINT4];
    odo_scan_body<true>(threads, startNonce, g_sbox, d_res, s_tab);
}

extern "C" __global__ void odo_gpu_hash_one_k_mh(uint32_t nonce, const uint4 *__restrict__ g_sbox,
                                      uint32_t *__restrict__ d_out)
{
    __shared__ uint4 s_tab[ODO_SBOX_UINT4];
    odo_one_body<true>(nonce, g_sbox, d_out, s_tab);
}
#endif

// ---------------------------------------------------------------------------
// Host API
// ---------------------------------------------------------------------------
#ifndef ODO_TEMPLATE   // the template build only needs the kernels
#include <cuda.h>
#include <string>
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

// Two result slots, so batch k+1 runs while the host reads batch k.
#define ODO_RES_WORDS (1 + ODO_MAX_RESULTS)
static uint32_t   *g_d_res[MAX_GPUS]   = { NULL };   // [2][ODO_RES_WORDS]
static uint4      *g_d_sbox[MAX_GPUS]  = { NULL };
static uint32_t   *g_h_res[MAX_GPUS]   = { NULL };   // pinned, [2][ODO_RES_WORDS]
static cudaEvent_t g_ev[MAX_GPUS][2];
static int         g_init[MAX_GPUS]    = { 0 };

static int odo_check(const char *what)
{
    cudaError_t e = cudaGetLastError();
    if (e == cudaSuccess) return 0;
    fprintf(stderr, "[odo-gpu] %s: %s\n", what, cudaGetErrorString(e));
    return -1;
}

// ---------------------------------------------------------------------------
// Per-epoch specialised kernel (see "Per-epoch constants" above).
//
// odo_ptx_template is the ODO_TEMPLATE build of this file as PTX, embedded by
// CMake. For a new key we write the epoch's rotations and masks over the
// placeholder immediates and let the driver JIT it (about a second, once per
// 10-day epoch, on a background thread an hour before the epoch starts; the
// driver also caches the result on disk). Any failure, or
// a GPU/CPU mismatch in the caller's self-check, falls back to the generic
// kernel. DGB_ODO_GENERIC=1 forces the generic kernel (for A/B runs).
// ---------------------------------------------------------------------------
extern "C" const char odo_ptx_template[];

// Driver API entry points, loaded from nvcuda.dll at run time so the exe
// still starts on machines without an NVIDIA driver (--no-gpu, --selftest).
static struct {
    CUresult (CUDAAPI *ModuleLoadDataEx)(CUmodule *, const void *, unsigned, CUjit_option *, void **);
    CUresult (CUDAAPI *ModuleUnload)(CUmodule);
    CUresult (CUDAAPI *ModuleGetFunction)(CUfunction *, CUmodule, const char *);
    CUresult (CUDAAPI *ModuleGetGlobal)(CUdeviceptr *, size_t *, CUmodule, const char *);
    CUresult (CUDAAPI *MemcpyHtoD)(CUdeviceptr, const void *, size_t);
    CUresult (CUDAAPI *LaunchKernel)(CUfunction, unsigned, unsigned, unsigned, unsigned,
                                     unsigned, unsigned, unsigned, CUstream, void **, void **);
    CUresult (CUDAAPI *FuncSetAttribute)(CUfunction, CUfunction_attribute, int);
    int state;   // 0 not tried, 1 loaded, -1 unavailable
} cu;

static int odo_cu_load(void)
{
    if (cu.state) return cu.state > 0;
    cu.state = -1;
    HMODULE h = LoadLibraryExA("nvcuda.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!h) return 0;
#define ODO_CU(field, name) \
    if (!(*(FARPROC *)&cu.field = GetProcAddress(h, name))) return 0;
    ODO_CU(ModuleLoadDataEx,  "cuModuleLoadDataEx")
    ODO_CU(ModuleUnload,      "cuModuleUnload")
    ODO_CU(ModuleGetFunction, "cuModuleGetFunction")
    ODO_CU(ModuleGetGlobal,   "cuModuleGetGlobal_v2")
    ODO_CU(MemcpyHtoD,        "cuMemcpyHtoD_v2")
    ODO_CU(LaunchKernel,      "cuLaunchKernel")
    ODO_CU(FuncSetAttribute,  "cuFuncSetAttribute")
#undef ODO_CU
    cu.state = 1;
    return 1;
}

struct OdoSpec {
    CUmodule    mod;
    CUfunction  scan[2], one[2];   // [0] plain, [1] multiply-pipe S-box (may be NULL)
    CUdeviceptr c_odo, c_header, c_target;
    int         ok;
};

// Each GPU holds two epochs: the one mining and the one before or after it.
// The next epoch is built ahead of time on a background thread
// (dgb_odo_gpu_prepare_key), so the key change at the 10-day boundary, and
// pool jobs that flip between the old and the new key around it, switch
// slots without a JIT or a new kernel race.
struct OdoSlot {
    DgbOdoTables t;          // host copy; uploaded to the generic kernel on switch
    uint32_t     key;
    int          has_key;    // t holds key's tables (spec may still be building)
    OdoSpec      spec;
};
struct OdoGpu {
    OdoSlot slot[2];
    int     active;          // slot mining, -1 before the first key
    int     kind;            // DGB_ODO_*: kept across keys
    int     device;
    HANDLE  bg;              // background build of slot bg_slot, or NULL
    int     bg_slot;
};
static OdoGpu g_odo[MAX_GPUS];

static int odo_want_generic(void)
{
    const char *e = getenv("DGB_ODO_GENERIC");
    return e && *e && *e != '0';
}

// The template PTX with every "mov.b32 %rN, <placeholder>;" immediate
// replaced by the epoch's value. Returns an empty string if the template
// does not hold exactly the placeholders we expect.
static std::string odo_spec_ptx(const DgbOdoTables *t, int *written = NULL)
{
    uint32_t v[ODO_PH_COUNT];
    for (int p = 0; p < 2; p++)
        for (int sub = 0; sub < DGB_ODO_PBOX_SUBROUNDS; sub++)
            for (int i = 0; i < DGB_ODO_STATE_SIZE / 2; i++) {
                const uint64_t m = t->pbox[p].mask[sub][i];
                v[56 + (p*30 + sub*5 + i)*2]     = (uint32_t)m;
                v[56 + (p*30 + sub*5 + i)*2 + 1] = (uint32_t)(m >> 32);
                if (sub < DGB_ODO_PBOX_SUBROUNDS - 1)
                    v[p*25 + sub*5 + i] = (uint32_t)t->pbox[p].rotation[sub][i];
            }
    for (int j = 0; j < DGB_ODO_ROTATION_COUNT; j++)
        v[50 + j] = (uint32_t)t->rotations[j];

    const char *src = odo_ptx_template;
    std::string out;
    out.reserve(strlen(src) + 4096);
    int seen[ODO_PH_COUNT] = { 0 };
    const char *key = "mov.b32 %r";
    for (;;) {
        const char *m = strstr(src, key);
        if (!m) { out.append(src); break; }
        const char *comma = strchr(m, ',');
        const char *semi  = comma ? strchr(comma, ';') : NULL;
        if (!comma || !semi) { out.append(src); break; }
        char *end = NULL;
        const long long val = strtoll(comma + 1, &end, 0);
        const uint32_t u = (uint32_t)val;
        if (end == semi && u >= ODO_PH_BASE && u < ODO_PH_BASE + ODO_PH_COUNT) {
            char num[16];
            snprintf(num, sizeof(num), " 0x%08X", v[u - ODO_PH_BASE]);
            out.append(src, comma + 1 - src);
            out.append(num);
            seen[u - ODO_PH_BASE]++;
            src = semi;
        } else {
            out.append(src, semi - src);
            src = semi;
        }
    }
    int total = 0;
    for (int i = 0; i < ODO_PH_COUNT; i++) total += seen[i];
    if (written) *written = total;
    for (int i = 0; i < ODO_PH_COUNT; i++)
        if (!seen[i]) return std::string();

    // Claim an old PTX ISA version so older drivers can JIT it too: the
    // kernel uses nothing newer (checked with ptxas back to ISA 6.0).
    const size_t vp = out.find(".version ");
    if (vp != std::string::npos) {
        const size_t eol = out.find('\n', vp);
        out.replace(vp, eol - vp, ".version 6.0");
    }
    return out;
}

static void odo_spec_unload(OdoSpec &sp)
{
    if (sp.mod) cu.ModuleUnload(sp.mod);
    memset(&sp, 0, sizeof(sp));
}

// JIT the per-epoch kernels for t into sp. Needs the GPU's context current
// on the calling thread. Returns 0, or -1 (sp left empty: generic kernel).
static int odo_spec_build(OdoSpec &sp, const DgbOdoTables *t)
{
    odo_spec_unload(sp);
    if (odo_want_generic() || !odo_cu_load()) return -1;

    const std::string ptx = odo_spec_ptx(t);
    if (ptx.empty()) {
        fprintf(stderr, "[odo-gpu] specialised kernel: template placeholders missing\n");
        return -1;
    }

    char log[4096] = "";
    CUjit_option opt[] = { CU_JIT_MAX_REGISTERS, CU_JIT_OPTIMIZATION_LEVEL,
                           CU_JIT_ERROR_LOG_BUFFER, CU_JIT_ERROR_LOG_BUFFER_SIZE_BYTES };
    void *val[] = { (void *)(uintptr_t)64,   // 4 blocks/SM; no spills at 64
                    (void *)(uintptr_t)4,
                    (void *)log, (void *)(uintptr_t)sizeof(log) };
    CUresult r = cu.ModuleLoadDataEx(&sp.mod, ptx.c_str(), 4, opt, val);
    if (r != CUDA_SUCCESS) {
        fprintf(stderr, "[odo-gpu] specialised kernel JIT failed (%d) %s\n", (int)r, log);
        sp.mod = NULL;
        return -1;
    }
    size_t sz = 0, szh = 0, szt = 0;
    if (cu.ModuleGetFunction(&sp.scan[0], sp.mod, "odo_gpu_hash_80") != CUDA_SUCCESS ||
        cu.ModuleGetFunction(&sp.one[0], sp.mod, "odo_gpu_hash_one_k") != CUDA_SUCCESS ||
        cu.ModuleGetGlobal(&sp.c_odo, &sz, sp.mod, "d_odo") != CUDA_SUCCESS ||
        cu.ModuleGetGlobal(&sp.c_header, &szh, sp.mod, "d_header") != CUDA_SUCCESS ||
        cu.ModuleGetGlobal(&sp.c_target, &szt, sp.mod, "d_target") != CUDA_SUCCESS ||
        sz != sizeof(DgbOdoTables) || szh != 80 || szt != 32 ||
        cu.MemcpyHtoD(sp.c_odo, t, sizeof(*t)) != CUDA_SUCCESS) {
        fprintf(stderr, "[odo-gpu] specialised kernel: module setup failed\n");
        odo_spec_unload(sp);
        return -1;
    }
    if (cu.ModuleGetFunction(&sp.scan[1], sp.mod, "odo_gpu_hash_80_mh") != CUDA_SUCCESS ||
        cu.ModuleGetFunction(&sp.one[1], sp.mod, "odo_gpu_hash_one_k_mh") != CUDA_SUCCESS)
        sp.scan[1] = sp.one[1] = NULL;
    for (int k = 0; k < 2; k++)
        if (sp.scan[k])
            cu.FuncSetAttribute(sp.scan[k], CU_FUNC_ATTRIBUTE_PREFERRED_SHARED_MEMORY_CARVEOUT,
                               CU_SHAREDMEM_CARVEOUT_MAX_SHARED);
    sp.ok = 1;
    return 0;
}

static DWORD WINAPI odo_bg_main(LPVOID p)
{
    OdoGpu &g = g_odo[(int)(intptr_t)p];
    OdoSlot &s = g.slot[g.bg_slot];
    // cudaSetDevice makes the device's primary context (the one the miner
    // thread uses) current here, so the module belongs to it.
    if (cudaSetDevice(g.device) == cudaSuccess) odo_spec_build(s.spec, &s.t);
    else cudaGetLastError();
    return 0;
}

static void odo_bg_join(OdoGpu &g)
{
    if (!g.bg) return;
    WaitForSingleObject(g.bg, INFINITE);
    CloseHandle(g.bg);
    g.bg = NULL;
}

static OdoSpec *odo_active_spec(int thr_id)
{
    if (thr_id < 0 || thr_id >= MAX_GPUS || g_odo[thr_id].active < 0) return NULL;
    OdoSpec *sp = &g_odo[thr_id].slot[g_odo[thr_id].active].spec;
    return sp->ok ? sp : NULL;
}

extern "C" int dgb_odo_spec_ptx_check(const DgbOdoTables *t, const char *dump_path)
{
    int written = 0;
    const std::string ptx = odo_spec_ptx(t, &written);
    if (ptx.empty()) return written ? -written : -1;
    if (dump_path && *dump_path) {
        FILE *f = fopen(dump_path, "wb");
        if (f) { fwrite(ptx.data(), 1, ptx.size(), f); fclose(f); }
    }
    return written;
}

// Loaded for this key (whether or not it is the one mining).
extern "C" int dgb_odo_gpu_spec_loaded(int thr_id)
{
    return odo_active_spec(thr_id) != NULL;
}

extern "C" int dgb_odo_gpu_specialized(int thr_id)
{
    return odo_active_spec(thr_id) && g_odo[thr_id].kind != DGB_ODO_GENERIC;
}

extern "C" int dgb_odo_gpu_kind_available(int thr_id, int kind)
{
    if (kind == DGB_ODO_GENERIC) return 1;
    const OdoSpec *sp = odo_active_spec(thr_id);
    if (!sp) return 0;
    return kind == DGB_ODO_EPOCH || (kind == DGB_ODO_EPOCH_MH && sp->scan[1]);
}

extern "C" int dgb_odo_gpu_kind(int thr_id)
{
    if (!dgb_odo_gpu_specialized(thr_id)) return DGB_ODO_GENERIC;
    return dgb_odo_gpu_kind_available(thr_id, g_odo[thr_id].kind) ? g_odo[thr_id].kind : DGB_ODO_EPOCH;
}

// Index into OdoSpec.scan/one for the mining kernel (only if specialised).
static int odo_spec_fn(int thr_id)
{
    return g_odo[thr_id].kind == DGB_ODO_EPOCH_MH && odo_active_spec(thr_id)->scan[1] ? 1 : 0;
}

// Choose the kernel that mines; all stay loaded, so the miner can time them
// against each other. A kind that is not available falls back to the plain
// per-epoch kernel (or the generic one when none is loaded).
extern "C" void dgb_odo_gpu_spec_enable(int thr_id, int kind)
{
    if (thr_id < 0 || thr_id >= MAX_GPUS) return;
    if (!dgb_odo_gpu_kind_available(thr_id, kind)) kind = DGB_ODO_EPOCH;
    g_odo[thr_id].kind = kind;
}

// Drop to the generic kernel for this key (e.g. after a failed self-check).
extern "C" void dgb_odo_gpu_use_generic(int thr_id)
{
    if (thr_id < 0 || thr_id >= MAX_GPUS || g_odo[thr_id].active < 0) return;
    odo_spec_unload(g_odo[thr_id].slot[g_odo[thr_id].active].spec);
}

// ---------------------------------------------------------------------------
extern "C" int dgb_odo_gpu_init(int thr_id, int device_id)
{
    if (thr_id < 0 || thr_id >= MAX_GPUS) return -1;
    if (g_init[thr_id]) return 0;
    if (cudaSetDevice(device_id) != cudaSuccess) return odo_check("cudaSetDevice");
    // Prefer shared memory over L1: each block needs ~23 KB of sbox.
    cudaFuncSetAttribute(odo_gpu_hash_80, cudaFuncAttributePreferredSharedMemoryCarveout,
                         cudaSharedmemCarveoutMaxShared);
    cudaGetLastError();  // carveout is a hint; ignore failure on old arches
    if (cudaMalloc(&g_d_res[thr_id], 2 * ODO_RES_WORDS * sizeof(uint32_t)) != cudaSuccess ||
        cudaMalloc(&g_d_sbox[thr_id], ODO_SBOX_BYTES) != cudaSuccess ||
        cudaMallocHost(&g_h_res[thr_id], 2 * ODO_RES_WORDS * sizeof(uint32_t)) != cudaSuccess)
        return odo_check("alloc");
    // Blocking sync: the next batch is already queued while the host waits,
    // so there is no need to spin a CPU core on it.
    for (int s = 0; s < 2; s++)
        if (cudaEventCreateWithFlags(&g_ev[thr_id][s], cudaEventDisableTiming | cudaEventBlockingSync)
                != cudaSuccess)
            return odo_check("event");
    OdoGpu &g = g_odo[thr_id];
    memset(&g, 0, sizeof(g));
    g.active = -1;
    g.kind   = DGB_ODO_EPOCH;
    g.device = device_id;
    odo_cu_load();   // here, not first on the background thread
    g_init[thr_id] = 1;
    return 0;
}

extern "C" void dgb_odo_gpu_free(int thr_id)
{
    if (thr_id < 0 || thr_id >= MAX_GPUS || !g_init[thr_id]) return;
    OdoGpu &g = g_odo[thr_id];
    odo_bg_join(g);
    cudaDeviceSynchronize();
    for (int s = 0; s < 2; s++) {
        odo_spec_unload(g.slot[s].spec);
        g.slot[s].has_key = 0;
    }
    g.active = -1;
    cudaFree(g_d_res[thr_id]);      g_d_res[thr_id] = NULL;
    cudaFree(g_d_sbox[thr_id]);     g_d_sbox[thr_id] = NULL;
    cudaFreeHost(g_h_res[thr_id]);  g_h_res[thr_id] = NULL;
    for (int s = 0; s < 2; s++)
        if (g_ev[thr_id][s]) { cudaEventDestroy(g_ev[thr_id][s]); g_ev[thr_id][s] = NULL; }
    g_init[thr_id] = 0;
}

static int odo_find_slot(const OdoGpu &g, uint32_t key)
{
    for (int s = 0; s < 2; s++)
        if (g.slot[s].has_key && g.slot[s].key == key) return s;
    return -1;
}

// Start building key's tables and per-epoch kernels in the slot that is not
// mining, on a background thread. Returns 1 if a build started, 0 if key is
// already held or being built, -1 if the GPU is not set up.
extern "C" int dgb_odo_gpu_prepare_key(int thr_id, uint32_t key)
{
    if (thr_id < 0 || thr_id >= MAX_GPUS || !g_init[thr_id]) return -1;
    OdoGpu &g = g_odo[thr_id];
    if (odo_find_slot(g, key) >= 0) return 0;
    odo_bg_join(g);   // an earlier build (long finished in practice)
    const int s = g.active < 0 ? 0 : 1 - g.active;
    OdoSlot &sl = g.slot[s];
    odo_spec_unload(sl.spec);
    dgb_odo_build_tables(&sl.t, key);
    sl.key = key;
    sl.has_key = 1;
    if (odo_want_generic() || !odo_cu_load()) return 1;
    g.bg_slot = s;
    g.bg = CreateThread(NULL, 0, odo_bg_main, (LPVOID)(intptr_t)thr_id, 0, NULL);
    if (!g.bg) odo_spec_build(sl.spec, &sl.t);
    return 1;
}

// Mine with key: switch to its slot if it is held (waiting for a background
// build of it to finish), else build it now in the other slot. Returns 1 if
// it was held (the GPU's kernel choice carries over), 0 if it was built now
// (plain per-epoch kernel until the caller picks one), -1 on a CUDA error.
extern "C" int dgb_odo_gpu_set_key(int thr_id, uint32_t key)
{
    if (thr_id < 0 || thr_id >= MAX_GPUS || !g_init[thr_id]) return -1;
    OdoGpu &g = g_odo[thr_id];
    int s = odo_find_slot(g, key);
    const int held = s >= 0;
    if (held) {
        if (g.bg && g.bg_slot == s) odo_bg_join(g);
    } else {
        odo_bg_join(g);   // its slot may be the one we are about to reuse
        s = g.active < 0 ? 0 : 1 - g.active;
        OdoSlot &sl = g.slot[s];
        odo_spec_unload(sl.spec);
        dgb_odo_build_tables(&sl.t, key);
        sl.key = key;
        sl.has_key = 1;
        odo_spec_build(sl.spec, &sl.t);   // failure just means the generic kernel
        g.kind = DGB_ODO_EPOCH;
    }
    const OdoSlot &sl = g.slot[s];
    cudaMemcpyToSymbol(d_odo, &sl.t, sizeof(sl.t), 0, cudaMemcpyHostToDevice);
    cudaMemcpy(g_d_sbox[thr_id], &sl.t, ODO_SBOX_BYTES, cudaMemcpyHostToDevice);
    if (odo_check("set_key")) return -1;
    g.active = s;
    return held;
}

extern "C" void dgb_odo_gpu_set_header(int thr_id, const uint32_t header[20])
{
    cudaMemcpyToSymbol(d_header, header, 80, 0, cudaMemcpyHostToDevice);
    if (const OdoSpec *sp = odo_active_spec(thr_id))
        cu.MemcpyHtoD(sp->c_header, header, 80);
}

extern "C" void dgb_odo_gpu_set_target(int thr_id, const uint32_t target[8])
{
    cudaMemcpyToSymbol(d_target, target, 32, 0, cudaMemcpyHostToDevice);
    if (const OdoSpec *sp = odo_active_spec(thr_id))
        cu.MemcpyHtoD(sp->c_target, target, 32);
}

// Queue one batch into result slot (0 or 1) and return without waiting.
// Returns 0, or -1 on a CUDA error.
extern "C" int dgb_odo_gpu_launch(int thr_id, int slot, uint32_t throughput, uint32_t startNonce)
{
    slot &= 1;
    uint32_t *d_res = g_d_res[thr_id] + slot * ODO_RES_WORDS;
    cudaMemsetAsync(d_res, 0, sizeof(uint32_t));
    const unsigned grid = (throughput + ODO_TPB - 1) / ODO_TPB;
    if (dgb_odo_gpu_specialized(thr_id)) {
        void *args[] = { &throughput, &startNonce, &g_d_sbox[thr_id], &d_res };
        if (cu.LaunchKernel(odo_active_spec(thr_id)->scan[odo_spec_fn(thr_id)], grid, 1, 1,
                            ODO_TPB, 1, 1, 0, 0, args, NULL) != CUDA_SUCCESS) {
            fprintf(stderr, "[odo-gpu] specialised kernel launch failed\n");
            return -1;
        }
    } else {
        odo_gpu_hash_80<<<grid, ODO_TPB>>>(throughput, startNonce, g_d_sbox[thr_id], d_res);
        if (odo_check("hash_80 launch")) return -1;
    }
    cudaMemcpyAsync(g_h_res[thr_id] + slot * ODO_RES_WORDS, d_res, ODO_RES_WORDS * sizeof(uint32_t),
                    cudaMemcpyDeviceToHost, 0);
    cudaEventRecord(g_ev[thr_id][slot], 0);
    return odo_check("hash_80 queue");
}

// Wait for the batch in slot and return its winning nonces (up to
// max_nonces), or -1 on a CUDA error.
extern "C" int dgb_odo_gpu_collect(int thr_id, int slot, uint32_t *nonces, int max_nonces)
{
    slot &= 1;
    if (cudaEventSynchronize(g_ev[thr_id][slot]) != cudaSuccess) return odo_check("hash_80 wait");
    const uint32_t *res = g_h_res[thr_id] + slot * ODO_RES_WORDS;
    int count = (int)res[0];
    if (count > ODO_MAX_RESULTS) count = ODO_MAX_RESULTS;
    if (count > max_nonces) count = max_nonces;
    for (int i = 0; i < count; i++) nonces[i] = res[1 + i];
    return count;
}

extern "C" int dgb_odo_gpu_scan(int thr_id, uint32_t throughput, uint32_t startNonce,
                                uint32_t *nonces, int max_nonces)
{
    if (dgb_odo_gpu_launch(thr_id, 0, throughput, startNonce) < 0) return -1;
    return dgb_odo_gpu_collect(thr_id, 0, nonces, max_nonces);
}

// Hash one nonce on the GPU with the kernel that is mining (specialised if
// loaded), for the per-epoch GPU-vs-CPU self-check.
extern "C" int dgb_odo_gpu_hash_one(int thr_id, uint32_t nonce, uint32_t out[8])
{
    uint32_t *d_tmp = NULL;
    if (cudaMalloc(&d_tmp, 8 * sizeof(uint32_t)) != cudaSuccess) return odo_check("hash_one alloc");
    if (dgb_odo_gpu_specialized(thr_id)) {
        void *args[] = { &nonce, &g_d_sbox[thr_id], &d_tmp };
        if (cu.LaunchKernel(odo_active_spec(thr_id)->one[odo_spec_fn(thr_id)], 1, 1, 1,
                            ODO_TPB, 1, 1, 0, 0, args, NULL) != CUDA_SUCCESS)
            memset(out, 0, 32);
    } else
        odo_gpu_hash_one_k<<<1, ODO_TPB>>>(nonce, g_d_sbox[thr_id], d_tmp);
    cudaMemcpy(out, d_tmp, 8 * sizeof(uint32_t), cudaMemcpyDeviceToHost);
    cudaFree(d_tmp);
    return odo_check("hash_one");
}

#endif // !ODO_TEMPLATE

// Run the device hash code on the host (same source, portable intrinsics).
extern "C" void dgb_odo_hash_emul(const DgbOdoTables *t, const uint32_t header[20],
                                  uint32_t out[8])
{
    g_emul_tables = t;
    odo_hash_words(header, out, &t->sbox1[0][0], &t->sbox2[0][0]);
    g_emul_tables = NULL;
}
