#!/usr/bin/env bash

# Run inside a CPU-only allocation spanning at least two nodes. The supplied
# image is tested independently on each node; MPI uses its recorded Kez base.
set -Eeuo pipefail
: "${KEZ_HOME:?Source setup-env.sh first}"
: "${KEZ_WORKDIR:?}"
: "${KEZ_SYSTEM:?}"
: "${SLURM_JOB_ID:?Run this check inside a two-node Slurm allocation}"
if [[ $# -lt 3 || $# -gt 4 ]]; then
    printf 'Usage: %s <inflated-system> <openmpi-prefix> <cuda-prefix> [output]\n' "$0" >&2
    exit 2
fi
image=$(realpath "$1")
mpi=$(realpath "$2")
cuda=$(realpath "$3")
output=${4:-$KEZ_HOME/.cache/compatibility-gap/cluster}
mkdir -p "$output"
output=$(realpath "$output")
nodes=$(scontrol show hostnames "$SLURM_JOB_NODELIST")
if [[ $(wc -w <<< "$nodes") -lt 2 ]]; then printf 'Two nodes are required\n' >&2; exit 2; fi
export KEZ_TEST_DNS_NAMES="$nodes"
srun --nodes=2 --ntasks=2 --ntasks-per-node=1 --cpus-per-task=2 /bin/bash -c '
    set -Eeuo pipefail
    image=$1; output=$2
    log="$output/$(hostname).log"
    exec > "$log" 2>&1
    hostname
    uname -r
    lscpu | sed -n "/Model name:/p"
    "$image/bin/kez_runtime" preflight "$image"
    bash "$KEZ_HOME/tests/system_image_smoke.sh" "$image"
    export KEZ_SYSTEM="$image" PATH="$image/bin:/usr/bin:/bin"
    bash "$KEZ_HOME/tests/private_glibc_external_smoke.sh" /usr
' bash "$image" "$output"

cxx_runtime=$KEZ_SYSTEM
if [[ -f $mpi/../.kez-runtime-identity ]]; then
    while IFS= read -r line; do
        if [[ $line == cxx_runtime=* ]]; then cxx_runtime=${line#cxx_runtime=}; fi
    done < "$mpi/../.kez-runtime-identity"
fi
mkdir -p "$output/mpi-program"
"$mpi/bin/mpicc" "$KEZ_HOME/tests/private_glibc_mpi_smoke.c" \
    -I"$cuda/include" -L"$cuda/lib64" -Wl,-rpath,"$cuda/lib64" -lcudart \
    -o "$output/mpi-program/probe"
"$KEZ_HOME/bin/kez_runtime" finalize "$output/mpi-program" --system "$KEZ_SYSTEM" \
    --allow-root "$KEZ_WORKDIR/env" --import-root "$KEZ_WORKDIR/env/vendors" \
    --cxx-runtime-root "$cxx_runtime" \
    --library-directory "$mpi/lib" --library-directory "$cuda/lib64" \
    --external rdma-core --external slurm --external-directory /usr/lib64 \
    --report "$output/mpi-program-audit.json"
export KEZ_MPI_SMOKE_ELEMENTS=1048576
UCX_TLS=self,sm,tcp "$mpi/bin/mpirun" -n 2 --map-by ppr:1:node --bind-to none \
    --mca pml ucx --mca pml_ucx_tls any --mca pml_ucx_devices any \
    "$output/mpi-program/probe" > "$output/mpi-tcp.log" 2>&1
UCX_TLS=rc,self UCX_NET_DEVICES=${KEZ_TEST_RDMA_DEVICE:-mlx5_0:1} UCX_RNDV_THRESH=0 UCX_RNDV_SCHEME=get_zcopy \
    UCX_PROTO_INFO=y "$mpi/bin/mpirun" -n 2 --map-by ppr:1:node --bind-to none \
    --mca pml ucx --mca pml_ucx_tls any --mca pml_ucx_devices any \
    "$output/mpi-program/probe" > "$output/mpi-rdma.log" 2>&1
printf 'Cross-node system, NSS/DNS, RDMA and MPI checks passed: %s\n' "$output"
