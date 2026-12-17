#ifndef DGB_ODOCRYPT_GPU_H
#define DGB_ODOCRYPT_GPU_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

// Per-epoch OdoCrypt tables, shared by the host builder and the device.
// sbox1 and sbox2 must stay first: the kernel stages exactly those bytes
// into shared memory.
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

// Build odocrypt tables for a key. Mirrors the OdoCrypt constructor in
// algo/odo/odocrypt.cpp.
void dgb_odo_build_tables(DgbOdoTables *out, uint32_t key);

// OdoCrypt key for a block ntime: ntime floored to the shapechange
// interval (10 days on mainnet, 1 day with --testnet). Defined in odo.cpp.
uint32_t dgb_odo_key(uint32_t ntime);
// Seconds between key changes (10 days, or 1 day with --testnet).
uint32_t dgb_odo_interval(void);

// All header words below are the canonical serialized header read as LE
// uint32 words, i.e. swab32() of each pdata word. Word 19 holds
// swab32(nonce).

int  dgb_odo_gpu_init(int thr_id, int device_id);
void dgb_odo_gpu_free(int thr_id);
// Each GPU holds two epochs: the one mining and the one before or after it.
// Mine with key: switch to it if held (a background build of it is waited
// for), else build its tables and per-epoch kernels now. Returns 1 if it was
// held (the kernel choice carries over), 0 if built now (plain per-epoch
// kernel until the caller picks one), -1 on a CUDA error.
int  dgb_odo_gpu_set_key(int thr_id, uint32_t key);
// Build key in the slot that is not mining, on a background thread, so the
// switch to it costs no JIT. Returns 1 if a build started, 0 if key is
// already held or building, -1 if the GPU is not set up.
int  dgb_odo_gpu_prepare_key(int thr_id, uint32_t key);
void dgb_odo_gpu_set_header(int thr_id, const uint32_t header[20]);
void dgb_odo_gpu_set_target(int thr_id, const uint32_t target[8]);
// Non-zero while the per-epoch specialised kernel is in use on this worker.
int  dgb_odo_gpu_specialized(int thr_id);
// Switch this worker back to the generic kernel until the next key change.
void dgb_odo_gpu_use_generic(int thr_id);
// The per-epoch kernel is loaded for this key (mining or not).
int  dgb_odo_gpu_spec_loaded(int thr_id);
// The odo kernels: generic (compiled ahead of time), and the per-epoch one
// (JIT-compiled for each key) in two forms: plain, and with the S-box index
// shifts on the multiply pipe (_MH).
#define DGB_ODO_GENERIC  0
#define DGB_ODO_EPOCH    1
#define DGB_ODO_EPOCH_MH 2
// The kernel mining now (DGB_ODO_*).
int  dgb_odo_gpu_kind(int thr_id);
// Choose which loaded kernel mines (DGB_ODO_*).
void dgb_odo_gpu_spec_enable(int thr_id, int kind);
// Non-zero if that kernel can run on this worker now.
int  dgb_odo_gpu_kind_available(int thr_id, int kind);
// Self-test: build the per-epoch kernel source for these tables (no GPU
// needed). Returns the number of placeholder values written
// (DGB_ODO_SPEC_VALUES when complete), optionally saving it to dump_path.
#define DGB_ODO_SPEC_VALUES 704   // 352 per kernel: plain and mh
int  dgb_odo_spec_ptx_check(const DgbOdoTables *t, const char *dump_path);
// Scan throughput nonces from startNonce. Writes up to max_nonces winning
// nonces (raw values, as stored in pdata[19]) and returns how many, or -1
// on a CUDA error.
int  dgb_odo_gpu_scan(int thr_id, uint32_t throughput, uint32_t startNonce,
                      uint32_t *nonces, int max_nonces);
// The same in two steps, for pipelining: launch queues a batch into result
// slot 0 or 1 and returns (0, or -1 on error); collect waits for that slot
// and returns its nonces like scan.
int  dgb_odo_gpu_launch(int thr_id, int slot, uint32_t throughput, uint32_t startNonce);
int  dgb_odo_gpu_collect(int thr_id, int slot, uint32_t *nonces, int max_nonces);
// Hash one nonce on the device (diagnostics). Returns 0 on success.
int  dgb_odo_gpu_hash_one(int thr_id, uint32_t nonce, uint32_t out[8]);
// Run the device hash code on the host, for validation without a GPU.
void dgb_odo_hash_emul(const DgbOdoTables *t, const uint32_t header[20],
                       uint32_t out[8]);

#ifdef __cplusplus
}
#endif

#endif
