#ifndef DGB_SCRYPT_GPU_H
#define DGB_SCRYPT_GPU_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

// Header words below are pdata words (= SHA-256 big-endian
// message words of the serialized header); the nonce is pdata[19].

// Allocates the scratchpad and picks batch size and lookup gap from the
// device's free memory and occupancy. max_batch (0 = no cap) limits the
// batch. desc receives a one-line summary. Returns 0 on success.
int  dgb_scrypt_gpu_init(int thr_id, int device_id, uint32_t N, uint32_t max_batch,
                         char *desc, int desc_len);
void dgb_scrypt_gpu_free(int thr_id);
uint32_t dgb_scrypt_gpu_batch(int thr_id);
void dgb_scrypt_gpu_set_block_80(int thr_id, const uint32_t pdata[20],
                                 const uint32_t target[8]);
// Scan up to the batch size. Writes candidate nonces (hash word 7 <= target
// word 7) and returns how many, or -1 on a CUDA error.
// Pipelining: launch queues a batch into result slot 0 or 1 (0, or -1 on
// error); collect waits for that slot and returns its nonces like scan.
int  dgb_scrypt_gpu_launch(int thr_id, int slot, uint32_t throughput, uint32_t startNonce);
int  dgb_scrypt_gpu_collect(int thr_id, int slot, uint32_t *nonces, int max_nonces);
int  dgb_scrypt_gpu_scan(int thr_id, uint32_t throughput, uint32_t startNonce,
                         uint32_t *nonces, int max_nonces);
// Scratchpad layouts (see scrypt_gpu.cu): 0 "thread", 1 "warp" (default
// after init), and for lookup gap 2 and up 2 "warp6" and 3 "thread6": the
// same compiled for 6 blocks per SM. All share the allocation; switch any
// time between scans (a 6 form only fills an SM when the batch was sized
// for it: prefer_layout 2 or 3).
#define DGB_SCRYPT_LAYOUTS 4
#define DGB_SCRYPT_LAYOUT_6(l) ((l) >= 2)
int  dgb_scrypt_gpu_set_layout(int thr_id, int layout);   // 0, or -1 if unusable
int  dgb_scrypt_gpu_layout(int thr_id);
// Layout the next init sizes its batch (one resident wave) for; -1 = the
// smaller wave of the two (default).
void dgb_scrypt_gpu_prefer_layout(int thr_id, int layout);
// Resident ROMix blocks per SM for layout (-1: smaller of both), at the
// worker's lookup gap. 0 before init.
int  dgb_scrypt_gpu_occupancy(int thr_id, int layout);
const char *dgb_scrypt_layout_name(int layout);
// Lookup gap (1, 2, 4, 8) the next init starts its search from; it still
// goes higher if the scratchpad doesn't fit. And the gap in use (0 before init).
void dgb_scrypt_gpu_prefer_gap(int thr_id, uint32_t gap);
uint32_t dgb_scrypt_gpu_gap(int thr_id);
int  dgb_scrypt_layout_parse(const char *s);   // name or digit; -1 if unknown
// Check path: hashes throughput nonces from startNonce and writes hash
// word 7 (LE, the word compared with the target) of each to h7_out.
// Returns the count, or -1 on a CUDA error.
int  dgb_scrypt_gpu_check(int thr_id, uint32_t throughput, uint32_t startNonce,
                          uint32_t *h7_out);

// The kernel's hashing code run on the host (validation). out = 8 LE words.
void dgb_scrypt_hash_emul(const uint32_t pdata[20], uint32_t N, uint32_t gap,
                          uint32_t out[8]);

// Independent scalar CPU reference (algo/scrypt/scrypt-ref.c).
void dgb_scrypt_ref(const uint8_t *P, size_t plen, const uint8_t *S, size_t slen,
                    uint32_t N, uint32_t r, uint32_t p, uint8_t *dk, size_t dklen);
// scrypt(N, 1, 1) of an 80-byte header given as pdata words. out = 8 LE words.
void dgb_scrypt_ref_header(const uint32_t pdata[20], uint32_t N, uint32_t out[8]);

#ifdef __cplusplus
}
#endif

#endif
