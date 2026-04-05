// GPU scanhash for odocrypt. Follows the CPU reference in algo/odo/odo.cpp,
// porting the per-nonce loop to CUDA. The OdoCrypt key depends on
// work->data[17] (ntime); when it changes we rebuild the tables and
// re-upload them to the device.

#include "algo-gate-api.h"
#include "gpu/odo/odocrypt_gpu.h"

#include <string.h>
#include <stdint.h>

extern int gpu_device_for_thread(int thr_id);
extern void odo_hash_80_cpu(uint32_t key, const uint32_t data_be[20],
                            uint32_t out[8]);

// Matches the CPU reference's OdoShapechangeInterval (1 day).
#define DGB_ODO_INTERVAL (1u * 24u * 60u * 60u)

#define DGB_ODO_THROUGHPUT (1u << 19)  // 512K nonces/scan — tune later

static int            g_inited[16] = { 0 };
static uint32_t       g_cur_key[16] = { 0 };
static int            g_key_valid[16] = { 0 };
static DgbOdoTables   g_tables;

static inline uint32_t odo_key_for(uint32_t ntime)
{
    return ntime - (ntime % DGB_ODO_INTERVAL);
}

int scanhash_odo_gpu(struct work *work, uint32_t max_nonce,
                     uint64_t *hashes_done, struct thr_info *mythr)
{
    uint32_t *pdata   = work->data;
    uint32_t *ptarget = work->target;
    const uint32_t first_nonce = pdata[19];
    uint32_t n = first_nonce;
    int thr_id = mythr->id;

    if (!g_inited[thr_id]) {
        int device_id = gpu_device_for_thread(thr_id);
        if (device_id < 0) { *hashes_done = 0; return 0; }
        if (dgb_odo_gpu_init(thr_id, device_id) != 0) {
            *hashes_done = 0;
            return 0;
        }
        g_inited[thr_id] = 1;
    }

    // Upload raw pdata; the GPU kernel treats each word as big-endian
    // when packing bytes, matching the CPU reference's
    // (bswap_32 + memcpy) layout exactly. For the key derivation we
    // still need the bswapped ntime value (same as data[17] on CPU).
    uint32_t ntime_be = pdata[17];
    ntime_be = ((ntime_be & 0xffu) << 24) | ((ntime_be & 0xff00u) << 8) |
               ((ntime_be & 0xff0000u) >> 8) | ((ntime_be & 0xff000000u) >> 24);
    uint32_t key = odo_key_for(ntime_be);
    if (!g_key_valid[thr_id] || g_cur_key[thr_id] != key) {
        dgb_odo_build_tables(&g_tables, key);
        dgb_odo_gpu_set_tables(&g_tables, sizeof(g_tables));
        g_cur_key[thr_id] = key;
        g_key_valid[thr_id] = 1;
    }

    dgb_odo_gpu_set_header(pdata);
    dgb_odo_gpu_set_target(ptarget);

    // One-shot GPU vs CPU hash parity check — uses nonce=0 and prints the
    // first 8 bytes of each. If they don't match, the kernel has a bug.
    // Logged via applog once on first call of this thread.
    {
        static int g_parity_logged[16] = { 0 };
        if (!g_parity_logged[thr_id]) {
            g_parity_logged[thr_id] = 1;
            // CPU reference for nonce 0 — construct bswapped data[] as
            // the CPU scanhash does internally.
            uint32_t check_hdr[20];
            for (int i = 0; i < 20; i++) {
                uint32_t w = (i == 19) ? 0u : pdata[i];
                check_hdr[i] = ((w & 0xffu) << 24) | ((w & 0xff00u) << 8) |
                               ((w & 0xff0000u) >> 8) | ((w & 0xff000000u) >> 24);
            }
            uint32_t cpu_hash[8];
            odo_hash_80_cpu(key, check_hdr, cpu_hash);
            uint32_t gpu_hash[8];
            dgb_odo_gpu_hash_one(0, gpu_hash);
            applog(LOG_INFO, "[odo-gpu] CPU h(n=0)= %08x %08x %08x %08x %08x %08x %08x %08x",
                   cpu_hash[0], cpu_hash[1], cpu_hash[2], cpu_hash[3],
                   cpu_hash[4], cpu_hash[5], cpu_hash[6], cpu_hash[7]);
            applog(LOG_INFO, "[odo-gpu] GPU h(n=0)= %08x %08x %08x %08x %08x %08x %08x %08x",
                   gpu_hash[0], gpu_hash[1], gpu_hash[2], gpu_hash[3],
                   gpu_hash[4], gpu_hash[5], gpu_hash[6], gpu_hash[7]);
            applog(LOG_INFO, "[odo-gpu] target   = %08x %08x %08x %08x %08x %08x %08x %08x",
                   ptarget[0], ptarget[1], ptarget[2], ptarget[3],
                   ptarget[4], ptarget[5], ptarget[6], ptarget[7]);
        }
    }

    do {
        uint32_t throughput = DGB_ODO_THROUGHPUT;
        if ((uint64_t)n + throughput > max_nonce)
            throughput = max_nonce - n;

        uint32_t resNonces[2] = { UINT32_MAX, UINT32_MAX };
        dgb_odo_gpu_scan(thr_id, throughput, n, resNonces);

        *hashes_done = n - first_nonce + throughput;

        for (int k = 0; k < 2; k++) {
            if (resNonces[k] == UINT32_MAX) continue;
            // CPU verify: build the bswapped 20-word buffer the CPU
            // reference expects (data[i] = bswap_32(pdata[i]) with
            // data[19] = bswap_32(winning_nonce)).
            uint32_t verify_hdr[20];
            for (int i = 0; i < 20; i++) {
                uint32_t w = (i == 19) ? resNonces[k] : pdata[i];
                verify_hdr[i] = ((w & 0xffu) << 24) | ((w & 0xff00u) << 8) |
                                ((w & 0xff0000u) >> 8) | ((w & 0xff000000u) >> 24);
            }
            uint32_t vhash[8];
            odo_hash_80_cpu(key, verify_hdr, vhash);
            if (vhash[7] <= ptarget[7] && fulltest(vhash, ptarget)) {
                pdata[19] = resNonces[k];
                submit_solution(work, vhash, mythr);
            }
        }

        n += throughput;

    } while (n < max_nonce && !work_restart[thr_id].restart);

    *hashes_done = n - first_nonce;
    pdata[19] = n;
    return 0;
}
