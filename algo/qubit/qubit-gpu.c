// GPU scanhash for qubit. Matches our algo-gate signature and calls
// dgb_qubit_gpu_* from gpu/qubit/qubit_gpu.cu.

#include "algo-gate-api.h"
#include "gpu/qubit/qubit_gpu.h"
#include "gpu/gpu_manager.h"

extern int gpu_device_for_thread(int thr_id);

#include <string.h>
#include <stdint.h>

// CPU reference — we reuse the existing CPU qubit_hash for verify.
extern void qubit_hash(void *state, const void *input);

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

// Largest adaptive batch: 2^21 nonces is ~2.5 GB of buffers, further capped
// by free VRAM (dgb_qubit_gpu_fit).
#define QUBIT_AUTO_MAX (1u << 21)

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
            gpu_worker_failed(thr_id, "qubit init failed");
            return 0;
        }
        g_inited[thr_id] = 1;
    }

    uint32_t endiandata[20];
    for (int i = 0; i < 20; i++)
        be32enc(&endiandata[i], pdata[i]);
    dgb_qubit_gpu_set_block_80(thr_id, endiandata);
    dgb_qubit_gpu_set_target(thr_id, ptarget);

    do {
        uint32_t throughput = gpu_batch_next(thr_id, g_batch[thr_id], g_batch[thr_id]);
        if (throughput > g_alloc[thr_id] &&
            qubit_alloc(thr_id, gpu_device_for_thread(thr_id), throughput) != 0) {
            gpu_worker_failed(thr_id, "qubit buffer resize failed (out of GPU memory?)");
            break;
        }
        if ((uint64_t)n + throughput > max_nonce)
            throughput = max_nonce - n;
        if (throughput == 0) break;

        uint32_t found[2];
        const double t0 = gpu_now_ms();
        found[0] = dgb_qubit_gpu_scan(thr_id, throughput, n, &found[1]);
        gpu_batch_record(thr_id, throughput, gpu_now_ms() - t0, g_batch[thr_id]);
        if (dgb_gpu_check_error()) {
            gpu_worker_failed(thr_id, "qubit kernel failed");
            break;
        }

        for (int k = 0; k < 2; k++) {
            if (found[k] == UINT32_MAX) continue;
            uint32_t vhash[8];
            endiandata[19] = swab32(found[k]);
            qubit_hash(vhash, endiandata);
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
