// GPU scanhash for skein. Matches the algo-gate scanhash signature and
// calls into the dgb_skein_gpu_* C API exposed by gpu/skein/skein_gpu.cu.
//
// Skein-512(80) + SHA-256(64), same as DGB's CPU path in algo/skein/skein.c.

#include "algo-gate-api.h"
#include "gpu/skein/skein_gpu.h"
#include "gpu/gpu_manager.h"
#include "sph_skein.h"
#include "algo/sha/sha256-hash.h"

#include <string.h>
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

// Default throughput: 1<<20 (1M) nonces per scan. Tunable later via
// --gpu-intensity. Small enough that work_restart checks stay responsive.
#define DGB_SKEIN_GPU_THROUGHPUT (1U << 20)

static int g_skein_gpu_inited[16] = { 0 };  // DGB_MAX_GPUS

int scanhash_skein_gpu(struct work *work, uint32_t max_nonce,
                       uint64_t *hashes_done, struct thr_info *mythr)
{
    uint32_t *pdata   = work->data;
    uint32_t *ptarget = work->target;
    const uint32_t first_nonce = pdata[19];
    uint32_t n = first_nonce;
    int thr_id = mythr->id;

    // Milestone 2 limitation: single GPU on worker thread 0 only. Other
    // worker threads idle-spin (they were started for the CPU path and
    // can't safely share the single CUDA context we create on thread 0).
    // Multi-GPU with per-thread device binding comes in Milestone 3.
    if (thr_id != 0) {
        *hashes_done = 0;
        // Slow down the busy-loop so it doesn't peg a CPU core.
        Sleep(1000);
        return 0;
    }

    // One-shot init for this worker thread.
    if (!g_skein_gpu_inited[thr_id]) {
        // Device ordinal for this worker. For single-GPU Milestone 2 we
        // pin every thread to device 0; multi-GPU will come in M3 with
        // a per-thread device_id derived from device_map[].
        if (dgb_skein_gpu_init(thr_id, 0, DGB_SKEIN_GPU_THROUGHPUT) != 0) {
            // Fallback: reject this scan — the CPU path will be used
            // on the next work item if the user passes --no-gpu.
            *hashes_done = 0;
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
        uint32_t throughput = DGB_SKEIN_GPU_THROUGHPUT;
        if ((uint64_t)n + throughput > max_nonce)
            throughput = max_nonce - n;

        uint32_t found = dgb_skein_gpu_scan(thr_id, throughput, n, target64);

        *hashes_done = n - first_nonce + throughput;

        if (found != UINT32_MAX && found != 0) {
            // Verify on CPU before submitting.
            uint32_t vhash[8];
            endiandata[19] = swab32(found);
            skein_verify_cpu(vhash, endiandata);
            if (vhash[7] <= ptarget[7] && fulltest(vhash, ptarget)) {
                pdata[19] = found;
                submit_solution(work, vhash, mythr);
            }
            // Continue past the hit regardless of validation result.
        }

        n += throughput;

    } while (n < max_nonce && !work_restart[thr_id].restart);

    *hashes_done = n - first_nonce;
    pdata[19] = n;
    return 0;
}
