#include "qubit-gate.h"

#ifdef USE_CUDA
#include "gpu/gpu_manager.h"
extern void qubit_gpu_release(int);
extern int scanhash_qubit_gpu(struct work*, uint32_t, uint64_t*,
                              struct thr_info*);
#endif

BOOL register_qubit_algo( algo_gate_t* gate )
{
  gate->optimizations = SSE2_OPT | AES_OPT | AVX2_OPT | AVX512_OPT | VAES_OPT;
#ifdef USE_CUDA
  if (!gpu_is_disabled()) {
    gate->scanhash = (void*)&scanhash_qubit_gpu;
    gate->gpu_release = &qubit_gpu_release;
    gate->hash     = (void*)&qubit_hash_full;  // CPU verify (sets its own midstate)
    init_qubit_ctx();
    return TRUE;
  }
#endif
#if defined (QUBIT_4WAY)
  init_qubit_4way_ctx();
  gate->scanhash  = (void*)&scanhash_qubit_4way;
  gate->hash      = (void*)&qubit_4way_hash;
#elif defined (QUBIT_2WAY)
  init_qubit_2way_ctx();
  gate->scanhash  = (void*)&scanhash_qubit_2way;
  gate->hash      = (void*)&qubit_2way_hash;
#else
  init_qubit_ctx();
  gate->scanhash  = (void*)&scanhash_qubit;
  gate->hash      = (void*)&qubit_hash_full;
#endif
  return TRUE;
};

