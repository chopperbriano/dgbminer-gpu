// GPU scanhash for scrypt (N = opt_param_n, default 1024; r = p = 1).
// Calls into gpu/scrypt/scrypt_gpu.cu. Candidates are re-hashed with the
// scalar CPU reference before submission.

#include "algo-gate-api.h"
#include "gpu/scrypt/scrypt_gpu.h"

#include <string.h>
#include <stdint.h>

extern int gpu_device_for_thread(int thr_id);

#define SC_MAX_THR 16
static int g_inited[SC_MAX_THR];

// Pause: give the GPU's memory back (gate->gpu_release). scrypt holds most
// of the card's VRAM, so this matters for gaming while paused.
void scrypt_gpu_release(int thr_id)
{
    if (thr_id < 0 || thr_id >= SC_MAX_THR || !g_inited[thr_id]) return;
    dgb_scrypt_gpu_free(thr_id);
    g_inited[thr_id] = 0;
}

int scanhash_scrypt_gpu(struct work *work, uint32_t max_nonce,
                        uint64_t *hashes_done, struct thr_info *mythr)
{
    uint32_t *pdata   = work->data;
    uint32_t *ptarget = work->target;
    const uint32_t first_nonce = pdata[19];
    uint32_t n = first_nonce;
    const int thr_id = mythr->id;
    const uint32_t N = opt_param_n ? (uint32_t)opt_param_n : 1024u;

    *hashes_done = 0;
    if (thr_id < 0 || thr_id >= SC_MAX_THR) return 0;

    if (!g_inited[thr_id]) {
        int device_id = gpu_device_for_thread(thr_id);
        // --gpu-intensity caps the batch: 2^(intensity-5) hashes, which is
        // 65536 at the default; the VRAM/occupancy sizing usually wins.
        int cap_log = gpu_intensity_for(thr_id) - 5;
        if (cap_log < 8)  cap_log = 8;
        if (cap_log > 22) cap_log = 22;
        char desc[128] = { 0 };
        if (device_id < 0 ||
            dgb_scrypt_gpu_init(thr_id, device_id, N, 1u << cap_log, desc, sizeof(desc)) != 0) {
            dgb_scrypt_gpu_free(thr_id);
            gpu_worker_failed(thr_id, "scrypt init failed (out of GPU memory?)");
            return 0;
        }
        applog(LOG_INFO, "GPU #%d: scrypt N=%u, %s", thr_id, N, desc);
        g_inited[thr_id] = 1;
    }

    dgb_scrypt_gpu_set_block_80(thr_id, pdata, ptarget);

    const uint32_t batch = dgb_scrypt_gpu_batch(thr_id);
    do {
        uint32_t throughput = batch;
        if ((uint64_t)n + throughput > max_nonce)
            throughput = max_nonce - n;
        if (throughput == 0) break;

        uint32_t found[8];
        int nfound = dgb_scrypt_gpu_scan(thr_id, throughput, n, found, 8);
        if (nfound < 0) {
            dgb_scrypt_gpu_free(thr_id);
            g_inited[thr_id] = 0;
            gpu_worker_failed(thr_id, "scrypt kernel failed");
            break;
        }
        gpu_worker_ok(thr_id);
        for (int k = 0; k < nfound; k++) {
            uint32_t hdr[20], vhash[8];
            memcpy(hdr, pdata, 80);
            hdr[19] = found[k];
            dgb_scrypt_ref_header(hdr, N, vhash);
            if (valid_hash(vhash, ptarget)) {
                pdata[19] = found[k];
                submit_solution(work, vhash, mythr);
            } else if (!opt_benchmark) {
                applog(LOG_WARNING, "GPU #%d: scrypt nonce %08x failed CPU check",
                       thr_id, found[k]);
            }
        }
        n += throughput;
    } while (n < max_nonce && !work_restart[thr_id].restart);

    *hashes_done = n - first_nonce;
    pdata[19] = n;
    return 0;
}
