// Public C API for the GPU skein pipeline. Consumed by
// algo/skein/skein-gpu.c which implements the algo-gate scanhash.

#ifndef DGB_SKEIN_GPU_H
#define DGB_SKEIN_GPU_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Initialize per-thread state. `device_id` is the CUDA device ordinal.
// `throughput` is the nonce batch size per scan. Returns 0 on success.
int  dgb_skein_gpu_init(int thr_id, int device_id, uint32_t throughput);

// Release per-thread GPU buffers. Safe to call if init failed.
void dgb_skein_gpu_free(int thr_id);

// Upload the 80-byte header to the device. Call every time work changes.
void dgb_skein_gpu_set_block_80(int thr_id, const void *pdata80);

// Upload the target. Only used by the non-SM5 path; the SM5 path reads
// target64 from dgb_skein_gpu_scan() directly.
void dgb_skein_gpu_set_target(int thr_id, const void *ptarget);

// Scan `throughput` nonces starting at `startNonce` (at most the init
// throughput). Returns the winning nonce, or 0xFFFFFFFF if nothing matched;
// *secNonce gets a second winner or 0xFFFFFFFF. `target64` is the top 8
// bytes of the target (little-endian uint64 view), required for SM5+ path.
uint32_t dgb_skein_gpu_scan(int thr_id, uint32_t throughput,
                            uint32_t startNonce, uint64_t target64,
                            uint32_t *secNonce);

// The same, split so the GPU never waits on the host: queue a batch into
// result slot 0 or 1, then collect the other slot while it runs. collect
// waits for the slot's batch and writes up to DGB_SKEIN_MAX_HITS candidate
// nonces to out (re-check each on the CPU); returns how many.
#define DGB_SKEIN_MAX_HITS 15
void dgb_skein_gpu_launch(int thr_id, int slot, uint32_t throughput,
                          uint32_t startNonce, uint64_t target64);
int  dgb_skein_gpu_collect(int thr_id, int slot, uint32_t *out);

#ifdef __cplusplus
}
#endif

#endif // DGB_SKEIN_GPU_H
