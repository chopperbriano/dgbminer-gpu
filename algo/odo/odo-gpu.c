// GPU scanhash for odocrypt (DigiByte "odo").
//
// Byte order follows every other algo in this miner: pdata words hold the
// header byte-swapped per word, so the canonical serialized header is
// swab32() of each word (be32enc), the nonce goes in as swab32(n), and
// ntime (the OdoCrypt key source) is swab32(pdata[17]).

#include "algo-gate-api.h"
#include "gpu/odo/odocrypt_gpu.h"

#include <string.h>
#include <stdint.h>
#include <time.h>

extern int gpu_device_for_thread(int thr_id);
extern void odo_hash_80_cpu(uint32_t key, const uint32_t data_be[20],
                            uint32_t out[8]);

#define ODO_MAX_THR 16

static int          g_inited[ODO_MAX_THR];
static int          g_key_valid[ODO_MAX_THR];
static uint32_t     g_cur_key[ODO_MAX_THR];
static int          g_selfcheck_done[ODO_MAX_THR];
static int          g_key_held[ODO_MAX_THR];    // key was prepared ahead (or held from before)
static int          g_kind_picked[ODO_MAX_THR]; // kernels timed once since init

// Build the next epoch's kernels this long before it starts, on a background
// thread, so the key change costs no JIT or kernel race.
#define ODO_PREPARE_LEAD (60u * 60u)

// Largest adaptive batch; no odo buffer scales with the batch size.
#define ODO_AUTO_MAX (1u << 25)

// Which odo kernel mines. The generic one is compiled ahead of time for each
// GPU generation; the per-epoch ones are JIT-compiled by the driver from PTX
// with the key's constants folded in, in two forms (plain, and "mh" with the
// S-box index shifts on the multiply pipe, which helps GPUs with a full-rate
// IMAD and hurts Maxwell/Pascal). Which is fastest depends on the GPU and
// driver, so after the self-check each one that matches the CPU hash is
// timed on alternating batches, and the fastest mines until the next key
// (every 10 days).
// DGB_ODO_EPOCH=1 keeps the plain per-epoch kernel without timing,
// DGB_ODO_EPOCH=mh the mh one; DGB_ODO_GENERIC=1 never builds them.
static int odo_want_epoch(void)
{
    const char *e = getenv("DGB_ODO_EPOCH");
    if (!e || !*e || *e == '0') return 0;
    return strcmp(e, "mh") == 0 ? DGB_ODO_EPOCH_MH : DGB_ODO_EPOCH;
}

static const char *const odo_kind_name[3] = { "generic", "epoch", "epoch-mh" };

static double odo_time_kernel(int thr_id, int kind, uint32_t batch, uint32_t start)
{
    uint32_t found[8];
    dgb_odo_gpu_spec_enable(thr_id, kind);
    const double t0 = gpu_now_ms();
    if (dgb_odo_gpu_scan(thr_id, batch, start, found, 8) < 0) return -1.0;
    return gpu_now_ms() - t0;
}

// cpu_h: the CPU hash of nonce `start`, which the plain epoch kernel just
// matched.
static void odo_pick_kernel(int thr_id, uint32_t start, const uint32_t cpu_h[8])
{
    if (!dgb_odo_gpu_spec_loaded(thr_id)) return;
    const int want = odo_want_epoch();
    if (want == DGB_ODO_EPOCH) return;
    if (want == DGB_ODO_EPOCH_MH) {
        uint32_t gpu_h[8];
        dgb_odo_gpu_spec_enable(thr_id, want);
        if (dgb_odo_gpu_kind_available(thr_id, want) &&
            dgb_odo_gpu_hash_one(thr_id, start, gpu_h) == 0 && memcmp(cpu_h, gpu_h, 32) == 0)
            return;
        applog(LOG_WARNING, "GPU #%d: odo epoch-mh kernel unavailable or mismatch, using epoch",
               thr_id);
        dgb_odo_gpu_spec_enable(thr_id, DGB_ODO_EPOCH);
        return;
    }

    // Every other kernel must pass the same check before it may race.
    int kinds[3], nk = 0;
    kinds[nk++] = DGB_ODO_EPOCH;
    for (int k = 0; k < 3; k++) {
        if (k == DGB_ODO_EPOCH || !dgb_odo_gpu_kind_available(thr_id, k)) continue;
        uint32_t gpu_h[8];
        dgb_odo_gpu_spec_enable(thr_id, k);
        if (dgb_odo_gpu_hash_one(thr_id, start, gpu_h) == 0 &&
            memcmp(cpu_h, gpu_h, 32) == 0)
            kinds[nk++] = k;
        else
            applog(LOG_WARNING, "GPU #%d: odo %s kernel mismatch, not used",
                   thr_id, odo_kind_name[k]);
    }
    if (nk == 1) { dgb_odo_gpu_spec_enable(thr_id, DGB_ODO_EPOCH); return; }

    const uint32_t batch = 1u << 21;
    double ms[3] = { 0.0, 0.0, 0.0 };
    int    nb = 0;                    // timed batches per kernel
    for (int k = 0; k < nk; k++) odo_time_kernel(thr_id, kinds[k], batch, start);  // warm up
    for (;;) {
        int short_one = 0;
        for (int k = 0; k < nk; k++) short_one |= ms[kinds[k]] < 150.0;
        if (nb >= 64 || (nb >= 8 && !short_one)) break;
        // rotate the order so a clock ramp hits every kernel alike
        for (int k = 0; k < nk; k++) {
            const int kind = kinds[(nb + k) % nk];
            const double t = odo_time_kernel(thr_id, kind, batch, start);
            if (t < 0) { dgb_odo_gpu_spec_enable(thr_id, DGB_ODO_EPOCH); return; }
            ms[kind] += t;
        }
        nb++;
    }
    int best = kinds[0];
    for (int k = 1; k < nk; k++)
        if (ms[kinds[k]] < ms[best]) best = kinds[k];
    dgb_odo_gpu_spec_enable(thr_id, best);

    const double nonces = (double)batch * nb;
    char rates[96] = "";
    for (int k = 0; k < nk; k++) {
        const size_t len = strlen(rates);
        snprintf(rates + len, sizeof(rates) - len, "%s%s %.1f", k ? ", " : "",
                 odo_kind_name[kinds[k]], nonces / ms[kinds[k]] / 1000.0);
    }
    applog(LOG_INFO, "GPU #%d: odo kernel %s (MH/s: %s)", thr_id, odo_kind_name[best], rates);
}

static uint32_t odo_batch_size(int thr_id)
{
    int n = gpu_intensity_for(thr_id);
    if (n < 8)  n = 8;
    if (n > 26) n = 26;
    return 1u << n;
}

// Drop this worker's GPU state after a failure; the next call starts over.
static void odo_forget(int thr_id)
{
    dgb_odo_gpu_free(thr_id);
    g_inited[thr_id] = 0;
    g_key_valid[thr_id] = 0;
    g_kind_picked[thr_id] = 0;
}

// "2026-12-12" for an odo key (a unix time).
static void odo_key_date(uint32_t key, char out[16])
{
    const time_t t = (time_t)key;
    struct tm tm;
    if (gmtime_s(&tm, &t) == 0) strftime(out, 16, "%Y-%m-%d", &tm);
    else snprintf(out, 16, "%08x", key);
}

// Pause: give the GPU's memory back (gate->gpu_release).
void odo_gpu_release(int thr_id)
{
    if (thr_id >= 0 && thr_id < ODO_MAX_THR && g_inited[thr_id]) odo_forget(thr_id);
}

static int odo_serial(void)
{
    const char *e = getenv("DGB_ODO_SERIAL");
    return e && *e && *e != '0';
}

// Re-hash GPU hits on the CPU and submit the ones that meet the target.
static void odo_check_nonces(struct work *work, struct thr_info *mythr,
                             const uint32_t endiandata[20], uint32_t key,
                             const uint32_t *found, int nfound)
{
    for (int k = 0; k < nfound; k++) {
        uint32_t vhdr[20], vhash[8];
        memcpy(vhdr, endiandata, sizeof(vhdr));
        vhdr[19] = swab32(found[k]);
        odo_hash_80_cpu(key, vhdr, vhash);
        if (valid_hash(vhash, work->target)) {
            work->data[19] = found[k];
            submit_solution(work, vhash, mythr);
        } else if (!opt_benchmark) {
            applog(LOG_WARNING, "GPU #%d: odo nonce %08x failed CPU check",
                   mythr->id, found[k]);
        }
    }
}

int scanhash_odo_gpu(struct work *work, uint32_t max_nonce,
                     uint64_t *hashes_done, struct thr_info *mythr)
{
    uint32_t *pdata   = work->data;
    uint32_t *ptarget = work->target;
    const uint32_t first_nonce = pdata[19];
    uint32_t n = first_nonce;
    const int thr_id = mythr->id;

    *hashes_done = 0;
    if (thr_id < 0 || thr_id >= ODO_MAX_THR) return 0;

    if (!g_inited[thr_id]) {
        int device_id = gpu_device_for_thread(thr_id);
        if (device_id < 0 || dgb_odo_gpu_init(thr_id, device_id) != 0) {
            odo_forget(thr_id);
            gpu_worker_failed(thr_id, "odo init failed");
            return 0;
        }
        g_inited[thr_id] = 1;
    }

    uint32_t endiandata[20];
    for (int i = 0; i < 20; i++)
        be32enc(&endiandata[i], pdata[i]);

    const uint32_t key = dgb_odo_key(endiandata[17]);
    if (!g_key_valid[thr_id] || g_cur_key[thr_id] != key) {
        const int held = dgb_odo_gpu_set_key(thr_id, key);
        if (held < 0) {
            odo_forget(thr_id);
            gpu_worker_failed(thr_id, "odo table upload failed");
            return 0;
        }
        g_cur_key[thr_id] = key;
        g_key_valid[thr_id] = 1;
        g_key_held[thr_id] = held;
        g_selfcheck_done[thr_id] = 0;
    }

    dgb_odo_gpu_set_header(thr_id, endiandata);
    dgb_odo_gpu_set_target(thr_id, ptarget);

    // Once per key: confirm the GPU agrees with the CPU reference.
    if (!g_selfcheck_done[thr_id]) {
        g_selfcheck_done[thr_id] = 1;
        uint32_t chk[20], cpu_h[8], gpu_h[8];
        memcpy(chk, endiandata, sizeof(chk));
        chk[19] = swab32(first_nonce);
        odo_hash_80_cpu(key, chk, cpu_h);
        int ok = dgb_odo_gpu_hash_one(thr_id, first_nonce, gpu_h) == 0 &&
                 memcmp(cpu_h, gpu_h, sizeof(cpu_h)) == 0;
        if (!ok && dgb_odo_gpu_specialized(thr_id)) {
            // The per-epoch kernel disagrees: mine with the generic one.
            applog(LOG_WARNING, "GPU #%d: odo specialised kernel mismatch, using generic",
                   thr_id);
            dgb_odo_gpu_use_generic(thr_id);
            ok = dgb_odo_gpu_hash_one(thr_id, first_nonce, gpu_h) == 0 &&
                 memcmp(cpu_h, gpu_h, sizeof(cpu_h)) == 0;
        }
        if (!ok)
            applog(LOG_WARNING, "GPU #%d: odo GPU/CPU hash MISMATCH (key %08x)",
                   thr_id, key);
        else {
            char from[16], next[16];
            odo_key_date(key, from);
            odo_key_date(key + dgb_odo_interval(), next);
            applog(LOG_INFO, "GPU #%d: odo epoch %s (key %08x, next %s UTC)%s, GPU matches CPU",
                   thr_id, from, key, next, g_key_held[thr_id] ? ", kernels were ready" : "");
            // Time the kernels once; a prepared epoch keeps the choice (it
            // depends on the GPU and driver, not on the key).
            if (!g_key_held[thr_id] || !g_kind_picked[thr_id]) {
                odo_pick_kernel(thr_id, first_nonce, cpu_h);
                g_kind_picked[thr_id] = 1;
            }
            else
                applog(LOG_INFO, "GPU #%d: odo kernel %s (kept)", thr_id,
                       odo_kind_name[dgb_odo_gpu_kind(thr_id)]);
        }
    }

    // Close to the next key change (by the job's time or this PC's clock,
    // whichever is later): build that epoch now, in the background.
    {
        const uint32_t next = key + dgb_odo_interval();
        uint32_t now = endiandata[17];
        const uint32_t wall = (uint32_t)time(NULL);
        if (wall > now) now = wall;
        if (next > key && now + ODO_PREPARE_LEAD >= next &&
            dgb_odo_gpu_prepare_key(thr_id, next) == 1) {
            char d[16];
            odo_key_date(next, d);
            applog(LOG_INFO, "GPU #%d: odo epoch %s: building its kernels ahead", thr_id, d);
        }
    }

    // Pipelined: batch k+1 is queued before batch k's nonces are read and
    // checked on the CPU, so the GPU does not wait on the host between
    // batches. DGB_ODO_SERIAL=1 runs one batch at a time (A/B runs).
    const int serial = odo_serial();
    int have = 0, slot = 0;
    uint32_t pend_n = 0;
    double t_mark = 0.0;
    for (;;) {
        uint32_t throughput = 0;
        if (n < max_nonce && !work_restart[thr_id].restart) {
            throughput = gpu_batch_next(thr_id, odo_batch_size(thr_id), ODO_AUTO_MAX);
            if ((uint64_t)n + throughput > max_nonce)
                throughput = max_nonce - n;
        }
        if (throughput) {
            if (!have) t_mark = gpu_now_ms();
            if (dgb_odo_gpu_launch(thr_id, slot, throughput, n) < 0) {
                odo_forget(thr_id);
                gpu_worker_failed(thr_id, "odo kernel failed");
                break;
            }
            n += throughput;
            if (serial) { have = 1; pend_n = throughput; slot ^= 1; }
        }
        if (have) {
            uint32_t found[8];
            const int nfound = dgb_odo_gpu_collect(thr_id, slot ^ 1, found, 8);
            const double now = gpu_now_ms();
            if (nfound < 0) {
                odo_forget(thr_id);
                gpu_worker_failed(thr_id, "odo kernel failed");
                break;
            }
            gpu_batch_record(thr_id, pend_n, now - t_mark, ODO_AUTO_MAX);
            t_mark = now;
            gpu_worker_ok(thr_id);
            odo_check_nonces(work, mythr, endiandata, key, found, nfound);
            have = 0;
        }
        if (!throughput) break;
        if (!serial) { have = 1; pend_n = throughput; slot ^= 1; }
    }

    *hashes_done = n - first_nonce;
    pdata[19] = n;
    return 0;
}
