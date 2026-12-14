// Compatibility shim for the kernels ported from alexis78/ccminer (GPL-3.0).
// Pulls in this project's ccminer helpers and adds the few helpers that
// alexis78's cuda_helper.h / cuda_vectors.h define and ours do not.
#pragma once

#include <cuda_runtime.h>
#include <stdint.h>
#include <string.h>

#include "ccminer_compat.h"
#include "cuda_helper.h"
#include "cuda_vectors.h"
#include "cuda_vector_uint2x4.h"

// 32-bit byte rotations (AES T-table derivation in qf_aes.cuh).
// cuda_helper.h / cuda_vectors.h define uint2 versions of these names, and
// in nvcc's host pass some of them are macros, which would swallow these
// overloads. The ported kernels never use the uint2 forms, so drop the macros.
#undef ROL8
#undef ROL16
#undef ROR16
#undef ROR24
__device__ __forceinline__ uint32_t ROL16(const uint32_t a) { return __byte_perm(a, 0, 0x1032); }
__device__ __forceinline__ uint32_t ROL8 (const uint32_t a) { return __byte_perm(a, 0, 0x2103); }
__device__ __forceinline__ uint32_t ROR8 (const uint32_t a) { return __byte_perm(a, 0, 0x0321); }

// uint4 operators used by the alexis78 kernels (not in our cuda_vectors.h).
static __forceinline__ __device__ uint4 operator^ (uint4 a, uint4 b) { return make_uint4(a.x ^ b.x, a.y ^ b.y, a.z ^ b.z, a.w ^ b.w); }
static __forceinline__ __device__ uint4 operator+ (uint4 a, uint4 b) { return make_uint4(a.x + b.x, a.y + b.y, a.z + b.z, a.w + b.w); }
static __forceinline__ __device__ void  operator^=(uint4 &a, uint4 b) { a = a ^ b; }
static __forceinline__ __device__ void  operator+=(uint4 &a, uint4 b) { a = a + b; }

__device__ __forceinline__ uint32_t bfe(uint32_t x, uint32_t bit, uint32_t numBits)
{
    uint32_t ret;
    asm("bfe.u32 %0, %1, %2, %3;" : "=r"(ret) : "r"(x), "r"(bit), "r"(numBits));
    return ret;
}

// Byte-swap every 32-bit word of a 256-bit vector.
__device__ __forceinline__ uint2x4 swapvec(const uint2x4 &v)
{
    uint2x4 r;
    r.x = make_uint2(cuda_swab32(v.x.x), cuda_swab32(v.x.y));
    r.y = make_uint2(cuda_swab32(v.y.x), cuda_swab32(v.y.y));
    r.z = make_uint2(cuda_swab32(v.z.x), cuda_swab32(v.z.y));
    r.w = make_uint2(cuda_swab32(v.w.x), cuda_swab32(v.w.y));
    return r;
}
