#!/usr/bin/env bash

# Run after installing a toolkit and compiler against the private runtime.
set -Eeuo pipefail
script_dir=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
source "${script_dir}/../scripts/colored_io.sh"
: "${KEZ_SYSTEM:?Source setup-env.sh first}"
: "${KEZ_WORKDIR:?}"
if [[ $# -lt 1 || $# -gt 2 ]]; then
    error "Usage: private_glibc_cuda_smoke.sh <cuda-prefix> [host-c++-compiler]"
    exit 2
fi
cuda_prefix=$1
compiler=${2:-${KEZ_WORKDIR}/env/system/bin/g++}
scratch=$(mktemp -d)
trap 'rm -rf "$scratch"' EXIT
"${cuda_prefix}/bin/nvcc" -ccbin "${compiler}" --cudart shared \
    -arch="${KEZ_CUDA_SMOKE_ARCH:-sm_80}" "${script_dir}/private_glibc_cuda_smoke.cu" \
    -L"${cuda_prefix}/lib64" -Xlinker -rpath -Xlinker "${cuda_prefix}/lib64" \
    -o "${scratch}/probe"
interpreter=$(readelf -l "${scratch}/probe" | sed -n 's/.*interpreter: \(.*\)]/\1/p')
interpreter=$(readlink -f "$interpreter")
if [[ $interpreter != "$KEZ_SYSTEM"/lib/ld-linux* ]]; then
    error "Unexpected CUDA program interpreter: $interpreter"
    exit 1
fi
"${scratch}/probe"
success "CUDA host/device math with private glibc passed"
