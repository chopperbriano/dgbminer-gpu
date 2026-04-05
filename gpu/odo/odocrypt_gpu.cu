// Odocrypt GPU kernel. Written from scratch against the DigiByte CPU
// reference in algo/odo/ (MIT). The encryption key mutates every 24 h
// (OdoShapechangeInterval = 86400 s), derived from the block ntime.
// When the key changes, host code rebuilds the tables (sboxes, pboxes,
// rotations, round keys) and uploads them to __constant__ memory.
//
// Per-nonce work on the GPU:
//   1. Build 100-byte "cipher" buffer: 80-byte header + 0x01 pad + zeros
//   2. OdoCrypt.Encrypt() on first 80 bytes (in place)
//   3. KeccakP800_Permute_12rounds() on the 100-byte cipher
//   4. Check cipher[28..32] against target; report winning nonces

#include <cuda_runtime.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "ccminer_compat.h"
#include "cuda_helper.h"

// ---------------------------------------------------------------------------
// Odo constants (must match odocrypt.h)
// ---------------------------------------------------------------------------
#define ODO_DIGEST_SIZE         80
#define ODO_ROUNDS              84
#define ODO_STATE_SIZE          10   // 80 bytes / 8
#define ODO_SMALL_SBOX_WIDTH    6
#define ODO_LARGE_SBOX_WIDTH    10
#define ODO_SMALL_SBOX_COUNT    40   // 640 / 16
#define ODO_LARGE_SBOX_COUNT    10
#define ODO_PBOX_SUBROUNDS      6
#define ODO_PBOX_M              3
#define ODO_ROTATION_COUNT      6

// Layout for per-epoch tables uploaded from host.
struct OdoGpuTables {
    uint8_t  sbox1[ODO_SMALL_SBOX_COUNT][64];
    uint16_t sbox2[ODO_LARGE_SBOX_COUNT][1024];
    struct {
        uint64_t mask[ODO_PBOX_SUBROUNDS][ODO_STATE_SIZE/2];
        int      rotation[ODO_PBOX_SUBROUNDS-1][ODO_STATE_SIZE/2];
    } pbox[2];
    int      rotations[ODO_ROTATION_COUNT];
    uint16_t roundKey[ODO_ROUNDS];
};

// Device-side table. sizeof(OdoGpuTables) is ~23.9 KB, fits in the
// 64 KB __constant__ budget.
__constant__ static OdoGpuTables d_odo;
__constant__ static uint32_t     d_header[20];      // 80-byte header in BE words
__constant__ static uint32_t     d_target[8];       // mining target (LE words)

// ---------------------------------------------------------------------------
// Keccak-P-800 round constants and rho offsets. Standard values.
// Round constants are stored for indices 10..21 (the 12 rounds actually
// used by KeccakP800_Permute_12rounds).
// ---------------------------------------------------------------------------
// Round constants are the lower 32 bits of the standard Keccak-f[1600]
// RCs at indices 10..21 (what KeccakP800_Permute_12rounds runs).
__constant__ static uint32_t d_keccakRC[12] = {
    0x80008009u, 0x8000000au, 0x8000808bu, 0x0000008bu,
    0x00008089u, 0x00008003u, 0x00008002u, 0x00000080u,
    0x0000800au, 0x8000000au, 0x80008081u, 0x00008080u
};

// Rho offsets for KeccakP-800, indexed as (x + 5*y).
__constant__ static uint32_t d_keccakRho[25] = {
     0,  1, 30, 28, 27,  4, 12,  6, 23, 20,
     3, 10, 11, 25,  7,  9, 13, 15, 21,  8,
    18,  2, 29, 24, 14
};

// ---------------------------------------------------------------------------
// Device helpers
// ---------------------------------------------------------------------------
__device__ __forceinline__ uint64_t rotl64(uint64_t x, int r)
{
    return r == 0 ? x : ((x << r) | (x >> (64 - r)));
}

__device__ __forceinline__ uint32_t rotl32(uint32_t x, int r)
{
    return r == 0 ? x : ((x << r) | (x >> (32 - r)));
}

// ---------------------------------------------------------------------------
// OdoCrypt device functions
// ---------------------------------------------------------------------------
__device__ static void odo_unpack(uint64_t state[ODO_STATE_SIZE], const uint8_t *bytes)
{
    #pragma unroll
    for (int i = 0; i < ODO_STATE_SIZE; i++) {
        uint64_t v = 0;
        #pragma unroll
        for (int j = 0; j < 8; j++)
            v |= (uint64_t)bytes[8*i + j] << (8*j);
        state[i] = v;
    }
}

__device__ static void odo_pack(const uint64_t state[ODO_STATE_SIZE], uint8_t *bytes)
{
    #pragma unroll
    for (int i = 0; i < ODO_STATE_SIZE; i++) {
        #pragma unroll
        for (int j = 0; j < 8; j++)
            bytes[8*i + j] = (uint8_t)((state[i] >> (8*j)) & 0xff);
    }
}

__device__ static void odo_premix(uint64_t state[ODO_STATE_SIZE])
{
    uint64_t total = 0;
    #pragma unroll
    for (int i = 0; i < ODO_STATE_SIZE; i++) total ^= state[i];
    total ^= total >> 32;
    #pragma unroll
    for (int i = 0; i < ODO_STATE_SIZE; i++) state[i] ^= total;
}

__device__ static void odo_apply_sboxes(uint64_t state[ODO_STATE_SIZE])
{
    const uint64_t MASK1 = (1u << ODO_SMALL_SBOX_WIDTH) - 1;
    const uint64_t MASK2 = (1u << ODO_LARGE_SBOX_WIDTH) - 1;
    int smallIdx = 0;
    #pragma unroll
    for (int i = 0; i < ODO_STATE_SIZE; i++) {
        uint64_t next = 0;
        int pos = 0;
        // STATE_SIZE iterations of (small + large) -> 4 pairs per word.
        #pragma unroll
        for (int j = 0; j < ODO_SMALL_SBOX_COUNT / ODO_STATE_SIZE; j++) {
            next |= (uint64_t)d_odo.sbox1[smallIdx][(state[i] >> pos) & MASK1] << pos;
            pos += ODO_SMALL_SBOX_WIDTH;
            next |= (uint64_t)d_odo.sbox2[i][(state[i] >> pos) & MASK2] << pos;
            pos += ODO_LARGE_SBOX_WIDTH;
            smallIdx++;
        }
        state[i] = next;
    }
}

__device__ static void odo_masked_swaps(uint64_t state[ODO_STATE_SIZE], int pboxIdx, int sub)
{
    #pragma unroll
    for (int i = 0; i < ODO_STATE_SIZE/2; i++) {
        uint64_t a = state[2*i];
        uint64_t b = state[2*i+1];
        uint64_t m = pboxIdx == 0 ? d_odo.pbox[0].mask[sub][i] : d_odo.pbox[1].mask[sub][i];
        uint64_t swp = m & (a ^ b);
        state[2*i]   = a ^ swp;
        state[2*i+1] = b ^ swp;
    }
}

__device__ static void odo_word_shuffle(uint64_t state[ODO_STATE_SIZE])
{
    // m = ODO_PBOX_M = 3, so new[3*i % 10] = state[i]
    uint64_t next[ODO_STATE_SIZE];
    #pragma unroll
    for (int i = 0; i < ODO_STATE_SIZE; i++)
        next[(3*i) % ODO_STATE_SIZE] = state[i];
    #pragma unroll
    for (int i = 0; i < ODO_STATE_SIZE; i++) state[i] = next[i];
}

__device__ static void odo_pbox_rotations(uint64_t state[ODO_STATE_SIZE], int pboxIdx, int sub)
{
    #pragma unroll
    for (int i = 0; i < ODO_STATE_SIZE/2; i++) {
        int r = pboxIdx == 0 ? d_odo.pbox[0].rotation[sub][i]
                             : d_odo.pbox[1].rotation[sub][i];
        state[2*i] = rotl64(state[2*i], r);
    }
}

__device__ static void odo_apply_pbox(uint64_t state[ODO_STATE_SIZE], int pboxIdx)
{
    #pragma unroll
    for (int i = 0; i < ODO_PBOX_SUBROUNDS-1; i++) {
        odo_masked_swaps(state, pboxIdx, i);
        odo_word_shuffle(state);
        odo_pbox_rotations(state, pboxIdx, i);
    }
    odo_masked_swaps(state, pboxIdx, ODO_PBOX_SUBROUNDS-1);
}

__device__ static void odo_apply_rotations(uint64_t state[ODO_STATE_SIZE])
{
    uint64_t next[ODO_STATE_SIZE];
    // rotate_copy: next = state[1..STATE_SIZE] + state[0]
    #pragma unroll
    for (int i = 0; i < ODO_STATE_SIZE; i++)
        next[i] = state[(i+1) % ODO_STATE_SIZE];
    #pragma unroll
    for (int i = 0; i < ODO_STATE_SIZE; i++) {
        uint64_t s = state[i];
        #pragma unroll
        for (int j = 0; j < ODO_ROTATION_COUNT; j++) {
            next[i] ^= rotl64(s, d_odo.rotations[j]);
        }
    }
    #pragma unroll
    for (int i = 0; i < ODO_STATE_SIZE; i++) state[i] = next[i];
}

__device__ static void odo_apply_round_key(uint64_t state[ODO_STATE_SIZE], uint16_t rk)
{
    #pragma unroll
    for (int i = 0; i < ODO_STATE_SIZE; i++)
        state[i] ^= (uint64_t)((rk >> i) & 1);
}

__device__ static void odo_encrypt(uint8_t buf[ODO_DIGEST_SIZE])
{
    uint64_t state[ODO_STATE_SIZE];
    odo_unpack(state, buf);
    odo_premix(state);
    for (int round = 0; round < ODO_ROUNDS; round++) {
        odo_apply_pbox(state, 0);
        odo_apply_sboxes(state);
        odo_apply_pbox(state, 1);
        odo_apply_rotations(state);
        odo_apply_round_key(state, d_odo.roundKey[round]);
    }
    odo_pack(state, buf);
}

// ---------------------------------------------------------------------------
// Keccak-P-800 (12 rounds, little-endian state as 25x uint32)
// ---------------------------------------------------------------------------
__device__ static void keccakp800_12(uint32_t A[25])
{
    #pragma unroll
    for (int r = 0; r < 12; r++) {
        // theta
        uint32_t C[5], D[5];
        #pragma unroll
        for (int x = 0; x < 5; x++) {
            C[x] = A[x] ^ A[x+5] ^ A[x+10] ^ A[x+15] ^ A[x+20];
        }
        #pragma unroll
        for (int x = 0; x < 5; x++) {
            D[x] = C[(x+4)%5] ^ rotl32(C[(x+1)%5], 1);
        }
        #pragma unroll
        for (int i = 0; i < 25; i++) A[i] ^= D[i % 5];

        // rho
        #pragma unroll
        for (int i = 0; i < 25; i++) A[i] = rotl32(A[i], d_keccakRho[i]);

        // pi: B[y][2x+3y] = A[x][y], i.e. B[index(y, 2x+3y)] = A[index(x,y)]
        uint32_t B[25];
        #pragma unroll
        for (int x = 0; x < 5; x++) {
            #pragma unroll
            for (int y = 0; y < 5; y++) {
                B[y + 5*((2*x + 3*y) % 5)] = A[x + 5*y];
            }
        }

        // chi
        #pragma unroll
        for (int y = 0; y < 5; y++) {
            #pragma unroll
            for (int x = 0; x < 5; x++) {
                A[x + 5*y] = B[x + 5*y] ^ ((~B[((x+1)%5) + 5*y]) & B[((x+2)%5) + 5*y]);
            }
        }

        // iota
        A[0] ^= d_keccakRC[r];
    }
}

// ---------------------------------------------------------------------------
// Top-level kernel: test one nonce per thread.
// ---------------------------------------------------------------------------
__global__ static void odo_gpu_hash_80(uint32_t threads, uint32_t startNonce,
                                       uint32_t *d_resNonces)
{
    uint32_t tid = blockDim.x * blockIdx.x + threadIdx.x;
    if (tid >= threads) return;

    uint32_t nonce = startNonce + tid;

    // Load pdata directly into the 100-byte cipher buffer as LE bytes
    // per word. pdata is stored on the LE host as canonical block-header
    // bytes in stratum order, so a direct memcpy-equivalent gives the
    // canonical input DGB odo expects to hash.
    uint8_t cipher[100];
    #pragma unroll
    for (int i = 0; i < 19; i++) {
        uint32_t w = d_header[i];
        cipher[4*i + 0] = (uint8_t)( w        & 0xff);
        cipher[4*i + 1] = (uint8_t)((w >>  8) & 0xff);
        cipher[4*i + 2] = (uint8_t)((w >> 16) & 0xff);
        cipher[4*i + 3] = (uint8_t)((w >> 24) & 0xff);
    }
    // Nonce placed as LE bytes (canonical Bitcoin block header layout).
    cipher[76] = (uint8_t)( nonce        & 0xff);
    cipher[77] = (uint8_t)((nonce >>  8) & 0xff);
    cipher[78] = (uint8_t)((nonce >> 16) & 0xff);
    cipher[79] = (uint8_t)((nonce >> 24) & 0xff);
    cipher[80] = 0x01;
    #pragma unroll
    for (int i = 81; i < 100; i++) cipher[i] = 0;

    // OdoCrypt on the first 80 bytes.
    odo_encrypt(cipher);

    // Keccak-P-800 12 rounds on the full 100-byte cipher (as 25 lanes LE).
    uint32_t A[25];
    #pragma unroll
    for (int i = 0; i < 25; i++) {
        A[i] = ((uint32_t)cipher[4*i + 0]      ) |
               ((uint32_t)cipher[4*i + 1] <<  8) |
               ((uint32_t)cipher[4*i + 2] << 16) |
               ((uint32_t)cipher[4*i + 3] << 24);
    }
    keccakp800_12(A);
    // Write back for target comparison.
    #pragma unroll
    for (int i = 0; i < 25; i++) {
        cipher[4*i + 0] = (uint8_t)( A[i]        & 0xff);
        cipher[4*i + 1] = (uint8_t)((A[i] >>  8) & 0xff);
        cipher[4*i + 2] = (uint8_t)((A[i] >> 16) & 0xff);
        cipher[4*i + 3] = (uint8_t)((A[i] >> 24) & 0xff);
    }

    // Target compare: valid_hash() tests hash as uint32_t[8] vs target[8],
    // big-endian integer comparison. hash[7] (bytes 28..31) must be <= target[7].
    const uint32_t *h32 = (const uint32_t *)cipher;
    // Big-endian uint32_t comparison from word 7 down.
    for (int i = 7; i >= 0; i--) {
        uint32_t hv = h32[i];
        uint32_t tv = d_target[i];
        if (hv > tv) return;
        if (hv < tv) break;
    }

    // Hit — record nonce (up to 2 slots; CAS on the first empty one).
    uint32_t old = atomicCAS(&d_resNonces[0], UINT32_MAX, nonce);
    if (old != UINT32_MAX) {
        atomicCAS(&d_resNonces[1], UINT32_MAX, nonce);
    }
}

// ---------------------------------------------------------------------------
// Host API
// ---------------------------------------------------------------------------
static uint32_t* g_d_resNonces[MAX_GPUS] = { NULL };
static uint32_t  g_h_resNonces[MAX_GPUS][2] = {{ 0 }};
static int       g_init[MAX_GPUS] = { 0 };

extern "C" int dgb_odo_gpu_init(int thr_id, int device_id)
{
    if (g_init[thr_id]) return 0;
    if (cudaSetDevice(device_id) != cudaSuccess) return -1;
    if (cudaMalloc(&g_d_resNonces[thr_id], 2 * sizeof(uint32_t)) != cudaSuccess) return -1;
    g_init[thr_id] = 1;
    return 0;
}

extern "C" void dgb_odo_gpu_free(int thr_id)
{
    if (!g_init[thr_id]) return;
    cudaDeviceSynchronize();
    if (g_d_resNonces[thr_id]) { cudaFree(g_d_resNonces[thr_id]); g_d_resNonces[thr_id] = NULL; }
    g_init[thr_id] = 0;
}

// Upload freshly-built epoch tables to the device. Called from host any
// time the 24 h ntime-derived key changes.
extern "C" void dgb_odo_gpu_set_tables(const void *tables, size_t nbytes)
{
    cudaError_t e = cudaMemcpyToSymbol(d_odo, tables, nbytes, 0, cudaMemcpyHostToDevice);
    if (e != cudaSuccess)
        fprintf(stderr, "[odo] cudaMemcpyToSymbol(d_odo) failed: %s\n", cudaGetErrorString(e));
}

// Diagnostic: copy __constant__ d_odo back to a host buffer so we can
// byte-compare it to the source tables. If the sizes or alignments
// differ between host and device, this will show where.
extern "C" void dgb_odo_gpu_readback_tables(void *out, size_t nbytes)
{
    cudaError_t e = cudaMemcpyFromSymbol(out, d_odo, nbytes, 0, cudaMemcpyDeviceToHost);
    if (e != cudaSuccess)
        fprintf(stderr, "[odo] cudaMemcpyFromSymbol(d_odo) failed: %s\n", cudaGetErrorString(e));
}

// Report sizeof(OdoGpuTables) as the device TU sees it. Host compares
// this against sizeof(DgbOdoTables) on its side.
extern "C" size_t dgb_odo_gpu_tables_sizeof(void)
{
    return sizeof(OdoGpuTables);
}

extern "C" void dgb_odo_gpu_set_header(const uint32_t header_be[20])
{
    cudaMemcpyToSymbol(d_header, header_be, 80, 0, cudaMemcpyHostToDevice);
}

extern "C" void dgb_odo_gpu_set_target(const uint32_t target[8])
{
    cudaMemcpyToSymbol(d_target, target, 32, 0, cudaMemcpyHostToDevice);
}

// ---------------------------------------------------------------------------
// Diagnostic: hash a single nonce and return the full 32-byte result.
// Uses the same kernel but with throughput=1 and a separate output buffer.
// ---------------------------------------------------------------------------
__global__ static void odo_gpu_hash_single_k(uint32_t nonce, uint32_t *d_out)
{
    if (threadIdx.x != 0 || blockIdx.x != 0) return;
    uint8_t cipher[100];
    #pragma unroll
    for (int i = 0; i < 19; i++) {
        uint32_t w = d_header[i];
        cipher[4*i + 0] = (uint8_t)( w        & 0xff);
        cipher[4*i + 1] = (uint8_t)((w >>  8) & 0xff);
        cipher[4*i + 2] = (uint8_t)((w >> 16) & 0xff);
        cipher[4*i + 3] = (uint8_t)((w >> 24) & 0xff);
    }
    cipher[76] = (uint8_t)( nonce        & 0xff);
    cipher[77] = (uint8_t)((nonce >>  8) & 0xff);
    cipher[78] = (uint8_t)((nonce >> 16) & 0xff);
    cipher[79] = (uint8_t)((nonce >> 24) & 0xff);
    cipher[80] = 0x01;
    #pragma unroll
    for (int i = 81; i < 100; i++) cipher[i] = 0;

    odo_encrypt(cipher);

    uint32_t A[25];
    #pragma unroll
    for (int i = 0; i < 25; i++) {
        A[i] = ((uint32_t)cipher[4*i + 0]      ) |
               ((uint32_t)cipher[4*i + 1] <<  8) |
               ((uint32_t)cipher[4*i + 2] << 16) |
               ((uint32_t)cipher[4*i + 3] << 24);
    }
    keccakp800_12(A);
    #pragma unroll
    for (int i = 0; i < 8; i++) d_out[i] = A[i];
}

// Diagnostic: run only OdoCrypt on a supplied 80-byte buffer (no Keccak).
// Lets us isolate whether the bug is in OdoCrypt or in Keccak-P-800.
__global__ static void odo_gpu_encrypt_only_k(const uint8_t *d_in, uint8_t *d_out)
{
    if (threadIdx.x != 0 || blockIdx.x != 0) return;
    uint8_t buf[100];
    #pragma unroll
    for (int i = 0; i < 80; i++) buf[i] = d_in[i];
    buf[80] = 0x01;
    #pragma unroll
    for (int i = 81; i < 100; i++) buf[i] = 0;
    odo_encrypt(buf);
    #pragma unroll
    for (int i = 0; i < 80; i++) d_out[i] = buf[i];
}

// Diagnostic: run only Keccak-P-800 12-round permute on a supplied
// 100-byte state, returning the permuted 100 bytes.
__global__ static void odo_gpu_keccak_only_k(const uint8_t *d_in, uint8_t *d_out)
{
    if (threadIdx.x != 0 || blockIdx.x != 0) return;
    uint32_t A[25];
    #pragma unroll
    for (int i = 0; i < 25; i++) {
        A[i] = ((uint32_t)d_in[4*i + 0]      ) |
               ((uint32_t)d_in[4*i + 1] <<  8) |
               ((uint32_t)d_in[4*i + 2] << 16) |
               ((uint32_t)d_in[4*i + 3] << 24);
    }
    keccakp800_12(A);
    #pragma unroll
    for (int i = 0; i < 25; i++) {
        d_out[4*i + 0] = (uint8_t)( A[i]        & 0xff);
        d_out[4*i + 1] = (uint8_t)((A[i] >>  8) & 0xff);
        d_out[4*i + 2] = (uint8_t)((A[i] >> 16) & 0xff);
        d_out[4*i + 3] = (uint8_t)((A[i] >> 24) & 0xff);
    }
}

extern "C" void dgb_odo_gpu_keccak_only(const uint8_t in100[100], uint8_t out100[100])
{
    uint8_t *d_in = NULL, *d_out = NULL;
    cudaMalloc(&d_in,  100);
    cudaMalloc(&d_out, 100);
    cudaMemcpy(d_in, in100, 100, cudaMemcpyHostToDevice);
    odo_gpu_keccak_only_k<<<1, 1>>>(d_in, d_out);
    cudaDeviceSynchronize();
    cudaMemcpy(out100, d_out, 100, cudaMemcpyDeviceToHost);
    cudaFree(d_in);
    cudaFree(d_out);
}

extern "C" void dgb_odo_gpu_encrypt_only(const uint8_t in80[80], uint8_t out80[80])
{
    uint8_t *d_in = NULL, *d_out = NULL;
    cudaMalloc(&d_in,  80);
    cudaMalloc(&d_out, 80);
    cudaMemcpy(d_in, in80, 80, cudaMemcpyHostToDevice);
    odo_gpu_encrypt_only_k<<<1, 1>>>(d_in, d_out);
    cudaDeviceSynchronize();
    cudaMemcpy(out80, d_out, 80, cudaMemcpyDeviceToHost);
    cudaFree(d_in);
    cudaFree(d_out);
}

extern "C" void dgb_odo_gpu_hash_one(uint32_t nonce, uint32_t out[8])
{
    uint32_t *d_tmp = NULL;
    cudaMalloc(&d_tmp, 8 * sizeof(uint32_t));
    odo_gpu_hash_single_k<<<1, 1>>>(nonce, d_tmp);
    cudaDeviceSynchronize();
    cudaMemcpy(out, d_tmp, 8 * sizeof(uint32_t), cudaMemcpyDeviceToHost);
    cudaFree(d_tmp);
}

extern "C" void dgb_odo_gpu_scan(int thr_id, uint32_t throughput,
                                 uint32_t startNonce, uint32_t resNonces[2])
{
    uint32_t init[2] = { UINT32_MAX, UINT32_MAX };
    cudaMemcpy(g_d_resNonces[thr_id], init, 2*sizeof(uint32_t), cudaMemcpyHostToDevice);

    const uint32_t TPB = 128;
    dim3 block(TPB);
    dim3 grid((throughput + TPB - 1) / TPB);
    odo_gpu_hash_80<<<grid, block>>>(throughput, startNonce, g_d_resNonces[thr_id]);
    MyStreamSynchronize(NULL, 0, thr_id);

    cudaMemcpy(resNonces, g_d_resNonces[thr_id], 2*sizeof(uint32_t), cudaMemcpyDeviceToHost);
}
