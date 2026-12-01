#!/usr/bin/env bash

# Run after building a CUDA-aware OpenMPI profile with the private C runtime.
# KEZ_MPI_SMOKE_ELEMENTS controls the payload size in MPI_INT elements.
set -Eeuo pipefail
script_dir=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
source "${script_dir}/../scripts/colored_io.sh"
: "${KEZ_SYSTEM:?Source setup-env.sh first}"
if [[ $# -lt 2 || $# -gt 3 || ( $# == 3 && $3 != --gpu ) ]]; then
    error "Usage: private_glibc_mpi_smoke.sh <openmpi-prefix> <cuda-prefix> [--gpu]"
    exit 2
fi
mpi_prefix=$1
cuda_prefix=$2
scratch=$(mktemp -d)
trap 'rm -rf "$scratch"' EXIT

"${mpi_prefix}/bin/mpicc" "${script_dir}/private_glibc_mpi_smoke.c" \
    -I"${cuda_prefix}/include" -L"${cuda_prefix}/lib64" \
    -Wl,-rpath,"${cuda_prefix}/lib64" -lcudart -o "${scratch}/probe"
interpreter=$(readelf -l "${scratch}/probe" | sed -n 's/.*interpreter: \(.*\)]/\1/p')
interpreter=$(readlink -f "$interpreter")
if [[ $interpreter != "$KEZ_SYSTEM"/lib/ld-linux* ]]; then
    error "Unexpected MPI program interpreter: $interpreter"
    exit 1
fi

program_arguments=()
if [[ ${3:-} == --gpu ]]; then
    program_arguments+=(--gpu)
else
    # CPU transport selection permits validation on nodes without RDMA/GPU
    # devices while still forcing the UCX PML rather than a fallback PML.
    export UCX_TLS=${UCX_TLS:-self,sm,tcp}
fi
"${mpi_prefix}/bin/mpirun" -n 2 --bind-to none \
    --mca pml ucx --mca pml_ucx_tls any --mca pml_ucx_devices any \
    "${scratch}/probe" "${program_arguments[@]}"
success "Two-rank UCX exchange with private glibc passed"
