// Milestone 1 stub: exercises the nvcc toolchain, detects and reports
// the first CUDA device, and confirms a trivial kernel launches.
// This file will be replaced by the real per-algo kernels in Milestone 2.

#include <cuda_runtime.h>
#include <stdio.h>
#include "gpu_manager.h"

__global__ static void dgb_probe_kernel(int *out)
{
    if (threadIdx.x == 0 && blockIdx.x == 0) {
        *out = 0xD16B; // "DGB" marker
    }
}

extern "C" int dgb_cuda_self_test(void)
{
    int count = 0;
    if (cudaGetDeviceCount(&count) != cudaSuccess || count == 0) {
        fprintf(stderr, "[cuda_stub] no CUDA devices\n");
        return -1;
    }

    int *d_out = NULL;
    if (cudaMalloc(&d_out, sizeof(int)) != cudaSuccess) {
        fprintf(stderr, "[cuda_stub] cudaMalloc failed\n");
        return -1;
    }

    dgb_probe_kernel<<<1, 1>>>(d_out);
    cudaDeviceSynchronize();

    int host = 0;
    cudaMemcpy(&host, d_out, sizeof(int), cudaMemcpyDeviceToHost);
    cudaFree(d_out);

    if (host != 0xD16B) {
        fprintf(stderr, "[cuda_stub] probe kernel mismatch: got 0x%x\n", host);
        return -1;
    }

    // Silent on success — host code already logged the device list
    // via applog before calling us.
    return 0;
}
