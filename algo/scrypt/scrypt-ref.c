// Plain scalar scrypt (RFC 7914), written independently of the GPU kernel.
// Used to verify GPU candidates before submission and by --selftest, which
// first checks it against the RFC 7914 test vector.

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "algo/sha/sha256-hash.h"
#include "gpu/scrypt/scrypt_gpu.h"

static void hmac_sha256(const uint8_t *key, size_t klen, const uint8_t *msg, size_t mlen,
                        uint8_t out[32])
{
    uint8_t k[64] = { 0 }, inner[32], ob[96];
    if (klen > 64) sha256_full(k, key, klen);
    else memcpy(k, key, klen);

    uint8_t *buf = (uint8_t *)malloc(64 + mlen);
    for (int i = 0; i < 64; i++) buf[i] = k[i] ^ 0x36;
    memcpy(buf + 64, msg, mlen);
    sha256_full(inner, buf, 64 + mlen);
    free(buf);

    for (int i = 0; i < 64; i++) ob[i] = k[i] ^ 0x5c;
    memcpy(ob + 64, inner, 32);
    sha256_full(out, ob, 96);
}

// PBKDF2-HMAC-SHA256 with one iteration.
static void pbkdf2_sha256_1(const uint8_t *P, size_t plen, const uint8_t *S, size_t slen,
                            uint8_t *dk, size_t dklen)
{
    uint8_t *buf = (uint8_t *)malloc(slen + 4), U[32];
    memcpy(buf, S, slen);
    for (uint32_t i = 1; dklen; i++) {
        buf[slen]     = (uint8_t)(i >> 24);
        buf[slen + 1] = (uint8_t)(i >> 16);
        buf[slen + 2] = (uint8_t)(i >> 8);
        buf[slen + 3] = (uint8_t)i;
        hmac_sha256(P, plen, buf, slen + 4, U);
        size_t n = dklen < 32 ? dklen : 32;
        memcpy(dk, U, n);
        dk += n; dklen -= n;
    }
    free(buf);
}

#define RL(a, b) (((a) << (b)) | ((a) >> (32 - (b))))

static void salsa20_8(uint32_t B[16])
{
    uint32_t x[16];
    memcpy(x, B, sizeof(x));
    for (int i = 8; i > 0; i -= 2) {
        x[ 4] ^= RL(x[ 0]+x[12], 7);  x[ 8] ^= RL(x[ 4]+x[ 0], 9);
        x[12] ^= RL(x[ 8]+x[ 4],13);  x[ 0] ^= RL(x[12]+x[ 8],18);
        x[ 9] ^= RL(x[ 5]+x[ 1], 7);  x[13] ^= RL(x[ 9]+x[ 5], 9);
        x[ 1] ^= RL(x[13]+x[ 9],13);  x[ 5] ^= RL(x[ 1]+x[13],18);
        x[14] ^= RL(x[10]+x[ 6], 7);  x[ 2] ^= RL(x[14]+x[10], 9);
        x[ 6] ^= RL(x[ 2]+x[14],13);  x[10] ^= RL(x[ 6]+x[ 2],18);
        x[ 3] ^= RL(x[15]+x[11], 7);  x[ 7] ^= RL(x[ 3]+x[15], 9);
        x[11] ^= RL(x[ 7]+x[ 3],13);  x[15] ^= RL(x[11]+x[ 7],18);
        x[ 1] ^= RL(x[ 0]+x[ 3], 7);  x[ 2] ^= RL(x[ 1]+x[ 0], 9);
        x[ 3] ^= RL(x[ 2]+x[ 1],13);  x[ 0] ^= RL(x[ 3]+x[ 2],18);
        x[ 6] ^= RL(x[ 5]+x[ 4], 7);  x[ 7] ^= RL(x[ 6]+x[ 5], 9);
        x[ 4] ^= RL(x[ 7]+x[ 6],13);  x[ 5] ^= RL(x[ 4]+x[ 7],18);
        x[11] ^= RL(x[10]+x[ 9], 7);  x[ 8] ^= RL(x[11]+x[10], 9);
        x[ 9] ^= RL(x[ 8]+x[11],13);  x[10] ^= RL(x[ 9]+x[ 8],18);
        x[12] ^= RL(x[15]+x[14], 7);  x[13] ^= RL(x[12]+x[15], 9);
        x[14] ^= RL(x[13]+x[12],13);  x[15] ^= RL(x[14]+x[13],18);
    }
    for (int i = 0; i < 16; i++) B[i] += x[i];
}

// B: 2r blocks of 16 words. Y: scratch of the same size.
static void blockmix(uint32_t *B, uint32_t *Y, uint32_t r)
{
    uint32_t X[16];
    memcpy(X, &B[(2 * r - 1) * 16], 64);
    for (uint32_t i = 0; i < 2 * r; i++) {
        for (int k = 0; k < 16; k++) X[k] ^= B[i * 16 + k];
        salsa20_8(X);
        memcpy(&Y[i * 16], X, 64);
    }
    for (uint32_t i = 0; i < r; i++) {
        memcpy(&B[i * 16],       &Y[(2 * i) * 16],     64);
        memcpy(&B[(r + i) * 16], &Y[(2 * i + 1) * 16], 64);
    }
}

static void romix(uint8_t *Bbytes, uint32_t N, uint32_t r)
{
    const size_t words = 32 * r;
    uint32_t *X = (uint32_t *)malloc(words * 4);
    uint32_t *Y = (uint32_t *)malloc(words * 4);
    uint32_t *V = (uint32_t *)malloc(words * 4 * (size_t)N);
    for (size_t k = 0; k < words; k++) {
        const uint8_t *b = Bbytes + 4 * k;
        X[k] = (uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24;
    }
    for (uint32_t i = 0; i < N; i++) {
        memcpy(&V[i * words], X, words * 4);
        blockmix(X, Y, r);
    }
    for (uint32_t i = 0; i < N; i++) {
        uint32_t j = X[(2 * r - 1) * 16] & (N - 1);
        for (size_t k = 0; k < words; k++) X[k] ^= V[j * words + k];
        blockmix(X, Y, r);
    }
    for (size_t k = 0; k < words; k++) {
        uint8_t *b = Bbytes + 4 * k;
        b[0] = (uint8_t)X[k]; b[1] = (uint8_t)(X[k] >> 8);
        b[2] = (uint8_t)(X[k] >> 16); b[3] = (uint8_t)(X[k] >> 24);
    }
    free(X); free(Y); free(V);
}

void dgb_scrypt_ref(const uint8_t *P, size_t plen, const uint8_t *S, size_t slen,
                    uint32_t N, uint32_t r, uint32_t p, uint8_t *dk, size_t dklen)
{
    const size_t blen = (size_t)p * 128 * r;
    uint8_t *B = (uint8_t *)malloc(blen);
    pbkdf2_sha256_1(P, plen, S, slen, B, blen);
    for (uint32_t i = 0; i < p; i++) romix(B + (size_t)i * 128 * r, N, r);
    pbkdf2_sha256_1(P, plen, B, blen, dk, dklen);
    free(B);
}

void dgb_scrypt_ref_header(const uint32_t pdata[20], uint32_t N, uint32_t out[8])
{
    uint8_t hdr[80], dk[32];
    for (int i = 0; i < 20; i++) {
        hdr[4*i]     = (uint8_t)(pdata[i] >> 24);
        hdr[4*i + 1] = (uint8_t)(pdata[i] >> 16);
        hdr[4*i + 2] = (uint8_t)(pdata[i] >> 8);
        hdr[4*i + 3] = (uint8_t)pdata[i];
    }
    dgb_scrypt_ref(hdr, 80, hdr, 80, N, 1, 1, dk, 32);
    for (int i = 0; i < 8; i++)
        out[i] = (uint32_t)dk[4*i] | (uint32_t)dk[4*i+1] << 8 |
                 (uint32_t)dk[4*i+2] << 16 | (uint32_t)dk[4*i+3] << 24;
}
