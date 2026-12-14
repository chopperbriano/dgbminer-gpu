// GPU scanhash for scrypt (N = opt_param_n, default 1024; r = p = 1).
// Calls into gpu/scrypt/scrypt_gpu.cu. Candidates are re-hashed with the
// scalar CPU reference before submission.

#include "algo-gate-api.h"
#include "gpu/scrypt/scrypt_gpu.h"

#include <string.h>
#include <stdint.h>
#include <stdlib.h>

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

// Does layout give the CPU's hashes? Hashes one batch through the check
// path and compares hash word 7 of 64 nonces, two in every lane position
// of a warp, spread over the whole batch.
static int scrypt_layout_ok(int thr_id, uint32_t N, const uint32_t pdata[20])
{
    const uint32_t batch = dgb_scrypt_gpu_batch(thr_id), start = 0x5c000000u;
    uint32_t *h7 = (uint32_t *)malloc((size_t)batch * 4);
    if (!h7) return 0;
    int ok = dgb_scrypt_gpu_check(thr_id, batch, start, h7) == (int)batch;
    for (uint32_t s = 0; ok && s < 64; s++) {
        uint32_t i = s * (batch / 64) + (s % 32);
        if (i >= batch) i = batch - 1 - (s % 32);
        uint32_t hdr[20], ref[8];
        memcpy(hdr, pdata, 80);
        hdr[19] = start + i;
        dgb_scrypt_ref_header(hdr, N, ref);
        ok = (ref[7] == h7[i]);
    }
    free(h7);
    return ok;
}

// Per GPU: check every scratchpad layout against the CPU, time the ones
// that pass over 3 batches, keep the fastest. DGB_SCRYPT_LAYOUT=thread|warp
// forces one. Returns 0, or -1 if no layout works.
static int scrypt_pick_layout(int thr_id, uint32_t N, const uint32_t pdata[20],
                              const uint32_t ptarget[8])
{
    const int forced = dgb_scrypt_layout_parse(getenv("DGB_SCRYPT_LAYOUT"));
    const uint32_t batch = dgb_scrypt_gpu_batch(thr_id);
    double best_rate = -1.;
    int best = -1;
    char line[96] = "";
    dgb_scrypt_gpu_set_block_80(thr_id, pdata, ptarget);
    for (int l = 0; l < DGB_SCRYPT_LAYOUTS; l++) {
        if (forced >= 0 && l != forced) continue;
        char part[32];
        if (dgb_scrypt_gpu_set_layout(thr_id, l) != 0) continue;
        if (!scrypt_layout_ok(thr_id, N, pdata)) {
            applog(LOG_WARNING, "GPU #%d: scrypt layout %s failed the CPU check, not used",
                   thr_id, dgb_scrypt_layout_name(l));
            snprintf(part, sizeof(part), "%s%s FAIL", *line ? ", " : "", dgb_scrypt_layout_name(l));
            strncat(line, part, sizeof(line) - strlen(line) - 1);
            continue;
        }
        double rate = 0.;
        if (forced < 0) {
            uint32_t found[8];
            dgb_scrypt_gpu_scan(thr_id, batch, 0, found, 8);   // warm-up
            const double t0 = gpu_now_ms();
            for (int r = 0; r < 3; r++) dgb_scrypt_gpu_scan(thr_id, batch, 0, found, 8);
            const double ms = gpu_now_ms() - t0;
            rate = ms > 0. ? 3. * batch / ms : 0.;   // kH/s
        }
        snprintf(part, sizeof(part), "%s%s %.0f", *line ? ", " : "", dgb_scrypt_layout_name(l), rate);
        strncat(line, part, sizeof(line) - strlen(line) - 1);
        if (rate > best_rate) { best_rate = rate; best = l; }
    }
    if (best < 0) return -1;
    dgb_scrypt_gpu_set_layout(thr_id, best);
    if (forced >= 0)
        applog(LOG_INFO, "GPU #%d: scrypt layout %s (DGB_SCRYPT_LAYOUT)", thr_id,
               dgb_scrypt_layout_name(best));
    else
        applog(LOG_INFO, "GPU #%d: scrypt layout %s (kH/s: %s)", thr_id,
               dgb_scrypt_layout_name(best), line);
    return best;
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
        dgb_scrypt_gpu_prefer_layout(thr_id,
                                     dgb_scrypt_layout_parse(getenv("DGB_SCRYPT_LAYOUT")));
        if (device_id < 0 ||
            dgb_scrypt_gpu_init(thr_id, device_id, N, 1u << cap_log, desc, sizeof(desc)) != 0) {
            dgb_scrypt_gpu_free(thr_id);
            gpu_worker_failed(thr_id, "scrypt init failed (out of GPU memory?)");
            return 0;
        }
        int lay = scrypt_pick_layout(thr_id, N, pdata, ptarget);
        // The batch is one wave of the layout with fewer resident blocks;
        // if the winner fits more, size it for the winner alone.
        if (lay >= 0 && dgb_scrypt_gpu_occupancy(thr_id, lay) > dgb_scrypt_gpu_occupancy(thr_id, -1)) {
            dgb_scrypt_gpu_free(thr_id);
            dgb_scrypt_gpu_prefer_layout(thr_id, lay);
            if (dgb_scrypt_gpu_init(thr_id, device_id, N, 1u << cap_log, desc, sizeof(desc)) != 0)
                lay = -2;
        }
        if (lay < 0) {
            dgb_scrypt_gpu_free(thr_id);
            gpu_worker_failed(thr_id, lay == -2 ? "scrypt re-init failed (out of GPU memory?)"
                                                : "scrypt: no scratchpad layout passed the CPU check");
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
