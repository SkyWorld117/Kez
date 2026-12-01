/**
 * @file private_glibc_mpi_smoke.c
 * @brief Checks a two-rank CUDA-aware MPI exchange and its loaded C runtime.
 *
 * The default exchanges CPU buffers without requiring a GPU. --gpu exercises
 * device buffers on a machine with working CUDA devices and drivers.
 * KEZ_MPI_SMOKE_ELEMENTS sets the number of MPI_INT elements (default: one).
 */
#define _GNU_SOURCE
// mpi-ext.h requires the MPI types and declarations from mpi.h.
// clang-format off
#include <mpi.h>
#include <mpi-ext.h>
// clang-format on
#include <cuda_runtime_api.h>
#include <errno.h>
#include <gnu/libc-version.h>
#include <limits.h>
#include <link.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int check_runtime(struct dl_phdr_info* info, size_t size, void* data) {
    (void) size;
    const char* prefix = data;
    const char* name   = strrchr(info->dlpi_name, '/');
    name               = name ? name + 1 : info->dlpi_name;
    if (strcmp(name, "libc.so.6") == 0 || strcmp(name, "libm.so.6") == 0 ||
        strcmp(name, "libpthread.so.0") == 0 || strcmp(name, "libdl.so.2") == 0 ||
        strcmp(name, "librt.so.1") == 0 || strncmp(name, "ld-linux", 8) == 0) {
        char resolved[4096];
        if (!realpath(info->dlpi_name, resolved)) return 1;
        printf("MPI runtime: %s\n", resolved);
        const size_t length = strlen(prefix);
        if (strncmp(resolved, prefix, length) != 0 || resolved[length] != '/') return 1;
    }
    return 0;
}

static void check_cuda(cudaError_t status) {
    if (status != cudaSuccess) {
        fprintf(stderr, "CUDA: %s\n", cudaGetErrorString(status));
        MPI_Abort(MPI_COMM_WORLD, 1);
    }
}

int main(int argc, char** argv) {
    MPI_Init(&argc, &argv);
    int rank, size;
    MPI_Comm_rank(MPI_COMM_WORLD, &rank);
    MPI_Comm_size(MPI_COMM_WORLD, &size);
    if (size != 2) MPI_Abort(MPI_COMM_WORLD, 2);
    const char* private_prefix = getenv("KEZ_SYSTEM");
    if (!private_prefix || dl_iterate_phdr(check_runtime, (void*) private_prefix) != 0)
        MPI_Abort(MPI_COMM_WORLD, 7);
    const int gpu                  = argc == 2 && strcmp(argv[1], "--gpu") == 0;
    int elements                   = 1;
    const char* requested_elements = getenv("KEZ_MPI_SMOKE_ELEMENTS");
    if (requested_elements) {
        char* end;
        errno       = 0;
        long parsed = strtol(requested_elements, &end, 10);
        if (errno || *end || parsed <= 0 || parsed > INT_MAX) {
            fprintf(stderr, "Invalid KEZ_MPI_SMOKE_ELEMENTS: %s\n", requested_elements);
            MPI_Abort(MPI_COMM_WORLD, 8);
        }
        elements = (int) parsed;
    }
    const size_t bytes = (size_t) elements * sizeof(int);
    int *sent = malloc(bytes), *received = malloc(bytes);
    if (!sent || !received) MPI_Abort(MPI_COMM_WORLD, 9);
    for (int i = 0; i < elements; ++i) {
        sent[i]     = rank + 40 + i % 1024;
        received[i] = -1;
    }
    int *send_buffer = sent, *receive_buffer = received;
    const int cuda_support = MPIX_Query_cuda_support();
    printf("rank %d: glibc=%s CUDA-aware=%d buffer=%s\n", rank, gnu_get_libc_version(),
           cuda_support, gpu ? "GPU" : "CPU");
    if (!cuda_support) MPI_Abort(MPI_COMM_WORLD, 3);
    if (gpu) {
        int devices = 0;
        check_cuda(cudaGetDeviceCount(&devices));
        if (devices == 0) MPI_Abort(MPI_COMM_WORLD, 4);
        const int device = rank % devices;
        check_cuda(cudaSetDevice(device));
        struct cudaDeviceProp properties;
        char pci_id[32];
        check_cuda(cudaGetDeviceProperties(&properties, device));
        check_cuda(cudaDeviceGetPCIBusId(pci_id, sizeof(pci_id), device));
        printf("rank %d: GPU %d %s PCI %s; payload=%zu bytes\n", rank, device, properties.name,
               pci_id, bytes);
        check_cuda(cudaMalloc((void**) &send_buffer, bytes));
        check_cuda(cudaMalloc((void**) &receive_buffer, bytes));
        check_cuda(cudaMemcpy(send_buffer, sent, bytes, cudaMemcpyHostToDevice));
    }
    if (MPI_Sendrecv(send_buffer, elements, MPI_INT, 1 - rank, 0, receive_buffer, elements, MPI_INT,
                     1 - rank, 0, MPI_COMM_WORLD, MPI_STATUS_IGNORE) != MPI_SUCCESS) {
        MPI_Abort(MPI_COMM_WORLD, 5);
    }
    if (gpu) {
        check_cuda(cudaMemcpy(received, receive_buffer, bytes, cudaMemcpyDeviceToHost));
        check_cuda(cudaFree(send_buffer));
        check_cuda(cudaFree(receive_buffer));
    }
    for (int i = 0; i < elements; ++i) {
        if (received[i] != 41 - rank + i % 1024) MPI_Abort(MPI_COMM_WORLD, 6);
    }
    printf("rank %d: verified %zu bytes successfully\n", rank, bytes);
    free(sent);
    free(received);
    MPI_Finalize();
    return 0;
}
