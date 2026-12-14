// sha256d algo registration. GPUs mine with gpu/sha256 (scanhash_sha256d_gpu);
// --no-gpu falls back to the plain scalar hash below. The CPU path exists for
// testing, not profit: sha256d is ASIC territory.

#include "algo-gate-api.h"
#include "sha256d.h"
#include "gpu/gpu_manager.h"

#include <stdint.h>

extern void sha256d_gpu_release(int);
extern int scanhash_sha256d_gpu(struct work*, uint32_t, uint64_t*,
                                struct thr_info*);

int scanhash_sha256d_cpu(struct work *work, uint32_t max_nonce,
                         uint64_t *hashes_done, struct thr_info *mythr)
{
   uint32_t *pdata   = work->data;
   uint32_t *ptarget = work->target;
   const uint32_t first_nonce = pdata[19];
   const int thr_id = mythr->id;
   uint32_t n = first_nonce;
   uint32_t edata[20], hash[8];

   for ( int i = 0; i < 19; i++ ) be32enc( &edata[i], pdata[i] );
   do {
      be32enc( &edata[19], n );
      sha256d( hash, edata, 80 );
      if ( unlikely( valid_hash( hash, ptarget ) ) && !opt_benchmark )
      {
         pdata[19] = n;
         submit_solution( work, hash, mythr );
      }
      n++;
   } while ( n < max_nonce && !work_restart[thr_id].restart );

   *hashes_done = n - first_nonce;
   pdata[19] = n;
   return 0;
}

bool register_sha256d_algo( algo_gate_t* gate )
{
   gate->scanhash = gpu_is_disabled() ? (void*)&scanhash_sha256d_cpu
                                      : (void*)&scanhash_sha256d_gpu;
   if ( !gpu_is_disabled() ) gate->gpu_release = &sha256d_gpu_release;
   return true;
}
