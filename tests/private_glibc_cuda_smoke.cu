/** @file private_glibc_cuda_smoke.cu
 * @brief Exercise CUDA/glibc math declarations on the CPU and every visible GPU.
 */
#include <cuda_runtime.h>
#include <gnu/libc-version.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#if __has_include(<cuda/std/cmath>)
#include <cuda/std/cmath>
#define KEZ_TEST_CCCL 1
#endif

static void check_cuda(cudaError_t status, const char* operation) {
    if (status != cudaSuccess) {
        std::fprintf(stderr, "%s: %s\n", operation, cudaGetErrorString(status));
        std::exit(EXIT_FAILURE);
    }
}

__host__ __device__ static double evaluate(double value) {
#ifdef KEZ_TEST_CCCL
    // Exercise every host comparison and NaN behavior as well as device dispatch.
    const double unordered = NAN;
    if (cuda::std::fpclassify(value) != FP_NORMAL || cuda::std::fpclassify(unordered) != FP_NAN ||
        !cuda::std::isfinite(value) || !cuda::std::signbit(-value) ||
        !cuda::std::isgreater(value, -value) || !cuda::std::isgreaterequal(value, value) ||
        !cuda::std::isless(-value, value) || !cuda::std::islessequal(value, value) ||
        !cuda::std::islessgreater(value, -value) || cuda::std::isgreater(unordered, value) ||
        cuda::std::isgreaterequal(unordered, value) || cuda::std::isless(unordered, value) ||
        cuda::std::islessequal(unordered, value) || cuda::std::islessgreater(unordered, value) ||
        !cuda::std::isunordered(unordered, value))
        return -1.0;
#endif
    const float single = static_cast<float>(value);
    return sinpi(value) + cospi(value - value) + rsqrt(16.0 * value * value) + sinpif(single) +
           cospif(single - single) + rsqrtf(16.0f * single * single);
}

__global__ static void kernel(double* result, double value) { *result = evaluate(value); }

int main() {
    volatile double input = 0.5;
    const double value    = input;
    if (std::fabs(evaluate(value) - 5.0) > 1e-6) {
        std::fprintf(stderr, "CPU CUDA math check failed\n");
        return EXIT_FAILURE;
    }
    int count = 0;
    check_cuda(cudaGetDeviceCount(&count), "cudaGetDeviceCount");
    if (count == 0) return EXIT_FAILURE;
    for (int device = 0; device < count; ++device) {
        check_cuda(cudaSetDevice(device), "cudaSetDevice");
        double* result = nullptr;
        check_cuda(cudaMalloc(&result, sizeof(double)), "cudaMalloc");
        kernel<<<1, 1>>>(result, value);
        check_cuda(cudaGetLastError(), "kernel launch");
        double host = 0.0;
        check_cuda(cudaMemcpy(&host, result, sizeof(double), cudaMemcpyDeviceToHost), "cudaMemcpy");
        check_cuda(cudaFree(result), "cudaFree");
        if (std::fabs(host - 5.0) > 1e-6) return EXIT_FAILURE;
        std::printf("GPU %d: CUDA math and available CCCL comparisons passed; glibc=%s\n", device,
                    gnu_get_libc_version());
    }
}
