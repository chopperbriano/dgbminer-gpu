#include "qubit-gate.h"

#if !defined(QUBIT_8WAY) && !defined(QUBIT_4WAY)

#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include "algo/luffa/luffa_for_sse2.h" 
#include "algo/cubehash/cubehash_sse2.h" 
#include "algo/simd/nist.h"
#include "algo/shavite/sph_shavite.h"
#ifdef __AES__
#include "algo/echo/aes_ni/hash_api.h"
#else
#include "algo/echo/sph_echo.h"
#endif
#include <intrin.h>
#include <mmintrin.h>  // Header for MMX intrinsics

typedef struct
{
        hashState_luffa         luffa;
        cubehashParam           cubehash;
        sph_shavite512_context  shavite;
        hashState_sd            simd;
#ifdef __AES__
        hashState_echo          echo;
#else
        sph_echo512_context echo;
#endif
} qubit_ctx_holder;

qubit_ctx_holder qubit_ctx;
static __thread hashState_luffa qubit_luffa_mid;

void init_qubit_ctx()
{
        init_luffa(&qubit_ctx.luffa,512);
        cubehashInit(&qubit_ctx.cubehash,512,16,32);
        sph_shavite512_init(&qubit_ctx.shavite);
        init_sd(&qubit_ctx.simd,512);
#ifdef __AES__
        init_echo(&qubit_ctx.echo, 512);
#else
        sph_echo512_init(&qubit_ctx.echo);
#endif
};

void qubit_luffa_midstate( const void* input )
{
    memcpy( &qubit_luffa_mid, &qubit_ctx.luffa, sizeof qubit_luffa_mid );
    update_luffa( &qubit_luffa_mid, input, 64 );
}

// qubit_hash() needs init_qubit_ctx() once and qubit_luffa_midstate() for
// the current header on the calling thread (the CPU scan loop does both).
// GPU share checks and the selftest call it from other threads with
// arbitrary headers, where the midstate was never set: with a zeroed
// state the simd stage never returns. This does the setup itself; one
// extra luffa block per candidate is nothing next to a GPU batch.
static pthread_once_t qubit_ctx_once = PTHREAD_ONCE_INIT;
static void qubit_ctx_init_once( void ) { init_qubit_ctx(); }

void qubit_hash_full( void *output, const void *input )
{
    pthread_once( &qubit_ctx_once, qubit_ctx_init_once );
    qubit_luffa_midstate( input );
    qubit_hash( output, input );
}

void qubit_hash(void *output, const void *input)
{
        unsigned char hash[128] /*__attribute((aligned(64)))*/;
        #define hashB hash+64

        qubit_ctx_holder ctx;
        memcpy( &ctx, &qubit_ctx, sizeof(qubit_ctx) );

        const int midlen = 64;            // bytes
        const int tail   = 80 - midlen;   // 16
        memcpy( &ctx.luffa, &qubit_luffa_mid, sizeof qubit_luffa_mid );
        update_and_final_luffa( &ctx.luffa, (BitSequence*)hash,
                                (const BitSequence*)input + midlen, tail );

        cubehashUpdateDigest( &ctx.cubehash, (byte*)hash,
                              (const byte*) hash, 64 );

        sph_shavite512( &ctx.shavite, hash, 64);
        sph_shavite512_close( &ctx.shavite, hash);

        update_final_sd( &ctx.simd, (BitSequence *)hash,
                         (const BitSequence*)hash,  512 );

#ifdef __AES__
        update_final_echo( &ctx.echo, (BitSequence *) hash,
                     (const BitSequence *) hash, 512 );
#else
        sph_echo512 (&ctx.echo, (const void*) hash, 64);
        sph_echo512_close(&ctx.echo, (void*) hash);
#endif

//        asm volatile ("emms");
        //_mm_empty();
        memcpy(output, hash, 32);
}
extern struct work_restart* work_restart;

// --selftest host check: qubit_hash_full() works cold (before any gate
// set-up, as in the GPU checks), matches the explicit midstate path, and
// picks up a new header's midstate. Returns failures.
int dgb_qubit_selftest( void )
{
    uint32_t a[20], b[20], h1[8], h2[8], h3[8], h4[8];
    for ( int i = 0; i < 20; i++ ) { a[i] = 0x9e3779b9u * (i + 1); b[i] = a[i] ^ 0x5a5a5a5au; }
    qubit_hash_full( h1, a );                 // cold
    init_qubit_ctx();
    qubit_luffa_midstate( a );
    qubit_hash( h2, a );                      // what the CPU scan loop does
    qubit_hash_full( h3, b );                 // other header ...
    qubit_hash_full( h4, a );                 // ... and back
    int nz = 0;
    for ( int i = 0; i < 8; i++ ) nz |= h1[i] != 0;
    const int ok = nz && !memcmp( h1, h2, 32 ) && !memcmp( h1, h4, 32 ) && memcmp( h1, h3, 32 );
    fprintf( stdout, "--- qubit ---\n[1] CPU hash with its own set-up: %s\n", ok ? "OK" : "FAIL" );
    return !ok;
}

int scanhash_qubit( struct work *work,	uint32_t max_nonce,
                    uint64_t *hashes_done, struct thr_info *mythr )
{
   uint32_t endiandata[20] /*__attribute__((aligned(64)))*/;
   uint32_t hash64[8]/* __attribute__((aligned(64)))*/;
   uint32_t *pdata = work->data;
   uint32_t *ptarget = work->target;
	uint32_t n = pdata[19] - 1;
	const uint32_t first_nonce = pdata[19];
   int thr_id = mythr->id;  // thr_id arg is deprecated
	const uint32_t Htarg = ptarget[7];

	uint64_t htmax[] = { 0, 0xF, 0xFF,  0xFFF, 0xFFFF, 0x10000000 };
	uint32_t masks[] =
          { 0xFFFFFFFF, 0xFFFFFFF0, 0xFFFFFF00, 0xFFFFF000, 0xFFFF0000, 0 };

	// we need bigendian data...
        swab32_array( endiandata, pdata, 20 );

        qubit_luffa_midstate( endiandata );

	for ( int m=0; m < 6; m++ )
   {
	    if ( Htarg <= htmax[m] )
       {
	        uint32_t mask = masks[m];
	        do
           {
	            pdata[19] = ++n;
		         be32enc(&endiandata[19], n);
		         qubit_hash(hash64, endiandata);
		         if (!(hash64[7] & mask))
               if ( fulltest(hash64, ptarget) )
                  submit_solution( work, hash64, mythr );
           } while ( n < max_nonce && !work_restart[thr_id].restart );
           break;
       } 
   }

	*hashes_done = n - first_nonce + 1;
	pdata[19] = n;
	return 0;
}
#endif
