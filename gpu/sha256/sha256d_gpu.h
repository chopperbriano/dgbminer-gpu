#ifndef DGB_SHA256D_GPU_H
#define DGB_SHA256D_GPU_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

int  dgb_sha256d_gpu_init(int thr_id, int device_id);
void dgb_sha256d_gpu_free(int thr_id);
// endiandata: the 80-byte header in canonical byte order (be32enc of each
// pdata word). Precomputes the midstate and uploads it with the target.
void dgb_sha256d_gpu_set_block_80(int thr_id, const void *endiandata,
                                  const void *ptarget);
// Scan throughput nonces from startNonce. Writes up to max_nonces candidate
// nonces (hash word 7 <= target word 7) and returns how many, or -1 on a
// CUDA error. Candidates must be re-checked on the CPU.
// Pipelining: launch queues a batch into result slot 0 or 1 (0, or -1 on
// error); collect waits for that slot and returns its nonces like scan.
int  dgb_sha256d_gpu_launch(int thr_id, int slot, uint32_t throughput, uint32_t startNonce);
int  dgb_sha256d_gpu_collect(int thr_id, int slot, uint32_t *nonces, int max_nonces);
int  dgb_sha256d_gpu_scan(int thr_id, uint32_t throughput, uint32_t startNonce,
                          uint32_t *nonces, int max_nonces);
// Run the kernel's hash code on the host (validation without a GPU).
// out = sha256d digest as 8 LE words, like the CPU reference.
void dgb_sha256d_hash_emul(const void *endiandata, uint32_t nonce, uint32_t out[8]);

#ifdef __cplusplus
}
#endif

#endif
