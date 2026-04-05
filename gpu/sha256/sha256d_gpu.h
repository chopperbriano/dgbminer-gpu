#ifndef DGB_SHA256D_GPU_H
#define DGB_SHA256D_GPU_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

int  dgb_sha256d_gpu_init(int thr_id, int device_id);
void dgb_sha256d_gpu_free(int thr_id);
void dgb_sha256d_gpu_set_block_80(int thr_id, const void *pdata80,
                                  const void *ptarget);
// resNonces must be a uint32_t[2]. Filled with found nonces, or
// 0xFFFFFFFF if no match in this scan.
void dgb_sha256d_gpu_scan(int thr_id, uint32_t throughput,
                          uint32_t startNonce, uint32_t *resNonces);

#ifdef __cplusplus
}
#endif

#endif
