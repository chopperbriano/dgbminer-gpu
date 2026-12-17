// --odo-test: self-check of the odocrypt implementation.
//
//  1. Key derivation (mainnet 10-day / testnet 1-day interval).
//  2. Host table builder vs the OdoCrypt constructor.
//  3. The GPU kernel's hash code, run on the host (dgb_odo_hash_emul),
//     vs the CPU reference for many random headers and keys. Needs no GPU.
//  4. If a CUDA device is present: device hash vs CPU, and a mining-kernel
//     scan with an easy target where every returned nonce is re-hashed on
//     the CPU.

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gpu/odo/odocrypt_gpu.h"

extern void odo_hash_80_cpu(uint32_t key, const uint32_t data_be[20],
                            uint32_t out[8]);
extern double gpu_now_ms(void);
extern void odo_snapshot_cpu_tables(uint32_t key, struct DgbOdoTables *out);
extern int opt_testnet;

static uint32_t rng_state = 0x12345678u;
static uint32_t rng(void)
{
    rng_state ^= rng_state << 13;
    rng_state ^= rng_state >> 17;
    rng_state ^= rng_state << 5;
    return rng_state;
}

static uint32_t odo_t_swab(uint32_t x)
{
    return (x << 24) | ((x << 8) & 0x00ff0000u) | ((x >> 8) & 0x0000ff00u) | (x >> 24);
}

static void print_hash(const char *label, const uint32_t h[8])
{
    fprintf(stdout, "  %s %08x %08x %08x %08x %08x %08x %08x %08x\n",
            label, h[0], h[1], h[2], h[3], h[4], h[5], h[6], h[7]);
}

static int hash_le_target(const uint32_t h[8], const uint32_t t[8])
{
    for (int i = 7; i >= 0; i--) {
        if (h[i] > t[i]) return 0;
        if (h[i] < t[i]) return 1;
    }
    return 1;
}

static DgbOdoTables tables_a, tables_b;

int dgb_odo_selftest(void)
{
    int failures = 0;
    fprintf(stdout, "--- odo ---\n");

    // 1. Key derivation.
    {
        const int saved = opt_testnet;
        const uint32_t ntime = 1765584000u + 12345u;
        opt_testnet = 0;
        uint32_t k_main = dgb_odo_key(ntime);
        opt_testnet = 1;
        uint32_t k_test = dgb_odo_key(ntime);
        opt_testnet = saved;
        int ok = (k_main % 864000u == 0) && (k_test % 86400u == 0) &&
                 k_main <= ntime && ntime - k_main < 864000u &&
                 k_test <= ntime && ntime - k_test < 86400u;
        fprintf(stdout, "[1] key(ntime=%u): mainnet=%u testnet=%u  %s\n",
                ntime, k_main, k_test, ok ? "OK" : "FAIL");
        failures += !ok;
    }

    // 2. Table builder vs OdoCrypt.
    {
        const uint32_t key = 1765584000u;
        dgb_odo_build_tables(&tables_a, key);
        odo_snapshot_cpu_tables(key, &tables_b);
        int ok = memcmp(&tables_a, &tables_b, sizeof(tables_a)) == 0;
        fprintf(stdout, "[2] table builder vs OdoCrypt: %s\n", ok ? "identical" : "DIFFERENT");
        failures += !ok;
    }

#ifdef USE_CUDA
    // 3. GPU hash code on the host vs CPU reference.
    {
        const int N = 48;
        int match = 0;
        uint32_t key = 0;
        for (int c = 0; c < N; c++) {
            uint32_t hdr[20], cpu_h[8], emu_h[8];
            if (c % 8 == 0) {   // new key every 8 cases
                key = (rng() % 4000u) * 864000u;
                dgb_odo_build_tables(&tables_a, key);
            }
            for (int i = 0; i < 20; i++) hdr[i] = rng();
            odo_hash_80_cpu(key, hdr, cpu_h);
            dgb_odo_hash_emul(&tables_a, hdr, emu_h);
            if (memcmp(cpu_h, emu_h, sizeof(cpu_h)) == 0) match++;
            else if (match == c) {
                fprintf(stdout, "  first mismatch, case %d key %u:\n", c, key);
                print_hash("cpu:", cpu_h);
                print_hash("emu:", emu_h);
            }
        }
        fprintf(stdout, "[3] GPU hash code (host-emulated) vs CPU: %d/%d match  %s\n",
                match, N, match == N ? "OK" : "FAIL");
        failures += (match != N);
    }

    // 4. The per-epoch kernel source: every placeholder is found and
    //    replaced. DGB_ODO_PTX_DUMP=<file> writes the result for ptxas.
    {
        const int r = dgb_odo_spec_ptx_check(&tables_a, getenv("DGB_ODO_PTX_DUMP"));
        fprintf(stdout, "[4] epoch kernel PTX: %d values written  %s\n",
                r, r == DGB_ODO_SPEC_VALUES ? "OK" : "FAIL");
        failures += (r != DGB_ODO_SPEC_VALUES);
    }

#else
    fprintf(stdout, "[3] CUDA not built in: GPU checks skipped\n");
#endif

    return failures;
}

#ifdef USE_CUDA
extern int dgb_selftest_pipe(const char *name, int thr,
                             int (*launch)(int, int, uint32_t, uint32_t),
                             int (*collect)(int, int, uint32_t *, int),
                             int (*chk)(uint32_t, void *), void *ctx,
                             uint32_t start, uint32_t batch);

typedef struct { const uint32_t *hdr; const uint32_t *target; uint32_t key; } OdoPipeCtx;
static int odo_pipe_chk(uint32_t nonce, void *p)
{
    OdoPipeCtx *c = (OdoPipeCtx *)p;
    uint32_t h[20], vh[8];
    memcpy(h, c->hdr, sizeof(h));
    h[19] = odo_t_swab(nonce);
    odo_hash_80_cpu(c->key, h, vh);
    return hash_le_target(vh, c->target);
}

// Device checks for GPU slot thr (CUDA device dev). Returns failures.
int dgb_odo_selftest_device(int thr, int dev)
{
    int failures = 0;
    if (dgb_odo_gpu_init(thr, dev) != 0) {
        fprintf(stdout, "  odo:     init FAIL\n");
        return 1;
    }
    const uint32_t key = 1765584000u;
    uint32_t hdr[20];
    for (int i = 0; i < 20; i++) hdr[i] = rng();
    if (dgb_odo_gpu_set_key(thr, key) < 0) {
        fprintf(stdout, "  odo:     table upload FAIL\n");
        dgb_odo_gpu_free(thr);
        return 1;
    }
    dgb_odo_gpu_set_header(thr, hdr);

    // Easy target: about 1 hit per 4096 nonces.
    uint32_t target[8];
    for (int i = 0; i < 7; i++) target[i] = 0xffffffffu;
    target[7] = 0x000fffffu;
    dgb_odo_gpu_set_target(thr, target);

    // A pool-shaped target: what difficulty 0.01 gives (word 7 small, words
    // 4-6 zero). The GPU must return exactly the nonces the CPU finds; a
    // compare that does not accept on "word 7 below target" finds none.
    uint32_t pool_t[8] = { 0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu,
                           0, 0, 0, 0x003fffffu };
    const uint32_t pool_start = 5000u;
    uint32_t pool_n = 0;
    uint32_t cpu_hits[16];
    int ncpu = 0;
    // About one hit per 1024 nonces: scan until the CPU has 2 (or 64K).
    for (uint32_t n = pool_start; ncpu < 2 && n < pool_start + 65536u; n++, pool_n++) {
        uint32_t h[20], vh[8];
        memcpy(h, hdr, sizeof(h));
        h[19] = odo_t_swab(n);
        odo_hash_80_cpu(key, h, vh);
        if (hash_le_target(vh, pool_t) && ncpu < 16) cpu_hits[ncpu++] = n;
    }

    // Every kernel the miner may pick: generic, and the per-epoch ones the
    // driver compiled for this key.
    static const char *const name[3] = { "generic ", "epoch   ", "epoch-mh" };
    for (int kind = 0; kind < 3; kind++) {
        if (!dgb_odo_gpu_kind_available(thr, kind)) {
            fprintf(stdout, "  odo/%s: not built (the driver could not compile it)\n",
                    name[kind]);
            continue;
        }
        dgb_odo_gpu_spec_enable(thr, kind);
        int dev_ok = 1;
        for (uint32_t nonce = 0; nonce < 4; nonce++) {
            uint32_t h[20], cpu_h[8], gpu_h[8];
            memcpy(h, hdr, sizeof(h));
            h[19] = odo_t_swab(nonce * 0x01010101u + 7);
            odo_hash_80_cpu(key, h, cpu_h);
            if (dgb_odo_gpu_hash_one(thr, nonce * 0x01010101u + 7, gpu_h) != 0 ||
                memcmp(cpu_h, gpu_h, sizeof(cpu_h)) != 0) {
                dev_ok = 0;
                print_hash("cpu:", cpu_h);
                print_hash("gpu:", gpu_h);
            }
        }
        uint32_t found[8];
        int nf = dgb_odo_gpu_scan(thr, 1u << 16, 1000u, found, 8);
        int good = 0;
        for (int k = 0; k < nf; k++) {
            uint32_t h[20], vh[8];
            memcpy(h, hdr, sizeof(h));
            h[19] = odo_t_swab(found[k]);
            odo_hash_80_cpu(key, h, vh);
            good += hash_le_target(vh, target);
        }
        const int scan_ok = nf > 0 && good == nf;

        dgb_odo_gpu_set_target(thr, pool_t);
        uint32_t pf[8];
        int np = dgb_odo_gpu_scan(thr, pool_n, pool_start, pf, 8);
        dgb_odo_gpu_set_target(thr, target);
        int pmatch = 0;
        for (int k = 0; k < np; k++)
            for (int c = 0; c < ncpu; c++)
                if (pf[k] == cpu_hits[c]) { pmatch++; break; }
        const int want = ncpu < 8 ? ncpu : 8;
        const int pool_ok = ncpu > 0 && np == want && pmatch == np;

        fprintf(stdout, "  odo/%s: device hash vs CPU %s, mining kernel: %d nonces returned, "
                "%d pass CPU check, pool target %d/%d  %s\n", name[kind],
                dev_ok ? "OK" : "FAIL", nf, good, pmatch, ncpu,
                dev_ok && scan_ok && pool_ok ? "OK" : "FAIL");
        failures += !(dev_ok && scan_ok && pool_ok);

        static const char *const pname[3] = { "odo/generic:", "odo/epoch:", "odo/epoch-mh:" };
        const char *nm = pname[kind];
        OdoPipeCtx pc = { hdr, target, key };
        failures += dgb_selftest_pipe(nm, thr, dgb_odo_gpu_launch, dgb_odo_gpu_collect,
                                      odo_pipe_chk, &pc, 200000u, 1u << 14);
    }

    // The next epoch, built on a background thread while this one is
    // loaded, then a switch to it and back, as at a key change where pool
    // jobs flip between the two keys. Both must hash like the CPU without
    // another build (set_key returns 1: held).
    {
        dgb_odo_gpu_spec_enable(thr, DGB_ODO_EPOCH);
        const uint32_t key2 = key + dgb_odo_interval();
        const double t0 = gpu_now_ms();
        const int started = dgb_odo_gpu_prepare_key(thr, key2);
        const double t_prep = gpu_now_ms() - t0;
        const int held2 = dgb_odo_gpu_set_key(thr, key2);
        const int spec2 = dgb_odo_gpu_specialized(thr);
        dgb_odo_gpu_set_header(thr, hdr);
        const int held1 = dgb_odo_gpu_set_key(thr, key);
        dgb_odo_gpu_set_header(thr, hdr);
        int ok = started == 1 && held2 == 1 && held1 == 1;
        // check both keys, ending on key2
        const uint32_t keys[3] = { key, key2, 0 };
        for (int i = 0; i < 2; i++) {
            if (i == 1) { ok &= dgb_odo_gpu_set_key(thr, key2) == 1; dgb_odo_gpu_set_header(thr, hdr); }
            uint32_t h[20], cpu_h[8], gpu_h[8];
            memcpy(h, hdr, sizeof(h));
            h[19] = odo_t_swab(12345u);
            odo_hash_80_cpu(keys[i], h, cpu_h);
            if (dgb_odo_gpu_hash_one(thr, 12345u, gpu_h) != 0 || memcmp(cpu_h, gpu_h, 32) != 0) {
                ok = 0;
                print_hash("cpu:", cpu_h);
                print_hash("gpu:", gpu_h);
            }
        }
        fprintf(stdout, "  odo/next epoch: built in the background (%s kernel, start took %.1f ms), "
                "switch there and back without a rebuild, hashes match CPU  %s\n",
                spec2 ? "epoch" : "generic", t_prep, ok ? "OK" : "FAIL");
        failures += !ok;
    }
    dgb_odo_gpu_free(thr);
    return failures;
}
#endif
