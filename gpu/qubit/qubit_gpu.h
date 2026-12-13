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

#ifdef __cplusplus
}
#endif

#endif
