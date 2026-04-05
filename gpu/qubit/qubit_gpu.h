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
uint32_t dgb_qubit_gpu_scan(int thr_id, uint32_t throughput, uint32_t startNonce);

#ifdef __cplusplus
}
#endif

#endif
