// scrypt (N = --param-n, default 1024; r = p = 1) algo registration. GPUs mine
// with gpu/scrypt (scanhash_scrypt_gpu); --no-gpu falls back to the scalar
// reference in scrypt-ref.c, the same code that checks every GPU share. The
// CPU path exists for testing, not profit: scrypt is ASIC territory.

#include "algo-gate-api.h"
#include "gpu/gpu_manager.h"

#include <stdint.h>
#include <string.h>

extern void dgb_scrypt_ref_header(const uint32_t pdata[20], uint32_t N, uint32_t out[8]);
extern void scrypt_gpu_release(int);
extern int scanhash_scrypt_gpu(struct work*, uint32_t, uint64_t*, struct thr_info*);

int scanhash_scrypt_cpu(struct work *work, uint32_t max_nonce,
                        uint64_t *hashes_done, struct thr_info *mythr)
{
   uint32_t *pdata   = work->data;
   uint32_t *ptarget = work->target;
   const uint32_t first_nonce = pdata[19];
   const int thr_id = mythr->id;
   const uint32_t N = opt_param_n ? (uint32_t)opt_param_n : 1024u;
   uint32_t n = first_nonce;
   uint32_t hdr[20], hash[8];

   memcpy( hdr, pdata, 80 );
   do {
      hdr[19] = n;
      dgb_scrypt_ref_header( hdr, N, hash );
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

bool register_scrypt_algo( algo_gate_t* gate )
{
   gate->scanhash = gpu_is_disabled() ? (void*)&scanhash_scrypt_cpu
                                      : (void*)&scanhash_scrypt_gpu;
   if ( !gpu_is_disabled() ) gate->gpu_release = &scrypt_gpu_release;
   opt_target_factor = 65536.0;
   opt_param_n = opt_param_n ? opt_param_n : 1024;
   return true;
}
