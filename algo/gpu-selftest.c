// --selftest device checks for skein and qubit (per GPU) (ccminer kernels, so there is
// no host emulation: these need a CUDA device). Each scans with an easy
// target and re-hashes every returned nonce with the CPU reference.

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include "gpu/skein/skein_gpu.h"
#include "gpu/qubit/qubit_gpu.h"

extern void qubit_hash_full(void *state, const void *input);

static uint32_t g_rng = 0x2545f491u;
static uint32_t grng(void)
{
    g_rng ^= g_rng << 13; g_rng ^= g_rng >> 17; g_rng ^= g_rng << 5;
    return g_rng;
}

static uint32_t gswab(uint32_t x)
{
    return (x << 24) | ((x << 8) & 0x00ff0000u) | ((x >> 8) & 0x0000ff00u) | (x >> 24);
}

static int below(const uint32_t h[8], const uint32_t t[8])
{
    for (int i = 7; i >= 0; i--) {
        if (h[i] > t[i]) return 0;
        if (h[i] < t[i]) return 1;
    }
    return 1;
}

// Scans [start, start+count) in batches; returns checked/passed counts.
typedef uint32_t (*scan_fn)(uint32_t throughput, uint32_t start, uint32_t *sec);
typedef void     (*cpu_fn)(uint32_t out[8], const uint32_t hdr[20]);

static int g_thr = 0;   // GPU slot under test

extern void dgb_selftest_step(const char *step);   // dgbminergpu.c

static int run_scan(const char *name, scan_fn scan, cpu_fn cpu, uint32_t hdr[20],
                    const uint32_t target[8], uint32_t batch, int batches)
{
    int returned = 0, good = 0;
    for (int b = 0; b < batches; b++) {
        uint32_t sec = UINT32_MAX;
        uint32_t found[2];
        found[0] = scan(batch, 5000u + (uint32_t)b * batch, &sec);
        found[1] = sec;
        for (int k = 0; k < 2; k++) {
            if (found[k] == UINT32_MAX) continue;
            uint32_t vh[8];
            hdr[19] = gswab(found[k]);
            cpu(vh, hdr);
            returned++;
            good += below(vh, target);
        }
    }
    int ok = returned > 0 && good == returned;
    fprintf(stdout, "  %-13s mining kernel: %d nonces returned, %d pass CPU check  %s\n",
            name, returned, good, ok ? "OK" : "FAIL");
    return !ok;
}

// --- skein ---
extern void skein_verify_cpu_pub(void *state, const void *input);
static uint32_t skein_scan(uint32_t t, uint32_t s, uint32_t *sec)
{
    // target64 = top 8 bytes of the target (words 6..7)
    const uint64_t target64 = ((uint64_t)0x000fffffu << 32) | 0xffffffffu;
    return dgb_skein_gpu_scan(g_thr, t, s, target64, sec);
}
static void skein_cpu(uint32_t out[8], const uint32_t hdr[20]) { skein_verify_cpu_pub(out, hdr); }

// --- qubit ---
static uint32_t qubit_scan(uint32_t t, uint32_t s, uint32_t *sec)
{
    return dgb_qubit_gpu_scan(g_thr, t, s, sec);
}
static void qubit_cpu(uint32_t out[8], const uint32_t hdr[20]) { qubit_hash_full(out, hdr); }

// Mining queues batch k+1 (result slot 1) before reading batch k (slot 0).
// Run two batches that way and compare with running them one at a time:
// each hit must fall in its own batch's range and pass the CPU check, and
// the hit counts must match (and for skein, which returns every hit, the
// hits themselves). Returns 1 on failure.
static int sort_u32(uint32_t *v, int n)
{
    for (int i = 1; i < n; i++)
        for (int j = i; j > 0 && v[j - 1] > v[j]; j--) { uint32_t t = v[j]; v[j] = v[j - 1]; v[j - 1] = t; }
    return n;
}
static int pipe_check(const char *name, int skein, cpu_fn cpu, uint32_t hdr[20],
                      const uint32_t target[8], uint32_t batch)
{
    const uint64_t target64 = ((uint64_t)target[7] << 32) | target[6];
    uint32_t seq[2][DGB_SKEIN_MAX_HITS], pip[2][DGB_SKEIN_MAX_HITS];
    int ns[2], np[2], bad = 0;
    const uint32_t start = 3u * batch;
    for (int b = 0; b < 2; b++) {            // one at a time
        if (skein) {
            dgb_skein_gpu_launch(g_thr, 0, batch, start + b * batch, target64);
            ns[b] = dgb_skein_gpu_collect(g_thr, 0, seq[b]);
        } else {
            uint32_t sec;
            dgb_qubit_gpu_launch(g_thr, 0, batch, start + b * batch);
            seq[b][0] = dgb_qubit_gpu_collect(g_thr, 0, &sec);
            seq[b][1] = sec;
            ns[b] = (seq[b][0] != UINT32_MAX) + (sec != UINT32_MAX);
        }
    }
    for (int b = 0; b < 2; b++) {            // both queued, then collected
        if (skein) dgb_skein_gpu_launch(g_thr, b, batch, start + b * batch, target64);
        else       dgb_qubit_gpu_launch(g_thr, b, batch, start + b * batch);
    }
    for (int b = 0; b < 2; b++) {
        if (skein) np[b] = dgb_skein_gpu_collect(g_thr, b, pip[b]);
        else {
            uint32_t sec;
            pip[b][0] = dgb_qubit_gpu_collect(g_thr, b, &sec);
            pip[b][1] = sec;
            np[b] = 0;
            if (pip[b][0] != UINT32_MAX) pip[b][np[b]++] = pip[b][0];
            if (sec != UINT32_MAX) pip[b][np[b]++] = sec;
        }
    }
    for (int b = 0; b < 2; b++) {
        if (np[b] != ns[b]) bad++;
        for (int k = 0; k < np[b]; k++) {
            uint32_t vh[8];
            if (pip[b][k] - (start + b * batch) >= batch) { bad++; continue; }
            hdr[19] = gswab(pip[b][k]);
            cpu(vh, hdr);
            if (!below(vh, target)) bad++;
        }
        if (skein && !bad) {
            sort_u32(seq[b], ns[b]); sort_u32(pip[b], np[b]);
            if (memcmp(seq[b], pip[b], ns[b] * sizeof(uint32_t))) bad++;
        }
    }
    const int ok = !bad && ns[0] + ns[1] > 0;
    fprintf(stdout, "  %-13s 2 queued batches: %d + %d hits (one at a time %d + %d)  %s\n",
            name, np[0], np[1], ns[0], ns[1], ok ? "OK" : "FAIL");
    return !ok;
}

// The same check for the kernels with a launch/collect pair that returns
// every hit (up to 8 a batch): odo, sha256d, scrypt. chk(nonce, ctx) is 1
// when the CPU hash of that nonce meets the target. Returns 1 on failure.
int dgb_selftest_pipe(const char *name, int thr,
                      int (*launch)(int, int, uint32_t, uint32_t),
                      int (*collect)(int, int, uint32_t *, int),
                      int (*chk)(uint32_t, void *), void *ctx,
                      uint32_t start, uint32_t batch)
{
    enum { CAP = 8 };
    uint32_t seq[2][CAP], pip[2][CAP];
    int ns[2] = { -1, -1 }, np[2] = { -1, -1 }, bad = 0;
    for (int b = 0; b < 2; b++) {            // one at a time
        if (launch(thr, 0, batch, start + b * batch) == 0)
            ns[b] = collect(thr, 0, seq[b], CAP);
    }
    for (int b = 0; b < 2; b++)              // both queued, then collected
        if (launch(thr, b, batch, start + b * batch) != 0) bad++;
    for (int b = 0; b < 2; b++)
        np[b] = collect(thr, b, pip[b], CAP);
    for (int b = 0; b < 2; b++) {
        if (ns[b] < 0 || np[b] < 0 || np[b] != ns[b]) { bad++; continue; }
        for (int k = 0; k < np[b]; k++) {
            if (pip[b][k] - (start + b * batch) >= batch) { bad++; continue; }
            if (!chk(pip[b][k], ctx)) bad++;
        }
        // a full result list may hold any 8 of the hits
        if (!bad && ns[b] < CAP) {
            sort_u32(seq[b], ns[b]); sort_u32(pip[b], np[b]);
            if (memcmp(seq[b], pip[b], ns[b] * sizeof(uint32_t))) bad++;
        }
    }
    const int ok = !bad && ns[0] + ns[1] > 0;
    fprintf(stdout, "  %-13s 2 queued batches: %d + %d hits (one at a time %d + %d)  %s\n",
            name, np[0], np[1], ns[0], ns[1], ok ? "OK" : "FAIL");
    return !ok;
}

// Device checks for GPU slot thr (CUDA device dev). Returns failures.
int dgb_ccminer_algos_selftest_device(int thr, int dev)
{
    int failures = 0;
    uint32_t hdr[20], target[8];
    for (int i = 0; i < 7; i++) target[i] = 0xffffffffu;
    target[7] = 0x000fffffu;   // ~1 hit per 4096 nonces
    g_thr = thr;

    const uint32_t batch = 1u << 14;
    const char *only = getenv("DGB_SELFTEST_ONLY");
    if (only && !strstr(only, "skein"))
        ;
    else {
    dgb_selftest_step("skein: init");
    if (dgb_skein_gpu_init(thr, dev, batch) == 0) {
        for (int i = 0; i < 20; i++) hdr[i] = grng();
        dgb_skein_gpu_set_block_80(thr, hdr);
        dgb_skein_gpu_set_target(thr, target);
        dgb_selftest_step("skein: scan");
        failures += run_scan("skein:", skein_scan, skein_cpu, hdr, target, batch, 8);
        dgb_selftest_step("skein: queued batches");
        failures += pipe_check("skein:", 1, skein_cpu, hdr, target, batch);
        dgb_selftest_step("skein: free");
        dgb_skein_gpu_free(thr);
    } else {
        fprintf(stdout, "  skein:   init FAIL\n");
        failures++;
    }
    }
    if (only && !strstr(only, "qubit"))
        return failures;

    dgb_selftest_step("qubit: init");
    if (dgb_qubit_gpu_init(thr, dev, batch) == 0) {
        // Every AES table layout (the miner picks the fastest per GPU).
        for (int aes = 0; aes < dgb_qubit_gpu_aes_count(thr); aes++) {
            char name[24];
            snprintf(name, sizeof(name), "qubit/%s:", dgb_qubit_aes_name(aes));
            for (int i = 0; i < 20; i++) hdr[i] = grng();
            char step[48];
            snprintf(step, sizeof(step), "qubit/%s: header upload", dgb_qubit_aes_name(aes));
            dgb_selftest_step(step);
            dgb_qubit_gpu_set_aes(thr, aes);
            dgb_qubit_gpu_set_block_80(thr, hdr);
            dgb_qubit_gpu_set_target(thr, target);
            snprintf(step, sizeof(step), "qubit/%s: scan", dgb_qubit_aes_name(aes));
            dgb_selftest_step(step);
            failures += run_scan(name, qubit_scan, qubit_cpu, hdr, target, batch, 8);
        }
        dgb_selftest_step("qubit: queued batches");
        failures += pipe_check("qubit:", 0, qubit_cpu, hdr, target, batch);
        dgb_qubit_gpu_set_aes(thr, 0);
        dgb_selftest_step("qubit: free");
        dgb_qubit_gpu_free(thr);
    } else {
        fprintf(stdout, "  qubit:   init FAIL\n");
        failures++;
    }
    return failures;
}
