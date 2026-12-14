// GPU scanhash for skein. Matches the algo-gate scanhash signature and
// calls into the dgb_skein_gpu_* C API exposed by gpu/skein/skein_gpu.cu.
//
// Skein-512(80) + SHA-256(64), same as DGB's CPU path in algo/skein/skein.c.

#include "algo-gate-api.h"
#include "gpu/skein/skein_gpu.h"
#include "gpu/gpu_manager.h"

extern int gpu_device_for_thread(int thr_id);
#include "sph_skein.h"
#include "algo/sha/sha256-hash.h"

#include <string.h>
#include <stdlib.h>
#include <stdint.h>

// Same CPU reference hash used for host-side verification of GPU results.
static void skein_verify_cpu(void *state, const void *input)
{
    uint32_t hash[16];
    sph_skein512_context ctx_skein;
    sph_skein512_init(&ctx_skein);
    sph_skein512(&ctx_skein, input, 80);
    sph_skein512_close(&ctx_skein, hash);
    sha256_full(hash, (unsigned char*)hash, 64);
    memcpy(state, hash, 32);
}

// Exposed for --selftest.
void skein_verify_cpu_pub(void *state, const void *input)
{
    skein_verify_cpu(state, input);
}

// Skein+SHA256 is cheap per nonce, so it uses a batch 4x (2 intensity
// steps) larger than --gpu-intensity: at the default that is 8M nonces,
// several ms on a fast card, so launch/sync overhead stays small.
static uint32_t skein_batch_size(int thr_id)
{
    int n = gpu_intensity_for(thr_id) + 2;
    if (n < 8)  n = 8;
    if (n > 28) n = 28;
    return 1u << n;
}

// Largest adaptive batch. The fast kernel has no per-nonce buffer, so it can
// grow to 2^25. The legacy one (DGB_SKEIN_LEGACY=1, for A/B runs) allocates
// 64 B per nonce up front, so it is held to 2^23 (512 MB) to fit 2-3 GB cards.
static uint32_t g_auto_max[16];
#define SKEIN_AUTO_MAX (g_auto_max[thr_id])

static int g_skein_gpu_inited[16] = { 0 };  // DGB_MAX_GPUS

// Pause: give the GPU's memory back (gate->gpu_release).
void skein_gpu_release(int thr_id)
{
    if (thr_id < 0 || thr_id >= 16 || !g_skein_gpu_inited[thr_id]) return;
    dgb_skein_gpu_free(thr_id);
    g_skein_gpu_inited[thr_id] = 0;
}

int scanhash_skein_gpu(struct work *work, uint32_t max_nonce,
                       uint64_t *hashes_done, struct thr_info *mythr)
{
    uint32_t *pdata   = work->data;
    uint32_t *ptarget = work->target;
    const uint32_t first_nonce = pdata[19];
    uint32_t n = first_nonce;
    int thr_id = mythr->id;

    // One-shot init for this worker thread. Each GPU worker is pinned
    // to its own CUDA device via gpu_device_for_thread(thr_id).
    if (!g_skein_gpu_inited[thr_id]) {
        int device_id = gpu_device_for_thread(thr_id);
        *hashes_done = 0;
        if (device_id < 0) {
            gpu_worker_failed(thr_id, "skein: no device for this worker");
            return 0;
        }
        const char *leg = getenv("DGB_SKEIN_LEGACY");
        g_auto_max[thr_id] = (leg && *leg && *leg != '0') ? (1u << 23) : (1u << 25);
        const uint32_t cap = gpu_batch_is_auto() ? SKEIN_AUTO_MAX : skein_batch_size(thr_id);
        if (dgb_skein_gpu_init(thr_id, device_id, cap) != 0) {
            dgb_skein_gpu_free(thr_id);
            gpu_worker_failed(thr_id, "skein init failed");
            return 0;
        }
        g_skein_gpu_inited[thr_id] = 1;
    }

    // Upload the 80-byte header (big-endian like the CPU path).
    uint32_t endiandata[20];
    for (int i = 0; i < 20; i++)
        be32enc(&endiandata[i], pdata[i]);
    dgb_skein_gpu_set_block_80(thr_id, endiandata);
    dgb_skein_gpu_set_target(thr_id, ptarget);

    const uint64_t target64 = ((uint64_t*)ptarget)[3];

    do {
        uint32_t throughput = gpu_batch_next(thr_id, skein_batch_size(thr_id), SKEIN_AUTO_MAX);
        if ((uint64_t)n + throughput > max_nonce)
            throughput = max_nonce - n;
        if (throughput == 0) break;

        uint32_t found[2];
        const double t0 = gpu_now_ms();
        found[0] = dgb_skein_gpu_scan(thr_id, throughput, n, target64, &found[1]);
        gpu_batch_record(thr_id, throughput, gpu_now_ms() - t0, SKEIN_AUTO_MAX);
        if (dgb_gpu_check_error()) {
            dgb_skein_gpu_free(thr_id);
            g_skein_gpu_inited[thr_id] = 0;
            gpu_worker_failed(thr_id, "skein kernel failed");
            break;
        }
        gpu_worker_ok(thr_id);

        for (int k = 0; k < 2; k++) {
            if (found[k] == UINT32_MAX) continue;
            if (k == 1 && found[1] == found[0]) continue;
            // Verify on CPU before submitting.
            uint32_t vhash[8];
            endiandata[19] = swab32(found[k]);
            skein_verify_cpu(vhash, endiandata);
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
