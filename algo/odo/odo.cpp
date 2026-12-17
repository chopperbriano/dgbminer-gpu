extern "C" {
#include "algo-gate-api.h"
}
#include "odocrypt.h"
#include "KeccakP-800-SnP.h"

#ifndef bswap_32
#define bswap_32(x) ((((x) << 24) & 0xff000000u) | (((x) << 8) & 0x00ff0000u) \
                   | (((x) >> 8) & 0x0000ff00u) | (((x) >> 24) & 0x000000ffu))
#endif

// nOdoShapechangeInterval from DigiByte Core chainparams: 10 days on
// mainnet, 1 day on testnet/signet.
extern "C" int opt_testnet;

extern "C" uint32_t dgb_odo_interval(void)
{
  return opt_testnet ? 1u*24*60*60 : 10u*24*60*60;
}

extern "C" uint32_t dgb_odo_key(uint32_t nTime)
{
  const uint32_t interval = dgb_odo_interval();
  return nTime - nTime % interval;
}

extern "C" bool odo_miner_thread_init( int thr_id )
{
  return true;
}

extern "C" int scanhash_odo( struct work *work, uint32_t max_nonce,
                           uint64_t *hashes_done, struct thr_info *mythr )
{

  uint32_t throughput = 1;
  int thr_id = mythr->id;
  uint32_t *pdata = work->data;
  uint32_t *ptarget = work->target;
  uint32_t n = pdata[19] - 1;
  uint32_t data[20];
  volatile uint8_t *restart = &(work_restart[thr_id].restart);

  for (unsigned i = 0; i < 20; i++)
    data[i] = bswap_32(pdata[i]);

  char cipher[KeccakP800_stateSizeInBytes];
  uint32_t key = dgb_odo_key(data[17]);
  size_t len = 80;

  do {
    data[19] = bswap_32(++n);

    // Calculate odocrypt
    memset(cipher, 0, sizeof(cipher));
    memcpy(cipher, data, len);
    cipher[len] = 1;
    OdoCrypt(key).Encrypt(cipher, cipher);
    KeccakP800_Permute_12rounds(cipher);
    if ( unlikely( valid_hash( cipher, ptarget ) ) ) {
      pdata[19] = bswap_32(data[19]);
      submit_solution( work, cipher, mythr );
    }
  } while ( likely( ( n < ( max_nonce - 1 ) ) && !(*restart) ) );

  *hashes_done = n - pdata[19];
  pdata[19] = n;
  return 0;
}

// CPU hash helper used by the GPU scanhash path for host-side verify of
// winning nonces before submission. `data_be` must hold the 80-byte
// header as 20 big-endian uint32_t words (same layout odo.cpp uses
// internally). Result is written to `out` as 8 LE-view uint32_t words.
extern "C" void odo_keccak_only_cpu(const unsigned char in100[100],
                                    unsigned char out100[100])
{
  unsigned char buf[KeccakP800_stateSizeInBytes];
  memcpy(buf, in100, 100);
  KeccakP800_Permute_12rounds(buf);
  memcpy(out100, buf, 100);
}

extern "C" void odo_encrypt_only_cpu(uint32_t key, const unsigned char in80[80],
                                     unsigned char out80[80])
{
  char buf[OdoCrypt::DIGEST_SIZE];
  memcpy(buf, in80, 80);
  OdoCrypt(key).Encrypt(buf, buf);
  memcpy(out80, buf, 80);
}

extern "C" void odo_hash_80_cpu(uint32_t key, const uint32_t data_be[20],
                                uint32_t out[8])
{
  char cipher[KeccakP800_stateSizeInBytes];
  memset(cipher, 0, sizeof(cipher));
  memcpy(cipher, data_be, 80);
  cipher[80] = 1;
  OdoCrypt(key).Encrypt(cipher, cipher);
  KeccakP800_Permute_12rounds(cipher);
  memcpy(out, cipher, 32);
}

// Diagnostic helper that copies an OdoCrypt's internal tables into a
// DgbOdoTables-shaped layout for diff-checking against the GPU builder.
#include "gpu/odo/odocrypt_gpu.h"
extern "C" void odo_snapshot_cpu_tables(uint32_t key, struct DgbOdoTables *out)
{
  OdoCrypt c(key);
  // Copy the exact fields OdoCrypt builds.
  memcpy(out->sbox1, c.Sbox1, sizeof(c.Sbox1));
  memcpy(out->sbox2, c.Sbox2, sizeof(c.Sbox2));
  for (int p = 0; p < 2; p++) {
    memcpy(out->pbox[p].mask,     c.Permutation[p].mask,     sizeof(c.Permutation[p].mask));
    memcpy(out->pbox[p].rotation, c.Permutation[p].rotation, sizeof(c.Permutation[p].rotation));
  }
  memcpy(out->rotations, c.Rotations, sizeof(c.Rotations));
  memcpy(out->roundKey,  c.RoundKey,  sizeof(c.RoundKey));
}

#ifdef USE_CUDA
extern "C" int  gpu_is_disabled(void);
extern "C" int  scanhash_odo_gpu(struct work*, uint32_t, uint64_t*,
                                 struct thr_info*);
extern "C" void odo_gpu_release(int);
#endif

extern "C" bool register_odo_algo( algo_gate_t* gate )
{
  gate->miner_thread_init = &odo_miner_thread_init;
#ifdef USE_CUDA
  if (!gpu_is_disabled()) {
    gate->scanhash = (int (*)(struct work*, uint32_t, uint64_t*,
                              struct thr_info*))&scanhash_odo_gpu;
    gate->gpu_release = &odo_gpu_release;
  } else
    gate->scanhash = &scanhash_odo;
#else
  gate->scanhash         = &scanhash_odo;
#endif
  return true;
};
