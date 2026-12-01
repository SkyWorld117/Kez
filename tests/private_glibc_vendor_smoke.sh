#!/usr/bin/env bash

# Retarget copies of proprietary CUDA compiler tools without changing the SDK.
set -Eeuo pipefail
script_dir=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
source "${script_dir}/../scripts/colored_io.sh"
: "${KEZ_SYSTEM:?Source setup-env.sh first}"
: "${KEZ_HOME:?}"
if [[ $# -lt 1 || $# -gt 2 ]]; then
    error "Usage: private_glibc_vendor_smoke.sh <cuda-prefix> [host-c++-compiler]"
    exit 2
fi
vendor=$(realpath "$1")
compiler=${2:-${KEZ_SYSTEM}/bin/g++}
scratch=$(mktemp -d)
trap 'rm -rf "$scratch"' EXIT
mkdir -p "$scratch/bin" "$scratch/nvvm/bin"
for name in nvcc nvcc.profile ptxas nvlink fatbinary cudafe++ bin2c cuobjdump; do
    cp -p "$vendor/bin/$name" "$scratch/bin/"
done
cp -a "$vendor/bin/crt" "$scratch/bin/"
cp -p "$vendor/nvvm/bin/cicc" "$scratch/nvvm/bin/"
for name in include lib64 targets; do
    ln -s "$vendor/$name" "$scratch/$name"
done
for name in include lib64 libdevice; do
    if [[ -e $vendor/nvvm/$name ]]; then
        ln -s "$vendor/nvvm/$name" "$scratch/nvvm/$name"
    fi
done
"$KEZ_HOME/bin/kez_runtime" finalize "$scratch" --system "$KEZ_SYSTEM" \
    --allow-root "$vendor" --library-directory "$scratch/lib64"
"$scratch/bin/nvcc" --version
"$scratch/bin/ptxas" --version
bash "$script_dir/private_glibc_cuda_smoke.sh" "$scratch" "$compiler"
success "Retargeted native CUDA compiler tools passed"
