// scrypt self-test (part of --selftest).
//  1. The scalar CPU reference against RFC 7914 test vectors.
//  2. The GPU kernel's hashing code run on the host vs the reference, for
//     random headers and lookup gaps 1, 2 and 4.
//  3. With a CUDA device: easy-target scan, every candidate re-checked.

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "gpu/scrypt/scrypt_gpu.h"

static uint32_t s_rng = 0x6a09e667u;
static uint32_t srng(void)
{
    s_rng ^= s_rng << 13; s_rng ^= s_rng >> 17; s_rng ^= s_rng << 5;
    return s_rng;
}

static int rfc_vector(const char *P, const char *S, uint32_t N, uint32_t r, uint32_t p,
                      const uint8_t expect[64])
{
    uint8_t dk[64];
    dgb_scrypt_ref((const uint8_t *)P, strlen(P), (const uint8_t *)S, strlen(S),
                   N, r, p, dk, 64);
    return memcmp(dk, expect, 64) == 0;
}

int dgb_scrypt_selftest(void)
{
    int failures = 0;
    fprintf(stdout, "--- scrypt ---\n");

    static const uint8_t v1[64] = {
        0x77,0xd6,0x57,0x62,0x38,0x65,0x7b,0x20,0x3b,0x19,0xca,0x42,0xc1,0x8a,0x04,0x97,
        0xf1,0x6b,0x48,0x44,0xe3,0x07,0x4a,0xe8,0xdf,0xdf,0xfa,0x3f,0xed,0xe2,0x14,0x42,
        0xfc,0xd0,0x06,0x9d,0xed,0x09,0x48,0xf8,0x32,0x6a,0x75,0x3a,0x0f,0xc8,0x1f,0x17,
        0xe8,0xd3,0xe0,0xfb,0x2e,0x0d,0x36,0x28,0xcf,0x35,0xe2,0x0c,0x38,0xd1,0x89,0x06 };
    static const uint8_t v2[64] = {
        0xfd,0xba,0xbe,0x1c,0x9d,0x34,0x72,0x00,0x78,0x56,0xe7,0x19,0x0d,0x01,0xe9,0xfe,
        0x7c,0x6a,0xd7,0xcb,0xc8,0x23,0x78,0x30,0xe7,0x73,0x76,0x63,0x4b,0x37,0x31,0x62,
        0x2e,0xaf,0x30,0xd9,0x2e,0x22,0xa3,0x88,0x6f,0xf1,0x09,0x27,0x9d,0x98,0x30,0xda,
        0xc7,0x27,0xaf,0xb9,0x4a,0x83,0xee,0x6d,0x83,0x60,0xcb,0xdf,0xa2,0xcc,0x06,0x40 };
    int ok1 = rfc_vector("", "", 16, 1, 1, v1);
    int ok2 = rfc_vector("password", "NaCl", 1024, 8, 16, v2);
    fprintf(stdout, "[1] CPU reference vs RFC 7914 vectors: %s, %s\n",
            ok1 ? "OK" : "FAIL", ok2 ? "OK" : "FAIL");
    failures += !ok1 + !ok2;

    const uint32_t gaps[5] = { 1, 2, 4, 8, 16 };
    int total = 0, match = 0;
    for (int g = 0; g < 5; g++) {
        for (int c = 0; c < 6; c++) {
            uint32_t hdr[20], ref[8], emu[8];
            for (int i = 0; i < 20; i++) hdr[i] = srng();
            dgb_scrypt_ref_header(hdr, 1024, ref);
            dgb_scrypt_hash_emul(hdr, 1024, gaps[g], emu);
            total++;
            if (memcmp(ref, emu, sizeof(ref)) == 0) match++;
            else fprintf(stdout, "  mismatch gap %u: ref %08x.. emu %08x..\n",
                         gaps[g], ref[0], emu[0]);
        }
    }
    fprintf(stdout, "[2] kernel hash code (host-emulated, gaps 1-16) vs reference: %d/%d  %s\n",
            match, total, match == total ? "OK" : "FAIL");
    failures += (match != total);

    return failures;
}

// Device checks for GPU slot thr (CUDA device dev), at every lookup gap
// the miner may pick (1 to 16) in every layout. Returns failures.
extern int dgb_selftest_pipe(const char *name, int thr,
                             int (*launch)(int, int, uint32_t, uint32_t),
                             int (*collect)(int, int, uint32_t *, int),
                             int (*chk)(uint32_t, void *), void *ctx,
                             uint32_t start, uint32_t batch);

typedef struct { uint32_t *hdr; const uint32_t *target; } ScPipeCtx;
static int sc_pipe_chk(uint32_t nonce, void *p)
{
    ScPipeCtx *c = (ScPipeCtx *)p;
    uint32_t vh[8];
    c->hdr[19] = nonce;
    dgb_scrypt_ref_header(c->hdr, 1024, vh);
    return vh[7] <= c->target[7];
}

int dgb_scrypt_selftest_device(int thr, int dev)
{
    int failures = 0;
    for (uint32_t gap = 1; gap <= 16; gap <<= 1) {
        char desc[128];
        dgb_scrypt_gpu_prefer_gap(thr, gap);
        dgb_scrypt_gpu_prefer_layout(thr, -1);
        if (dgb_scrypt_gpu_init(thr, dev, 1024, 1u << 14, desc, sizeof(desc)) != 0) {
            fprintf(stdout, "  scrypt:  init FAIL (gap %u)\n", gap);
            dgb_scrypt_gpu_free(thr);
            failures++;
            continue;
        }
        if (dgb_scrypt_gpu_gap(thr) != gap) {   // didn't fit in VRAM
            dgb_scrypt_gpu_free(thr);
            continue;
        }
        fprintf(stdout, "  scrypt:  %s\n", desc);
        const uint32_t batch = dgb_scrypt_gpu_batch(thr);
        uint32_t *h7 = (uint32_t *)malloc((size_t)batch * 4);
        for (int lay = 0; lay < DGB_SCRYPT_LAYOUTS; lay++) {
            uint32_t hdr[20], target[8];
            for (int i = 0; i < 20; i++) hdr[i] = srng();
            for (int i = 0; i < 7; i++) target[i] = 0xffffffffu;
            target[7] = 0x00ffffffu;   // ~1 hit per 256 hashes
            if (dgb_scrypt_gpu_set_layout(thr, lay) != 0) {
                if (!(lay >= 2 && gap == 1))   // the 6 forms are warp/thread at gap 1
                    fprintf(stdout, "  scrypt/%-6s not available on this GPU\n", dgb_scrypt_layout_name(lay));
                continue;
            }
            dgb_scrypt_gpu_set_block_80(thr, hdr, target);

            // Every lane position: hash word 7 of 64 nonces across the batch.
            int match = 0, total = 0;
            if (h7 && dgb_scrypt_gpu_check(thr, batch, 1000u, h7) == (int)batch) {
                for (uint32_t s = 0; s < 64; s++, total++) {
                    uint32_t i = s * (batch / 64) + (s % 32), ref[8];
                    if (i >= batch) i = batch - 1 - (s % 32);
                    hdr[19] = 1000u + i;
                    dgb_scrypt_ref_header(hdr, 1024, ref);
                    match += (ref[7] == h7[i]);
                }
            }
            // The mining kernels: every candidate must pass on the CPU.
            uint32_t found[8];
            int nf = dgb_scrypt_gpu_scan(thr, batch, 777u, found, 8);
            int good = 0;
            for (int k = 0; k < nf; k++) {
                uint32_t vh[8];
                hdr[19] = found[k];
                dgb_scrypt_ref_header(hdr, 1024, vh);
                good += (vh[7] <= target[7]);
            }
            int ok = total == 64 && match == total && nf > 0 && good == nf;
            fprintf(stdout, "  scrypt/%-6s gap %u: hashes %d/%d match, %d candidates, %d pass CPU check  %s\n",
                    dgb_scrypt_layout_name(lay), gap, match, total, nf, good, ok ? "OK" : "FAIL");
            failures += !ok;

            // Queued batches (mining runs one ahead): ~4 hits in 4096.
            uint32_t pt[8];
            memcpy(pt, target, sizeof(pt));
            pt[7] = 0x003fffffu;
            dgb_scrypt_gpu_set_block_80(thr, hdr, pt);
            char nm[24];
            snprintf(nm, sizeof(nm), "scrypt/%s:", dgb_scrypt_layout_name(lay));
            ScPipeCtx pc = { hdr, pt };
            failures += dgb_selftest_pipe(nm, thr, dgb_scrypt_gpu_launch, dgb_scrypt_gpu_collect,
                                          sc_pipe_chk, &pc, 90000u, batch < 4096 ? batch : 4096);
        }
        free(h7);
        dgb_scrypt_gpu_free(thr);
    }
    dgb_scrypt_gpu_prefer_gap(thr, 1);
    return failures;
}
