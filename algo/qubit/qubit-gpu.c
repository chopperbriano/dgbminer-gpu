// GPU scanhash for qubit. Matches our algo-gate signature and calls
// dgb_qubit_gpu_* from gpu/qubit/qubit_gpu.cu.

#include "algo-gate-api.h"
#include "gpu/qubit/qubit_gpu.h"

extern int gpu_device_for_thread(int thr_id);

#include <string.h>
#include <stdint.h>

// CPU reference — we reuse the existing CPU qubit_hash for verify.
extern void qubit_hash(void *state, const void *input);

#define DGB_QUBIT_GPU_THROUGHPUT (1U << 19)  // 512K — slower algo, smaller batch

static int g_inited[16] = { 0 };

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
        if (device_id < 0) {
            *hashes_done = 0;
            return 0;
        }
        if (dgb_qubit_gpu_init(thr_id, device_id, DGB_QUBIT_GPU_THROUGHPUT) != 0) {
            *hashes_done = 0;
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
        uint32_t throughput = DGB_QUBIT_GPU_THROUGHPUT;
        if ((uint64_t)n + throughput > max_nonce)
            throughput = max_nonce - n;

        uint32_t found = dgb_qubit_gpu_scan(thr_id, throughput, n);

        *hashes_done = n - first_nonce + throughput;

        if (found != UINT32_MAX) {
            uint32_t vhash[8];
            endiandata[19] = swab32(found);
            qubit_hash(vhash, endiandata);
            if (vhash[7] <= ptarget[7] && fulltest(vhash, ptarget)) {
                pdata[19] = found;
                submit_solution(work, vhash, mythr);
            }
        }

        n += throughput;

    } while (n < max_nonce && !work_restart[thr_id].restart);

    *hashes_done = n - first_nonce;
    pdata[19] = n;
    return 0;
}
