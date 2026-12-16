// GPU scanhash for qubit. Matches our algo-gate signature and calls
// dgb_qubit_gpu_* from gpu/qubit/qubit_gpu.cu.

#include "algo-gate-api.h"
#include "gpu/qubit/qubit_gpu.h"
#include "gpu/gpu_manager.h"

extern int gpu_device_for_thread(int thr_id);

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

// CPU reference — we reuse the existing CPU qubit_hash for verify.
extern void qubit_hash_full(void *state, const void *input);

// Qubit is ~5x heavier per nonce than skein and needs ~1.2 KB of device
// memory per nonce, so its batch is half of --gpu-intensity's, further
// capped by free VRAM (dgb_qubit_gpu_fit).
static uint32_t qubit_want_batch(int thr_id)
{
    int n = gpu_intensity_for(thr_id) - 1;
    if (n < 8)  n = 8;
    if (n > 24) n = 24;
    return 1u << n;
}

// Largest adaptive batch: 2^22 nonces is ~5 GB of buffers (~20 ms on an RTX
// 4090; fewer, longer launches cut the kernels' tail waves), further capped
// by free VRAM (dgb_qubit_gpu_fit).
#define QUBIT_AUTO_MAX (1u << 22)

static int      g_inited[16] = { 0 };
static uint32_t g_batch[16];   // largest batch allowed (fixed size, or auto ceiling)
static uint32_t g_alloc[16];   // batch the device buffers are sized for

// Size the device buffers for `want` nonces. In auto mode they start small
// and grow with the batch, so a card that settles at 2^19 nonces holds
// ~0.6 GB instead of the ~2.5 GB ceiling. The old buffers are freed first,
// so growing never needs both at once.
static int qubit_alloc(int thr_id, int device_id, uint32_t want)
{
    if (g_alloc[thr_id]) dgb_qubit_gpu_free(thr_id);
    g_alloc[thr_id] = 0;
    if (dgb_qubit_gpu_init(thr_id, device_id, want) != 0) return -1;
    g_alloc[thr_id] = want;
    return 0;
}

// ---------------------------------------------------------------------------
// AES table layout per GPU. Shavite and echo spend most of their time in
// AES table lookups, and the best table layout differs between GPU
// generations (shared memory size, bank conflicts, occupancy). Each layout
// is first checked against the CPU hash, then the working ones are timed on
// real batches (about a second) and the fastest is kept.
// DGB_QUBIT_AES=4t|sp32|sp16 skips the timing and uses that layout.
// ---------------------------------------------------------------------------
// Timing on a real GPU (RTX 4090) showed the first layout losing ~25%
// when it was always timed first while clocks and the batch size were
// still ramping. So: a longer warm-up, the starting layout rotates each
// round, and each layout's score is the median of its per-batch rates.
#define QUBIT_TUNE_WARMUP 20  // batches before timing, while clocks and batch size settle
#define QUBIT_TUNE_ROUNDS 6   // timed batches per layout

static int      g_cand[16][DGB_QUBIT_AES_COUNT];
static int      g_ncand[16];
static int      g_tune_step[16];   // -1 when done
static double   g_tune_r[16][DGB_QUBIT_AES_COUNT][QUBIT_TUNE_ROUNDS];  // kH/s per batch
static int      g_tune_k[16][DGB_QUBIT_AES_COUNT];
static int      g_prof_at[16];     // batches until the one-time stage timing, 0 = none
static int      g_pick[16];        // variant in use once tuning is done

// Scan a fixed header with a target 1 in 256 hashes meets; every nonce the
// GPU returns must pass on the CPU. A broken layout fails with near certainty.
static int qubit_aes_check(int thr_id, int aes)
{
    uint32_t hdr[20], target[8];
    for (int i = 0; i < 20; i++) hdr[i] = 0x9e3779b9u * (uint32_t)(i + 1);
    for (int i = 0; i < 7; i++) target[i] = 0xffffffffu;
    target[7] = 0x00ffffffu;
    dgb_qubit_gpu_set_aes(thr_id, aes);
    dgb_qubit_gpu_set_block_80(thr_id, hdr);
    dgb_qubit_gpu_set_target(thr_id, target);

    const uint32_t batch = g_alloc[thr_id] < 8192 ? g_alloc[thr_id] : 8192;
    int returned = 0;
    for (uint32_t b = 0; b * batch < 32768u; b++) {   // ~128 hits
        uint32_t found[2];
        found[0] = dgb_qubit_gpu_scan(thr_id, batch, b * batch, &found[1]);
        if (dgb_gpu_check_error()) return 0;
        for (int k = 0; k < 2; k++) {
            if (found[k] == UINT32_MAX) continue;
            uint32_t vh[8];
            hdr[19] = swab32(found[k]);
            qubit_hash_full(vh, hdr);
            if (!valid_hash(vh, target)) return 0;
            returned++;
        }
    }
    return returned > 0;
}

static void qubit_aes_setup(int thr_id)
{
    g_ncand[thr_id] = 0;
    g_tune_step[thr_id] = -1;
    const int count = dgb_qubit_gpu_aes_count(thr_id);
    const int forced = dgb_qubit_aes_parse(getenv("DGB_QUBIT_AES"));
    for (int a = 0; a < count; a++) {
        if (forced >= 0 && a != forced) continue;
        if (count > 1 && !qubit_aes_check(thr_id, a)) {
            applog(LOG_WARNING, "GPU #%d: qubit AES layout %s fails the CPU check, not used",
                   thr_id, dgb_qubit_aes_name(a));
            continue;
        }
        g_cand[thr_id][g_ncand[thr_id]++] = a;
    }
    if (g_ncand[thr_id] == 0) g_cand[thr_id][g_ncand[thr_id]++] = 0;
    dgb_qubit_gpu_set_aes(thr_id, g_cand[thr_id][0]);
    g_prof_at[thr_id] = g_ncand[thr_id] > 1 ? 0 : QUBIT_TUNE_WARMUP;
    g_pick[thr_id] = g_cand[thr_id][0];
    if (g_ncand[thr_id] > 1) {
        g_tune_step[thr_id] = 0;
        memset(g_tune_r[thr_id], 0, sizeof(g_tune_r[thr_id]));
        memset(g_tune_k[thr_id], 0, sizeof(g_tune_k[thr_id]));
    } else if (count > 1)
        applog(LOG_INFO, "GPU #%d: qubit AES layout %s", thr_id,
               dgb_qubit_aes_name(g_cand[thr_id][0]));
}

// Before a batch: the layout to time, or -1 when not timing.
static int qubit_tune_pick(int thr_id)
{
    const int step = g_tune_step[thr_id];
    if (step < QUBIT_TUNE_WARMUP) return -1;
    const int n = g_ncand[thr_id], t = step - QUBIT_TUNE_WARMUP;
    const int aes = g_cand[thr_id][(t % n + t / n) % n];   // rotate the start each round
    dgb_qubit_gpu_set_aes(thr_id, aes);
    return aes;
}

// After a batch: record it; once every layout has its rounds, keep the fastest.
static void qubit_tune_record(int thr_id, int aes, uint32_t nonces, double ms)
{
    if (g_tune_step[thr_id] < 0) return;
    if (aes >= 0 && ms > 0.0 && g_tune_k[thr_id][aes] < QUBIT_TUNE_ROUNDS)
        g_tune_r[thr_id][aes][g_tune_k[thr_id][aes]++] = nonces / ms;
    if (++g_tune_step[thr_id] < QUBIT_TUNE_WARMUP + QUBIT_TUNE_ROUNDS * g_ncand[thr_id])
        return;
    int best = g_cand[thr_id][0];
    double best_rate = 0.0;
    char line[160] = "";
    for (int i = 0; i < g_ncand[thr_id]; i++) {
        const int a = g_cand[thr_id][i];
        // median of this layout's batch rates (kH/s)
        double r[QUBIT_TUNE_ROUNDS];
        const int k = g_tune_k[thr_id][a];
        memcpy(r, g_tune_r[thr_id][a], sizeof(r));
        for (int x = 1; x < k; x++)
            for (int y = x; y > 0 && r[y - 1] > r[y]; y--) { double tmp = r[y]; r[y] = r[y - 1]; r[y - 1] = tmp; }
        const double rate = k == 0 ? 0.0 : (k & 1) ? r[k / 2] : (r[k / 2 - 1] + r[k / 2]) / 2.0;
        snprintf(line + strlen(line), sizeof(line) - strlen(line), "%s%s %.0f",
                 i ? ", " : "", dgb_qubit_aes_name(a), rate);
        if (rate > best_rate) { best_rate = rate; best = a; }
    }
    dgb_qubit_gpu_set_aes(thr_id, best);
    g_tune_step[thr_id] = -1;
    g_prof_at[thr_id] = 2;     // then time the picked kernels' stages once
    g_pick[thr_id] = best;
    applog(LOG_INFO, "GPU #%d: qubit AES layout %s (kH/s: %s)", thr_id,
           dgb_qubit_aes_name(best), line);
}

// Drop this worker's GPU state after a failure; the next call starts over
// (and re-checks and re-times the AES layouts).
static void qubit_forget(int thr_id)
{
    if (g_alloc[thr_id]) dgb_qubit_gpu_free(thr_id);
    g_alloc[thr_id] = 0;
    g_inited[thr_id] = 0;
}

// Pause: give the GPU's memory back (gate->gpu_release).
void qubit_gpu_release(int thr_id)
{
    if (thr_id >= 0 && thr_id < 16 && g_inited[thr_id]) qubit_forget(thr_id);
}

// Wait for the batch in `slot`, time it, and submit what it found.
// Returns 0 after a GPU error (the caller drops its state).
static int qubit_collect(struct work *work, struct thr_info *mythr, uint32_t *endiandata,
                         int slot, uint32_t nonces, int tuning, double *t_mark)
{
    const int thr_id = mythr->id;
    uint32_t found[2];
    found[0] = dgb_qubit_gpu_collect(thr_id, slot, &found[1]);
    const double now = gpu_now_ms(), ms = now - *t_mark;
    *t_mark = now;
    if (dgb_gpu_check_error()) return 0;
    gpu_batch_record(thr_id, nonces, ms, g_batch[thr_id]);
    qubit_tune_record(thr_id, tuning, nonces, ms);
    // One batch timed kernel by kernel, logged for tuning reports.
    float st[4];
    if (dgb_qubit_gpu_profile_get(thr_id, st)) {
        const float sum = st[0] + st[1] + st[2] + st[3];
        if (sum > 0.f)
            applog(LOG_INFO, "GPU #%d: qubit stages %s (%% of time): luffa %.0f, cubehash+shavite %.0f, "
                   "simd expand %.0f, simd+echo %.0f; %.2f ms per M hashes",
                   thr_id, dgb_qubit_aes_name(g_pick[thr_id]),
                   100.f * st[0] / sum, 100.f * st[1] / sum, 100.f * st[2] / sum,
                   100.f * st[3] / sum, sum);
    }
    if (g_prof_at[thr_id] > 0 && --g_prof_at[thr_id] == 0)
        dgb_qubit_gpu_profile_arm(thr_id);
    gpu_worker_ok(thr_id);
    for (int k = 0; k < 2; k++) {
        if (found[k] == UINT32_MAX) continue;
        uint32_t vhash[8];
        endiandata[19] = swab32(found[k]);
        qubit_hash_full(vhash, endiandata);
        if (valid_hash(vhash, work->target)) {
            work->data[19] = found[k];
            submit_solution(work, vhash, mythr);
        }
    }
    return 1;
}

int scanhash_qubit_gpu(struct work *work, uint32_t max_nonce,
                       uint64_t *hashes_done, struct thr_info *mythr)
{
    uint32_t *pdata   = work->data;
    uint32_t *ptarget = work->target;
    const uint32_t first_nonce = pdata[19];
    uint32_t n = first_nonce;
    int thr_id = mythr->id;

    if (!g_inited[thr_id]) {
        int device_id = gpu_device_for_thread(thr_id);
        *hashes_done = 0;
        if (device_id < 0) {
            gpu_worker_failed(thr_id, "qubit: no device for this worker");
            return 0;
        }
        const int autob = gpu_batch_is_auto();
        g_batch[thr_id] = dgb_qubit_gpu_fit(device_id, autob ? QUBIT_AUTO_MAX : qubit_want_batch(thr_id));
        if (qubit_alloc(thr_id, device_id,
                        autob ? gpu_batch_next(thr_id, 0, g_batch[thr_id]) : g_batch[thr_id]) != 0) {
            qubit_forget(thr_id);
            gpu_worker_failed(thr_id, "qubit init failed");
            return 0;
        }
        qubit_aes_setup(thr_id);
        g_inited[thr_id] = 1;
    }

    uint32_t endiandata[20];
    for (int i = 0; i < 20; i++)
        be32enc(&endiandata[i], pdata[i]);
    dgb_qubit_gpu_set_block_80(thr_id, endiandata);
    dgb_qubit_gpu_set_target(thr_id, ptarget);

    // Pipelined: batch k+1 is queued before batch k's result is read, so the
    // GPU never waits on the host between batches. A batch's time is from
    // the previous collect (or the first launch) to its own collect.
    int have = 0, slot = 0, pend_tune = -1;
    uint32_t pend_n = 0;
    double t_mark = gpu_now_ms();
    for (;;) {
        uint32_t throughput = 0;
        int tuning = -1;
        if (n < max_nonce && !work_restart[thr_id].restart) {
            throughput = gpu_batch_next(thr_id, g_batch[thr_id], g_batch[thr_id]);
            if (throughput > g_alloc[thr_id]) {
                // A bigger batch needs new buffers: let the queued batch finish first.
                if (have && !qubit_collect(work, mythr, endiandata, slot ^ 1, pend_n,
                                           pend_tune, &t_mark))
                    goto failed;
                have = 0;
                if (qubit_alloc(thr_id, gpu_device_for_thread(thr_id), throughput) != 0) {
                    qubit_forget(thr_id);
                    gpu_worker_failed(thr_id, "qubit buffer resize failed (out of GPU memory?)");
                    break;
                }
                t_mark = gpu_now_ms();
            }
            if ((uint64_t)n + throughput > max_nonce)
                throughput = max_nonce - n;
        }
        if (throughput) {
            tuning = qubit_tune_pick(thr_id);
            if (!have) t_mark = gpu_now_ms();
            dgb_qubit_gpu_launch(thr_id, slot, throughput, n);
            n += throughput;
        }
        if (have && !qubit_collect(work, mythr, endiandata, slot ^ 1, pend_n,
                                   pend_tune, &t_mark))
            goto failed;
        if (!throughput) break;
        have = 1; pend_n = throughput; pend_tune = tuning; slot ^= 1;
    }
    if (0) {
failed:
        // The batch still queued (if any) belongs to a context that is gone.
        qubit_forget(thr_id);
        gpu_worker_failed(thr_id, "qubit kernel failed");
    }

    *hashes_done = n - first_nonce;
    pdata[19] = n;
    return 0;
}
