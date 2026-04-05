#ifndef DGB_ODOCRYPT_GPU_H
#define DGB_ODOCRYPT_GPU_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

// Host-side table layout. Must match OdoGpuTables struct in odocrypt_gpu.cu.
// The C adapter populates this once per epoch using the CPU OdoCrypt
// key builder, then uploads it to the device via dgb_odo_gpu_set_tables.
#define DGB_ODO_SMALL_SBOX_COUNT 40
#define DGB_ODO_LARGE_SBOX_COUNT 10
#define DGB_ODO_STATE_SIZE       10
#define DGB_ODO_PBOX_SUBROUNDS   6
#define DGB_ODO_ROTATION_COUNT    6
#define DGB_ODO_ROUNDS           84

typedef struct DgbOdoTables {
    uint8_t  sbox1[DGB_ODO_SMALL_SBOX_COUNT][64];
    uint16_t sbox2[DGB_ODO_LARGE_SBOX_COUNT][1024];
    struct {
        uint64_t mask[DGB_ODO_PBOX_SUBROUNDS][DGB_ODO_STATE_SIZE/2];
        int      rotation[DGB_ODO_PBOX_SUBROUNDS-1][DGB_ODO_STATE_SIZE/2];
    } pbox[2];
    int      rotations[DGB_ODO_ROTATION_COUNT];
    uint16_t roundKey[DGB_ODO_ROUNDS];
} DgbOdoTables;

// Build odocrypt tables for a given 32-bit key. Mirrors the OdoCrypt
// constructor in algo/odo/odocrypt.cpp.
void dgb_odo_build_tables(DgbOdoTables *out, uint32_t key);

// Per-thread init (allocates result buffer on the device).
int  dgb_odo_gpu_init(int thr_id, int device_id);
void dgb_odo_gpu_free(int thr_id);

// Upload per-epoch tables. Call whenever the OdoCrypt key changes.
void dgb_odo_gpu_set_tables(const void *tables, size_t nbytes);

// Upload the 80-byte header (20 big-endian uint32s) and the mining target.
void dgb_odo_gpu_set_header(const uint32_t header_be[20]);
void dgb_odo_gpu_set_target(const uint32_t target[8]);

// Scan `throughput` nonces. resNonces[0..1] get up to two winning
// nonces, or UINT32_MAX each if no match.
void dgb_odo_gpu_scan(int thr_id, uint32_t throughput,
                      uint32_t startNonce, uint32_t resNonces[2]);

// Diagnostic: compute odo hash for a single nonce, return full 32 bytes
// as 8 uint32 words (native/LE view of Keccak output).
void dgb_odo_gpu_hash_one(uint32_t nonce, uint32_t out[8]);

// Diagnostic: read __constant__ d_odo back to a host buffer.
void   dgb_odo_gpu_readback_tables(void *out, size_t nbytes);
size_t dgb_odo_gpu_tables_sizeof(void);

// Diagnostic: run only OdoCrypt on the device (no Keccak), returning
// the 80-byte encrypted output so we can compare against a CPU
// OdoCrypt.Encrypt call independent of the Keccak permutation.
void dgb_odo_gpu_encrypt_only(const uint8_t in80[80], uint8_t out80[80]);

// Diagnostic: run only Keccak-P-800 12-round permute on 100-byte state.
void dgb_odo_gpu_keccak_only(const uint8_t in100[100], uint8_t out100[100]);

#ifdef __cplusplus
}
#endif

#endif
