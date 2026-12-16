#ifndef DGB_QUBIT_GPU_H
#define DGB_QUBIT_GPU_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

int  dgb_qubit_gpu_init(int thr_id, int device_id, uint32_t throughput);
void dgb_qubit_gpu_free(int thr_id);
void dgb_qubit_gpu_set_block_80(int thr_id, const void *pdata80);
void dgb_qubit_gpu_set_target(int thr_id, const void *ptarget);
// Largest batch <= want whose buffers (~1.2 KB per nonce) fit in about
// 60% of the device's free memory. Call before dgb_qubit_gpu_init.
uint32_t dgb_qubit_gpu_fit(int device_id, uint32_t want);
// Returns the first winning nonce or 0xFFFFFFFF; *secNonce gets a second
// winner or 0xFFFFFFFF.
uint32_t dgb_qubit_gpu_scan(int thr_id, uint32_t throughput, uint32_t startNonce,
                            uint32_t *secNonce);
// The same, split so the GPU is never idle: queue a batch into result slot
// 0 or 1, then collect the other slot's batch while this one runs. Batches
// run in order on one stream, so they can share the hash buffers.
// collect waits for that slot's batch and returns like dgb_qubit_gpu_scan.
void     dgb_qubit_gpu_launch(int thr_id, int slot, uint32_t throughput, uint32_t startNonce);
uint32_t dgb_qubit_gpu_collect(int thr_id, int slot, uint32_t *secNonce);

// Kernel variant. AES table layout used by the shavite and echo kernels:
// 0 "4t" (alexis78, 4 tables), 1 "sp32" (32 bank-private copies), 2 "sp16"
// (16 copies); 3..5 are the same with simd's message expansion fused into
// the simd+echo kernel ("4t+x", "sp32+x", "sp16+x").
// The miner checks each against the CPU and times them per GPU.
#define DGB_QUBIT_AES_COUNT 6
int         dgb_qubit_gpu_aes_count(int thr_id);   // 1 on the legacy path
void        dgb_qubit_gpu_set_aes(int thr_id, int aes);
const char *dgb_qubit_aes_name(int aes);
int         dgb_qubit_aes_parse(const char *s);    // name -> index, or -1

// Kernel timing for one batch: arm, then after the next collect, get
// ms per million hashes for luffa, cubehash+shavite, simd expand (0 when
// fused) and simd+echo. get returns 1 once when the numbers are ready.
void        dgb_qubit_gpu_profile_arm(int thr_id);
int         dgb_qubit_gpu_profile_get(int thr_id, float ms_per_m[4]);

#ifdef __cplusplus
}
#endif

#endif
