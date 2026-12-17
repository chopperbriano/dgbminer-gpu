// GPU scanhash for scrypt (N = opt_param_n, default 1024; r = p = 1).
// Calls into gpu/scrypt/scrypt_gpu.cu. Candidates are re-hashed with the
// scalar CPU reference before submission.

#include "algo-gate-api.h"
#include "gpu/scrypt/scrypt_gpu.h"

#include <string.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdarg.h>
#include <stdio.h>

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

// Rate (kH/s) of the current gap and layout: a warm-up batch, then batches
// until at least 3 ran and 100 ms passed. -1 on a CUDA error.
static double scrypt_time(int thr_id)
{
    const uint32_t batch = dgb_scrypt_gpu_batch(thr_id);
    uint32_t found[8];
    if (dgb_scrypt_gpu_scan(thr_id, batch, 0, found, 8) < 0) return -1.;
    const double t0 = gpu_now_ms();
    double ms = 0.;
    int r = 0;
    do {
        if (dgb_scrypt_gpu_scan(thr_id, batch, 0, found, 8) < 0) return -1.;
        ms = gpu_now_ms() - t0;
    } while (++r < 3 || (ms < 100. && r < 50));
    return ms > 0. ? (double)r * batch / ms : 0.;
}

// What each GPU mines with, picked once (gap 0 = not yet) and kept across
// pause/resume and error recovery.
typedef struct { uint32_t gap; int layout; } ScPick;
static ScPick g_pick[SC_MAX_THR];

static void sc_cat(char *line, size_t len, const char *fmt, ...)
{
    const size_t n = strlen(line);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line + n, len - n, fmt, ap);
    va_end(ap);
}

// Per GPU, once: for each lookup gap (1, 2, 4; then 8 if 4 won so far and
// 16 if 8 did: recomputing more only pays on cards with compute to spare,
// like the RTX 4090, where gap 8 beat 4 by ~15%) and scratchpad layout, check
// the GPU's hashes against the CPU and time the ones that pass; keep the
// fastest pair. Low gaps store every block (memory-bound); higher gaps store
// fewer and recompute (compute-bound), so which wins depends on the card's
// compute to bandwidth ratio. DGB_SCRYPT_GAP=1|2|4|8|16 and
// DGB_SCRYPT_LAYOUT=thread|warp force a choice. Returns 0, or -1 if nothing
// passed the check.
// Check layout l (set on the worker) against the CPU and time it; the
// fastest so far becomes the pick.
static void scrypt_try_layout(int thr_id, uint32_t N, const uint32_t pdata[20], uint32_t gap,
                              int l, char *line, size_t len, double *best_rate)
{
    if (!scrypt_layout_ok(thr_id, N, pdata)) {
        applog(LOG_WARNING, "GPU #%d: scrypt gap %u layout %s failed the CPU check, not used",
               thr_id, gap, dgb_scrypt_layout_name(l));
        sc_cat(line, len, " %s FAIL", dgb_scrypt_layout_name(l));
        return;
    }
    const double rate = scrypt_time(thr_id);
    sc_cat(line, len, " %s %.0f", dgb_scrypt_layout_name(l), rate);
    if (rate > *best_rate) {
        *best_rate = rate;
        g_pick[thr_id].gap = gap;
        g_pick[thr_id].layout = l;
    }
}

static int scrypt_pick(int thr_id, int device_id, uint32_t N, uint32_t cap,
                       const uint32_t pdata[20], const uint32_t ptarget[8])
{
    const int forced_lay = dgb_scrypt_layout_parse(getenv("DGB_SCRYPT_LAYOUT"));
    const char *genv = getenv("DGB_SCRYPT_GAP");
    const uint32_t g = genv ? (uint32_t)atoi(genv) : 0;
    const uint32_t forced_gap = (g == 1 || g == 2 || g == 4 || g == 8 || g == 16) ? g : 0;
    static const uint32_t gaps[5] = { 1, 2, 4, 8, 16 };
    char line[256] = "";
    double best_rate = -1.;
    uint32_t tried = 0;

    for (int gi = 0; gi < 5; gi++) {
        if (forced_gap ? gaps[gi] != forced_gap
                       : gaps[gi] >= 8 && g_pick[thr_id].gap != gaps[gi] / 2) continue;
        dgb_scrypt_gpu_prefer_gap(thr_id, gaps[gi]);
        dgb_scrypt_gpu_prefer_layout(thr_id, forced_lay);
        if (dgb_scrypt_gpu_init(thr_id, device_id, N, cap, NULL, 0) != 0) {
            dgb_scrypt_gpu_free(thr_id);
            continue;
        }
        const uint32_t gap = dgb_scrypt_gpu_gap(thr_id);
        if (tried & gap) {   // didn't fit: the same as a gap already timed
            dgb_scrypt_gpu_free(thr_id);
            continue;
        }
        tried |= gap;
        sc_cat(line, sizeof(line), "%sgap %u:", *line ? "; " : "", gap);
        dgb_scrypt_gpu_set_block_80(thr_id, pdata, ptarget);
        for (int l = 0; l < DGB_SCRYPT_LAYOUTS; l++) {
            if (forced_lay >= 0 && l != forced_lay) continue;
            // the 6 forms fit more blocks per SM than this batch was sized
            // for: they get their own allocation below
            if (DGB_SCRYPT_LAYOUT_6(l) && forced_lay != l) continue;
            if (dgb_scrypt_gpu_set_layout(thr_id, l) != 0) continue;
            scrypt_try_layout(thr_id, N, pdata, gap, l, line, sizeof(line), &best_rate);
        }
        dgb_scrypt_gpu_free(thr_id);
        if (forced_lay < 0 && gap >= 2) {
            dgb_scrypt_gpu_prefer_gap(thr_id, gap);
            dgb_scrypt_gpu_prefer_layout(thr_id, 2);
            if (dgb_scrypt_gpu_init(thr_id, device_id, N, cap, NULL, 0) == 0 &&
                dgb_scrypt_gpu_gap(thr_id) == gap) {
                dgb_scrypt_gpu_set_block_80(thr_id, pdata, ptarget);
                for (int l = 2; l < DGB_SCRYPT_LAYOUTS; l++)
                    if (dgb_scrypt_gpu_set_layout(thr_id, l) == 0)
                        scrypt_try_layout(thr_id, N, pdata, gap, l, line, sizeof(line), &best_rate);
            }
            dgb_scrypt_gpu_free(thr_id);
        }
    }
    if (best_rate < 0.) return -1;
    applog(LOG_INFO, "GPU #%d: scrypt gap %u, layout %s (kH/s: %s)", thr_id,
           g_pick[thr_id].gap, dgb_scrypt_layout_name(g_pick[thr_id].layout), line);
    return 0;
}

// Allocate for the picked gap and layout (picking first if needed), sized for
// that layout's occupancy, and check the result against the CPU once more:
// free VRAM may have shrunk since the pick (a game, after a resume), which
// pushes the gap up. 0, -1 (nothing passed), -2 (init failed).
static int scrypt_setup(int thr_id, int device_id, uint32_t N, uint32_t cap,
                        const uint32_t pdata[20], const uint32_t ptarget[8],
                        char *desc, int desc_len)
{
    if (!g_pick[thr_id].gap && scrypt_pick(thr_id, device_id, N, cap, pdata, ptarget) != 0)
        return -1;
    int lay = g_pick[thr_id].layout;
    dgb_scrypt_gpu_prefer_gap(thr_id, g_pick[thr_id].gap);
    dgb_scrypt_gpu_prefer_layout(thr_id, lay);
    if (dgb_scrypt_gpu_init(thr_id, device_id, N, cap, desc, desc_len) != 0)
        return -2;
    if (dgb_scrypt_gpu_set_layout(thr_id, lay) != 0) {   // warp needs < 64 GB offsets
        lay = 0;
        if (dgb_scrypt_gpu_set_layout(thr_id, lay) != 0) return -2;
    }
    dgb_scrypt_gpu_set_block_80(thr_id, pdata, ptarget);
    if (!scrypt_layout_ok(thr_id, N, pdata)) {
        applog(LOG_WARNING, "GPU #%d: scrypt gap %u layout %s failed the CPU check",
               thr_id, dgb_scrypt_gpu_gap(thr_id), dgb_scrypt_layout_name(lay));
        g_pick[thr_id].gap = 0;   // pick again on the next try
        return -1;
    }
    return 0;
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
        // The batch is one resident wave of ROMix threads (as VRAM allows).
        // A fixed --gpu-intensity caps it at 2^(intensity-5) hashes; auto
        // doesn't, or big cards (RTX 3090 and up) would run part-empty.
        int cap_log = gpu_intensity_is_auto() ? 22 : gpu_intensity_for(thr_id) - 5;
        if (cap_log < 8)  cap_log = 8;
        if (cap_log > 22) cap_log = 22;
        char desc[128] = { 0 };
        const int rc = device_id < 0 ? -2
                     : scrypt_setup(thr_id, device_id, N, 1u << cap_log, pdata, ptarget,
                                    desc, sizeof(desc));
        if (rc != 0) {
            dgb_scrypt_gpu_free(thr_id);
            gpu_worker_failed(thr_id, rc == -2 ? "scrypt init failed (out of GPU memory?)"
                                               : "scrypt: no gap/layout passed the CPU check");
            return 0;
        }
        applog(LOG_INFO, "GPU #%d: scrypt N=%u, layout %s, %s", thr_id, N,
               dgb_scrypt_layout_name(dgb_scrypt_gpu_layout(thr_id)), desc);
        g_inited[thr_id] = 1;
    }

    dgb_scrypt_gpu_set_block_80(thr_id, pdata, ptarget);

    const uint32_t batch = dgb_scrypt_gpu_batch(thr_id);
    // Pipelined: batch k+1 is queued before batch k's nonces are read and
    // re-hashed on the CPU (a full scrypt each). DGB_SCRYPT_SERIAL=1 runs
    // one batch at a time.
    const char *ser = getenv("DGB_SCRYPT_SERIAL");
    const int serial = ser && *ser && *ser != '0';
    int have = 0, slot = 0;
    for (;;) {
        uint32_t throughput = 0;
        if (n < max_nonce && !work_restart[thr_id].restart) {
            throughput = batch;
            if ((uint64_t)n + throughput > max_nonce)
                throughput = max_nonce - n;
        }
        if (throughput) {
            if (dgb_scrypt_gpu_launch(thr_id, slot, throughput, n) < 0) {
                dgb_scrypt_gpu_free(thr_id);
                g_inited[thr_id] = 0;
                gpu_worker_failed(thr_id, "scrypt kernel failed");
                break;
            }
            n += throughput;
            if (serial) { have = 1; slot ^= 1; }
        }
        if (have) {
            uint32_t found[8];
            const int nfound = dgb_scrypt_gpu_collect(thr_id, slot ^ 1, found, 8);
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
            have = 0;
        }
        if (!throughput) break;
        if (!serial) { have = 1; slot ^= 1; }
    }

    *hashes_done = n - first_nonce;
    pdata[19] = n;
    return 0;
}
