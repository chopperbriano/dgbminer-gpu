#include "skein-gate.h"
#include "sph_skein.h"

#ifdef USE_CUDA
#include "gpu/gpu_manager.h"
extern void skein_gpu_release(int);
extern int scanhash_skein_gpu(struct work*, uint32_t, uint64_t*,
                              struct thr_info*);
#endif

bool register_skein_algo( algo_gate_t* gate )
{
#if defined (SKEIN_8WAY)
    gate->optimizations = AVX2_OPT | AVX512_OPT;
    gate->scanhash  = (void*)&scanhash_skein_8way;
    gate->hash      = (void*)&skeinhash_8way;
#elif defined (SKEIN_4WAY)
    gate->optimizations = AVX2_OPT | AVX512_OPT | SHA_OPT;
    gate->scanhash  = (void*)&scanhash_skein_4way;
    gate->hash      = (void*)&skeinhash_4way;
#else
    gate->optimizations = AVX2_OPT | AVX512_OPT | SHA_OPT;
#ifdef USE_CUDA
    // Route to GPU path when at least one CUDA device is active and the
    // user hasn't disabled it via --no-gpu.
    if (!gpu_is_disabled()) {
        gate->scanhash = (void*)&scanhash_skein_gpu;
        gate->gpu_release = &skein_gpu_release;
    } else
        gate->scanhash = (void*)&scanhash_skein;
#else
    gate->scanhash  = (void*)&scanhash_skein;
#endif
    gate->hash      = (void*)&skeinhash;
#endif
    return true;
};

/* register_skein2_algo removed: skein2 is not a DGB algo. */
