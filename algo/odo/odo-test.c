// Self-contained odocrypt test vector. Exercises the CPU reference in
// algo/odo/odocrypt.cpp and, when available, the GPU kernel in
// gpu/odo/odocrypt_gpu.cu against a fixed 80-byte input + 32-bit key,
// printing the resulting 32-byte hash from each. An external odo
// implementation (e.g. DigiByte Core's) fed the same input + key
// should produce the identical hash — if it does, our port is correct.

#include <stdint.h>
#include <stdio.h>
#include <string.h>

extern void odo_hash_80_cpu(uint32_t key, const uint32_t data_be[20],
                            uint32_t out[8]);

#ifdef USE_CUDA
#include "gpu/odo/odocrypt_gpu.h"
void dgb_odo_gpu_set_header(const uint32_t header_be[20]);
void dgb_odo_gpu_hash_one(uint32_t nonce, uint32_t out[8]);
#endif

static void print_hash(const char *label, const uint32_t h[8])
{
    fprintf(stdout, "%s %08x %08x %08x %08x %08x %08x %08x %08x\n",
            label, h[0], h[1], h[2], h[3], h[4], h[5], h[6], h[7]);
}

void dgb_odo_run_test_vector(void)
{
    // Fixed 80-byte input: bytes 0x01, 0x02, ..., 0x50 as stored in an
    // LE uint32 array (matching how pdata is laid out on an LE host).
    // So data_le[0] = 0x04030201, data_le[1] = 0x08070605, etc.
    uint32_t data_le[20];
    for (int i = 0; i < 20; i++) {
        uint32_t b0 = (uint32_t)(4*i + 1);
        uint32_t b1 = (uint32_t)(4*i + 2);
        uint32_t b2 = (uint32_t)(4*i + 3);
        uint32_t b3 = (uint32_t)(4*i + 4);
        data_le[i] = b0 | (b1 << 8) | (b2 << 16) | (b3 << 24);
    }

    // Fixed key: Apr 5, 2026 00:00:00 UTC floored to day boundary.
    uint32_t key = 0x68e17100u;  // 1,759,449,600 seconds since epoch

    fprintf(stdout, "=== dgbminergpu odocrypt test vector ===\n");
    fprintf(stdout, "key:  0x%08x\n", key);
    fprintf(stdout, "data: ");
    for (int i = 0; i < 80; i++)
        fprintf(stdout, "%02x", (uint8_t)((data_le[i/4] >> ((i%4)*8)) & 0xff));
    fprintf(stdout, "\n");

    // The GPU hash_one kernel puts `nonce` in bytes 76..79 of cipher,
    // overwriting whatever was at data_le[19]. For an apples-to-apples
    // CPU compare we must do the same: zero out word 19 since we call
    // hash_one(nonce=0).
    uint32_t data_le_n0[20];
    memcpy(data_le_n0, data_le, sizeof(data_le_n0));
    data_le_n0[19] = 0;
    uint32_t cpu_hash[8];
    odo_hash_80_cpu(key, data_le_n0, cpu_hash);
    print_hash("CPU:", cpu_hash);

    // Diff-check dgb_odo_build_tables vs OdoCrypt's own constructor.
    {
        extern void odo_snapshot_cpu_tables(uint32_t key, struct DgbOdoTables *out);
        struct DgbOdoTables mine, theirs;
        dgb_odo_build_tables(&mine, key);
        odo_snapshot_cpu_tables(key, &theirs);
        int diff = memcmp(&mine, &theirs, sizeof(mine));
        if (diff == 0) {
            fprintf(stdout, "my builder vs OdoCrypt: identical\n");
        } else {
            fprintf(stdout, "my builder vs OdoCrypt: DIFFERENT (!!)\n");
            const uint8_t *a = (const uint8_t*)&mine;
            const uint8_t *b = (const uint8_t*)&theirs;
            for (size_t i = 0; i < sizeof(mine); i++) {
                if (a[i] != b[i]) {
                    fprintf(stdout, "  first diff at byte %zu: mine=0x%02x theirs=0x%02x\n",
                            i, a[i], b[i]);
                    // Print surrounding 16 bytes of both for context.
                    size_t start = i > 8 ? i - 8 : 0;
                    fprintf(stdout, "  mine[%zu..]:", start);
                    for (int k = 0; k < 16 && start + k < sizeof(mine); k++)
                        fprintf(stdout, " %02x", a[start+k]);
                    fprintf(stdout, "\n  theirs[%zu..]:", start);
                    for (int k = 0; k < 16 && start + k < sizeof(mine); k++)
                        fprintf(stdout, " %02x", b[start+k]);
                    fprintf(stdout, "\n");
                    break;
                }
            }
        }
    }

#ifdef USE_CUDA
    // GPU path uses the LE-canonical layout, so feed data_le directly.
    // Requires the OdoCrypt tables for `key` to be on the device first.
    // Bind this thread to device 0 before any cuda* calls.
    {
        extern int cudaSetDevice(int);
        int rc = cudaSetDevice(0);
        fprintf(stdout, "cudaSetDevice(0) rc=%d\n", rc);
    }
    DgbOdoTables tables;
    dgb_odo_build_tables(&tables, key);

    // Size sanity check — host and device structs must be byte-identical.
    size_t host_sz = sizeof(DgbOdoTables);
    size_t dev_sz  = dgb_odo_gpu_tables_sizeof();
    fprintf(stdout, "sizeof(tables) host=%zu device=%zu %s\n",
            host_sz, dev_sz, (host_sz == dev_sz) ? "OK" : "MISMATCH (!!)");

    dgb_odo_gpu_set_tables(&tables, host_sz);

    // Read back to confirm upload is bit-exact.
    DgbOdoTables readback;
    memset(&readback, 0xee, sizeof(readback));
    dgb_odo_gpu_readback_tables(&readback, host_sz);
    int tdiff = memcmp(&tables, &readback, host_sz);
    fprintf(stdout, "__constant__ readback: %s\n",
            (tdiff == 0) ? "identical to host tables"
                         : "DIFFERENT from host tables (!!)");
    if (tdiff != 0) {
        // Find first differing byte.
        const uint8_t *a = (const uint8_t*)&tables;
        const uint8_t *b = (const uint8_t*)&readback;
        for (size_t i = 0; i < host_sz; i++) {
            if (a[i] != b[i]) {
                fprintf(stdout, "  first diff at byte %zu: host=0x%02x dev=0x%02x\n",
                        i, a[i], b[i]);
                break;
            }
        }
    }

    dgb_odo_gpu_set_header(data_le);

    // Stage 1 diagnostic: compare OdoCrypt-only outputs (no Keccak).
    {
        extern void odo_encrypt_only_cpu(uint32_t key, const unsigned char in80[80],
                                         unsigned char out80[80]);
        unsigned char in80[80];
        for (int i = 0; i < 80; i++)
            in80[i] = (unsigned char)((data_le[i/4] >> ((i%4)*8)) & 0xff);
        unsigned char cpu_enc[80], gpu_enc[80];
        odo_encrypt_only_cpu(key, in80, cpu_enc);
        dgb_odo_gpu_encrypt_only(in80, gpu_enc);
        int enc_diff = memcmp(cpu_enc, gpu_enc, 80);
        fprintf(stdout, "OdoCrypt only (CPU vs GPU): %s\n",
                (enc_diff == 0) ? "match" : "DIFFER (!!)");
        if (enc_diff != 0) {
            for (size_t i = 0; i < 80; i++) {
                if (cpu_enc[i] != gpu_enc[i]) {
                    fprintf(stdout, "  first diff at byte %zu: cpu=0x%02x gpu=0x%02x\n",
                            i, cpu_enc[i], gpu_enc[i]);
                    break;
                }
            }
            fprintf(stdout, "  cpu_enc: ");
            for (int i = 0; i < 16; i++) fprintf(stdout, "%02x", cpu_enc[i]);
            fprintf(stdout, "\n  gpu_enc: ");
            for (int i = 0; i < 16; i++) fprintf(stdout, "%02x", gpu_enc[i]);
            fprintf(stdout, "\n");
        }
    }

    // Stage 2 diagnostic: compare Keccak-P-800 only.
    {
        extern void odo_keccak_only_cpu(const unsigned char in100[100],
                                        unsigned char out100[100]);
        unsigned char state_in[100];
        for (int i = 0; i < 100; i++) state_in[i] = (unsigned char)i;
        unsigned char cpu_k[100], gpu_k[100];
        odo_keccak_only_cpu(state_in, cpu_k);
        dgb_odo_gpu_keccak_only(state_in, gpu_k);
        int kdiff = memcmp(cpu_k, gpu_k, 100);
        fprintf(stdout, "Keccak-P-800 only (CPU vs GPU): %s\n",
                (kdiff == 0) ? "match" : "DIFFER (!!)");
        if (kdiff != 0) {
            for (size_t i = 0; i < 100; i++) {
                if (cpu_k[i] != gpu_k[i]) {
                    fprintf(stdout, "  first diff at byte %zu: cpu=0x%02x gpu=0x%02x\n",
                            i, cpu_k[i], gpu_k[i]);
                    break;
                }
            }
            fprintf(stdout, "  cpu_k: ");
            for (int i = 0; i < 32; i++) fprintf(stdout, "%02x", cpu_k[i]);
            fprintf(stdout, "\n  gpu_k: ");
            for (int i = 0; i < 32; i++) fprintf(stdout, "%02x", gpu_k[i]);
            fprintf(stdout, "\n");
        }
    }

    uint32_t gpu_hash[8];
    dgb_odo_gpu_hash_one(0u, gpu_hash);
    print_hash("GPU:", gpu_hash);

    int match = 1;
    for (int i = 0; i < 8; i++) if (cpu_hash[i] != gpu_hash[i]) match = 0;
    fprintf(stdout, "CPU == GPU: %s\n", match ? "YES" : "NO (!!)");
#else
    fprintf(stdout, "GPU:  (CUDA not built in)\n");
#endif
    fprintf(stdout, "========================================\n");
}
