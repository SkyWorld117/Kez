#!/usr/bin/env bash

# Optional second prefix supplies a site GDRCopy userspace library and headers.
set -Eeuo pipefail
script_dir=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
source "${script_dir}/../scripts/colored_io.sh"
: "${KEZ_SYSTEM:?Source setup-env.sh first}"
if [[ $# -lt 1 || $# -gt 2 ]]; then
    error "Usage: private_glibc_external_smoke.sh <rdma-prefix> [gdrcopy-prefix]"
    exit 2
fi
rdma=$1
compiler=${CC:-${KEZ_SYSTEM}/bin/gcc}
scratch=$(mktemp -d)
trap 'rm -rf "$scratch"' EXIT
flags=(-I"$rdma/include" -L"$rdma/lib64" -Wl,-rpath,"$rdma/lib64" -libverbs -ldl)
libraries=("$rdma/lib64/libibverbs.so.1" "$rdma/lib64/librdmacm.so.1")
if [[ $# == 2 ]]; then
    gdr=$2
    flags+=(-DHAVE_GDRCOPY -I"$gdr/include" -L"$gdr/lib64" -Wl,-rpath,"$gdr/lib64" -lgdrapi)
    libraries+=("$gdr/lib64/libgdrapi.so.2")
fi
CC="$compiler" bash "${script_dir}/private_glibc_smoke.sh" "${libraries[@]}"
"$compiler" "${script_dir}/private_glibc_external_smoke.c" "${flags[@]}" -o "$scratch/probe"
"$scratch/probe"
success "External RDMA/GDRCopy userspace APIs with private glibc passed"
