// SHA-256 building blocks shared by the GPU kernels (sha256d, scrypt).
// Everything is __host__ __device__ so kernels can be validated on the CPU.
#ifndef DGB_SHA256_CORE_CUH
#define DGB_SHA256_CORE_CUH

#include <stdint.h>

#define SHA_HD static __host__ __device__ __forceinline__

SHA_HD uint32_t sha_rotr(uint32_t x, uint32_t n)
{
#ifdef __CUDA_ARCH__
    return __funnelshift_r(x, x, n);
#else
    return (x >> n) | (x << (32 - n));
#endif
}

SHA_HD uint32_t sha_S0(uint32_t a) { return sha_rotr(a, 2) ^ sha_rotr(a, 13) ^ sha_rotr(a, 22); }
SHA_HD uint32_t sha_S1(uint32_t e) { return sha_rotr(e, 6) ^ sha_rotr(e, 11) ^ sha_rotr(e, 25); }
SHA_HD uint32_t sha_s0(uint32_t x) { return sha_rotr(x, 7) ^ sha_rotr(x, 18) ^ (x >> 3); }
SHA_HD uint32_t sha_s1(uint32_t x) { return sha_rotr(x, 17) ^ sha_rotr(x, 19) ^ (x >> 10); }
SHA_HD uint32_t sha_ch (uint32_t e, uint32_t f, uint32_t g) { return g ^ (e & (f ^ g)); }
SHA_HD uint32_t sha_maj(uint32_t a, uint32_t b, uint32_t c) { return (a & b) | (c & (a | b)); }

SHA_HD uint32_t sha_k(int i)
{
    const uint32_t K[64] = {
        0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
        0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
        0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
        0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
        0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
        0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
        0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
        0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2
    };
    return K[i];
}

SHA_HD uint32_t sha_iv(int i)
{
    const uint32_t H[8] = {
        0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
        0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19
    };
    return H[i];
}

// One round given hkw = h + K[i] + W[i], so callers can precompute that sum
// when h is known ahead (sha256d rounds 4..6).
SHA_HD void sha_round_hkw(uint32_t S[8], const int i, const uint32_t hkw)
{
    uint32_t &a = S[(0 - i) & 7], &b = S[(1 - i) & 7], &c = S[(2 - i) & 7], &d = S[(3 - i) & 7];
    uint32_t &e = S[(4 - i) & 7], &f = S[(5 - i) & 7], &g = S[(6 - i) & 7], &h = S[(7 - i) & 7];
    const uint32_t t1 = hkw + sha_S1(e) + sha_ch(e, f, g);
    d += t1;
    h = t1 + sha_S0(a) + sha_maj(a, b, c);
}

// Rounds [first, last) on state S (8 words, rotating index: after round i
// the logical 'a' is S[(-i-1) & 7]) with the message ring W[16]. With
// constant bounds and full unrolling, every index is a compile-time
// constant and S/W live in registers.
SHA_HD void sha_rounds(uint32_t S[8], uint32_t W[16], const int first, const int last,
                       const int expand_from = 16)
{
    #pragma unroll
    for (int i = first; i < last; i++) {
        if (i >= 16 && i >= expand_from)
            W[i & 15] += sha_s1(W[(i - 2) & 15]) + W[(i - 7) & 15] + sha_s0(W[(i - 15) & 15]);
        sha_round_hkw(S, i, S[(7 - i) & 7] + sha_k(i) + W[i & 15]);
    }
}

SHA_HD uint32_t sha_swab32(uint32_t x)
{
#ifdef __CUDA_ARCH__
    return __byte_perm(x, 0, 0x0123);
#else
    return (x << 24) | ((x << 8) & 0x00ff0000u) | ((x >> 8) & 0x0000ff00u) | (x >> 24);
#endif
}

// One SHA-256 compression: st += rounds(st, W). W is clobbered.
SHA_HD void sha_transform(uint32_t st[8], uint32_t W[16])
{
    uint32_t S[8];
    #pragma unroll
    for (int i = 0; i < 8; i++) S[i] = st[i];
    sha_rounds(S, W, 0, 64);
    #pragma unroll
    for (int i = 0; i < 8; i++) st[i] += S[i];
}

#endif
