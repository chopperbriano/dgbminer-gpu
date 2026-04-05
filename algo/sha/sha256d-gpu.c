// GPU scanhash for sha256d. Matches our algo-gate signature and calls
// into dgb_sha256d_gpu_* from gpu/sha256/sha256d_gpu.cu.

#include "algo-gate-api.h"
#include "gpu/sha256/sha256d_gpu.h"
#include "algo/sha/sha256-hash.h"

extern int gpu_device_for_thread(int thr_id);

#include <string.h>
#include <stdint.h>

// Host-side verify: double-SHA256(80-byte header).
static void sha256d_verify_cpu(uint32_t *out, const uint32_t *in80)
{
    uint32_t tmp[8];
    sha256_full(tmp, (const unsigned char*)in80, 80);
    sha256_full(out, (const unsigned char*)tmp, 32);
}

// sha256d is FAST — 32M nonces per scan.
#define DGB_SHA256D_THROUGHPUT (1U << 25)

static int g_inited[16] = { 0 };

int scanhash_sha256d_gpu(struct work *work, uint32_t max_nonce,
                         uint64_t *hashes_done, struct thr_info *mythr)
{
    uint32_t *pdata   = work->data;
    uint32_t *ptarget = work->target;
    const uint32_t first_nonce = pdata[19];
    uint32_t n = first_nonce;
    int thr_id = mythr->id;

    if (!g_inited[thr_id]) {
        int device_id = gpu_device_for_thread(thr_id);
        if (device_id < 0) {
            *hashes_done = 0;
            return 0;
        }
        if (dgb_sha256d_gpu_init(thr_id, device_id) != 0) {
            *hashes_done = 0;
            return 0;
        }
        g_inited[thr_id] = 1;
    }

    // Upload the header (big-endian) and the target.
    uint32_t endiandata[20];
    for (int i = 0; i < 20; i++)
        be32enc(&endiandata[i], pdata[i]);
    dgb_sha256d_gpu_set_block_80(thr_id, endiandata, ptarget);

    do {
        uint32_t throughput = DGB_SHA256D_THROUGHPUT;
        if ((uint64_t)n + throughput > max_nonce)
            throughput = max_nonce - n;

        uint32_t resNonces[2] = { UINT32_MAX, UINT32_MAX };
        dgb_sha256d_gpu_scan(thr_id, throughput, n, resNonces);

        *hashes_done = n - first_nonce + throughput;

        if (resNonces[0] != UINT32_MAX) {
            uint32_t vhash[8];
            endiandata[19] = swab32(resNonces[0]);
            sha256d_verify_cpu(vhash, endiandata);
            if (vhash[7] <= ptarget[7] && fulltest(vhash, ptarget)) {
                pdata[19] = resNonces[0];
                submit_solution(work, vhash, mythr);
            }
        }
        if (resNonces[1] != UINT32_MAX) {
            uint32_t vhash[8];
            endiandata[19] = swab32(resNonces[1]);
            sha256d_verify_cpu(vhash, endiandata);
            if (vhash[7] <= ptarget[7] && fulltest(vhash, ptarget)) {
                pdata[19] = resNonces[1];
                submit_solution(work, vhash, mythr);
            }
        }

        n += throughput;

    } while (n < max_nonce && !work_restart[thr_id].restart);

    *hashes_done = n - first_nonce;
    pdata[19] = n;
    return 0;
}
