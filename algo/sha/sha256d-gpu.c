// GPU scanhash for sha256d. Calls into gpu/sha256/sha256d_gpu.cu.

#include "algo-gate-api.h"
#include "gpu/sha256/sha256d_gpu.h"
#include "algo/sha/sha256-hash.h"

#include <string.h>
#include <stdint.h>

extern int gpu_device_for_thread(int thr_id);

#define SHA_MAX_THR 16

// Host-side verify: double-SHA256(80-byte header).
void sha256d_verify_cpu(uint32_t *out, const uint32_t *in80)
{
    uint32_t tmp[8];
    sha256_full(tmp, (const unsigned char*)in80, 80);
    sha256_full(out, (const unsigned char*)tmp, 32);
}

// sha256d is ~60x cheaper per nonce than odo, so it uses a batch 4x
// (2 intensity steps) larger than --gpu-intensity to keep launch overhead
// negligible.
static uint32_t sha256d_batch_size(int thr_id)
{
    int n = gpu_intensity_for(thr_id) + 2;
    if (n < 8)  n = 8;
    if (n > 28) n = 28;
    return 1u << n;
}

// Largest adaptive batch; no sha256d buffer scales with the batch size.
#define SHA_AUTO_MAX (1u << 30)

static int g_inited[SHA_MAX_THR];

// Pause: give the GPU's memory back (gate->gpu_release).
void sha256d_gpu_release(int thr_id)
{
    if (thr_id < 0 || thr_id >= SHA_MAX_THR || !g_inited[thr_id]) return;
    dgb_sha256d_gpu_free(thr_id);
    g_inited[thr_id] = 0;
}

int scanhash_sha256d_gpu(struct work *work, uint32_t max_nonce,
                         uint64_t *hashes_done, struct thr_info *mythr)
{
    uint32_t *pdata   = work->data;
    uint32_t *ptarget = work->target;
    const uint32_t first_nonce = pdata[19];
    uint32_t n = first_nonce;
    const int thr_id = mythr->id;

    *hashes_done = 0;
    if (thr_id < 0 || thr_id >= SHA_MAX_THR) return 0;

    if (!g_inited[thr_id]) {
        int device_id = gpu_device_for_thread(thr_id);
        if (device_id < 0 || dgb_sha256d_gpu_init(thr_id, device_id) != 0) {
            dgb_sha256d_gpu_free(thr_id);
            gpu_worker_failed(thr_id, "sha256d init failed");
            return 0;
        }
        g_inited[thr_id] = 1;
    }

    uint32_t endiandata[20];
    for (int i = 0; i < 20; i++)
        be32enc(&endiandata[i], pdata[i]);
    dgb_sha256d_gpu_set_block_80(thr_id, endiandata, ptarget);

    do {
        uint32_t throughput = gpu_batch_next(thr_id, sha256d_batch_size(thr_id), SHA_AUTO_MAX);
        if ((uint64_t)n + throughput > max_nonce)
            throughput = max_nonce - n;
        if (throughput == 0) break;

        uint32_t found[8];
        const double t0 = gpu_now_ms();
        int nfound = dgb_sha256d_gpu_scan(thr_id, throughput, n, found, 8);
        gpu_batch_record(thr_id, throughput, gpu_now_ms() - t0, SHA_AUTO_MAX);
        if (nfound < 0) {
            dgb_sha256d_gpu_free(thr_id);
            g_inited[thr_id] = 0;
            gpu_worker_failed(thr_id, "sha256d kernel failed");
            break;
        }
        gpu_worker_ok(thr_id);
        for (int k = 0; k < nfound; k++) {
            uint32_t vhash[8];
            endiandata[19] = swab32(found[k]);
            sha256d_verify_cpu(vhash, endiandata);
            if (valid_hash(vhash, ptarget)) {
                pdata[19] = found[k];
                submit_solution(work, vhash, mythr);
            }
        }
        n += throughput;
    } while (n < max_nonce && !work_restart[thr_id].restart);

    *hashes_done = n - first_nonce;
    pdata[19] = n;
    return 0;
}
