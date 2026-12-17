// sha256d self-test (part of --selftest).
//  1. Kernel hash code run on the host vs the CPU reference, random headers.
//  2. With a CUDA device: easy-target scan, every candidate re-hashed on CPU.

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "gpu/sha256/sha256d_gpu.h"

extern void sha256d_verify_cpu(uint32_t *out, const uint32_t *in80);

static uint32_t t_rng = 0x9e3779b9u;
static uint32_t trng(void)
{
    t_rng ^= t_rng << 13; t_rng ^= t_rng >> 17; t_rng ^= t_rng << 5;
    return t_rng;
}

static uint32_t tswab(uint32_t x)
{
    return (x << 24) | ((x << 8) & 0x00ff0000u) | ((x >> 8) & 0x0000ff00u) | (x >> 24);
}

// Returns the number of failed checks.
int dgb_sha256d_selftest(void)
{
    int failures = 0;
    fprintf(stdout, "--- sha256d ---\n");

    const int N = 256;
    int match = 0;
    for (int c = 0; c < N; c++) {
        uint32_t hdr[20], cpu_h[8], emu_h[8];
        for (int i = 0; i < 20; i++) hdr[i] = trng();
        const uint32_t nonce = trng();
        hdr[19] = tswab(nonce);
        sha256d_verify_cpu(cpu_h, hdr);
        dgb_sha256d_hash_emul(hdr, nonce, emu_h);
        if (memcmp(cpu_h, emu_h, sizeof(cpu_h)) == 0) match++;
        else if (match == c)
            fprintf(stdout, "  first mismatch case %d: cpu %08x.. emu %08x..\n",
                    c, cpu_h[0], emu_h[0]);
    }
    fprintf(stdout, "[1] kernel hash code (host-emulated) vs CPU: %d/%d  %s\n",
            match, N, match == N ? "OK" : "FAIL");
    failures += (match != N);

    return failures;
}

extern int dgb_selftest_pipe(const char *name, int thr,
                             int (*launch)(int, int, uint32_t, uint32_t),
                             int (*collect)(int, int, uint32_t *, int),
                             int (*chk)(uint32_t, void *), void *ctx,
                             uint32_t start, uint32_t batch);

typedef struct { uint32_t *hdr; const uint32_t *target; } ShaPipeCtx;
static int sha_pipe_chk(uint32_t nonce, void *p)
{
    ShaPipeCtx *c = (ShaPipeCtx *)p;
    uint32_t vh[8];
    c->hdr[19] = tswab(nonce);
    sha256d_verify_cpu(vh, c->hdr);
    return vh[7] <= c->target[7];
}

// Device checks for GPU slot thr (CUDA device dev). Returns failures.
int dgb_sha256d_selftest_device(int thr, int dev)
{
    int failures = 0;
    if (dgb_sha256d_gpu_init(thr, dev) != 0) {
        fprintf(stdout, "  sha256d: init FAIL\n");
        return 1;
    }
    uint32_t hdr[20], target[8];
    for (int i = 0; i < 20; i++) hdr[i] = trng();
    for (int i = 0; i < 7; i++) target[i] = 0xffffffffu;
    target[7] = 0x000fffffu;               // ~1 hit per 4096 nonces
    dgb_sha256d_gpu_set_block_80(thr, hdr, target);
    uint32_t found[8];
    int nf = dgb_sha256d_gpu_scan(thr, 1u << 16, 12345u, found, 8);
    int good = 0;
    for (int k = 0; k < nf; k++) {
        uint32_t vh[8];
        hdr[19] = tswab(found[k]);
        sha256d_verify_cpu(vh, hdr);
        good += (vh[7] <= target[7]);
    }
    int ok = nf > 0 && good == nf;
    fprintf(stdout, "  sha256d: mining kernel: %d candidates, %d pass CPU check  %s\n",
            nf, good, ok ? "OK" : "FAIL");
    failures += !ok;
    ShaPipeCtx pc = { hdr, target };
    failures += dgb_selftest_pipe("sha256d:", thr, dgb_sha256d_gpu_launch, dgb_sha256d_gpu_collect,
                                  sha_pipe_chk, &pc, 70000u, 1u << 14);
    dgb_sha256d_gpu_free(thr);
    return failures;
}
