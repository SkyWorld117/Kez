#!/usr/bin/env bash

# Compare LAMMPS CPU/GPU runs and Neko TGV runs on one/two A100s.
set -Eeuo pipefail
script_dir=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
source "${script_dir}/../scripts/colored_io.sh"
: "${KEZ_SYSTEM:?Source setup-env.sh first}"
if [[ $# != 5 ]]; then
    error "Usage: private_glibc_applications_smoke.sh <mpi-prefix> <lammps-prefix> <neko-prefix> <neko-source> <output-directory>"
    exit 2
fi
mpi=$(realpath "$1")
lammps=$(realpath "$2")
neko=$(realpath "$3")
source_tree=$(realpath "$4")
mkdir -p "$5"
output=$(realpath "$5")
export PATH="${KEZ_SYSTEM}/bin:$mpi/bin:$PATH"
export OMP_NUM_THREADS=1 OPENBLAS_NUM_THREADS=1
unset LD_LIBRARY_PATH LD_PRELOAD
launcher=("$mpi/bin/mpirun" --bind-to none --mca pml ucx
    --mca pml_ucx_tls any --mca pml_ucx_devices any)

mkdir -p "$output/lammps"
cat > "$output/lammps/in.melt" <<'LAMMPS'
units lj
atom_style atomic
lattice fcc 0.8442
region box block 0 20 0 20 0 20
create_box 1 box
create_atoms 1 box
mass 1 1.0
velocity all create 1.44 87287 loop geom
pair_style lj/cut 2.5
pair_coeff 1 1 1.0 1.0 2.5
neighbor 0.3 bin
neigh_modify delay 0 every 1 check yes
fix integrate all nve
timestep 0.005
thermo 50
thermo_style custom step temp pe ke etotal press
thermo_modify format float %.12g
run 200
write_dump all image melt.png type type size 128 128
write_dump all image melt.jpg type type size 128 128
LAMMPS
(
    cd "$output/lammps"
    UCX_TLS=self,sm,tcp "${launcher[@]}" -n 2 "$lammps/bin/lmp" \
        -in in.melt -log log.cpu > cpu.log 2>&1
    mv melt.png cpu.png
    mv melt.jpg cpu.jpg
    UCX_TLS=self,sm,rc,cuda_copy,cuda_ipc "${launcher[@]}" -n 2 "$lammps/bin/lmp" \
        -k on g 2 -sf kk -in in.melt -log log.gpu > gpu.log 2>&1
)

mkdir -p "$output/neko"
cp "$source_tree/examples/tgv/"{tgv.f90,tgv.case,512.nmsh} "$output/neko/"
"$KEZ_SYSTEM/bin/python3" - "$output/neko/tgv.case" <<'PY'
import json, sys
from pathlib import Path
path = Path(sys.argv[1])
document = json.loads(path.read_text())
document['case']['time']['end_time'] = 0.5
document['case']['output_at_end'] = False
document['case']['simulation_components'][0]['compute_value'] = 1
path.write_text(json.dumps(document, indent=2) + '\n')
PY
(
    cd "$output/neko"
    "$neko/bin/makeneko" tgv.f90 > build.log 2>&1
    cat > rank.sh <<'SH'
#!/usr/bin/env bash
set -eu
rank=${OMPI_COMM_WORLD_LOCAL_RANK:?}
if [[ -n ${CUDA_VISIBLE_DEVICES:-} ]]; then
    # Select within the scheduler's allocation, including UUID device lists.
    IFS=, read -r -a devices <<< "$CUDA_VISIBLE_DEVICES"
    export CUDA_VISIBLE_DEVICES=${devices[$rank]:?Missing allocated GPU for local rank}
else
    export CUDA_VISIBLE_DEVICES=$rank
fi
exec ./neko tgv.case
SH
    chmod +x rank.sh
    UCX_TLS=self,sm,rc,cuda_copy,cuda_ipc "${launcher[@]}" -n 1 ./rank.sh > one-gpu.log 2>&1
    UCX_TLS=self,sm,rc,cuda_copy,cuda_ipc "${launcher[@]}" -n 2 ./rank.sh > two-gpu.log 2>&1
)

"$KEZ_SYSTEM/bin/python3" - "$output" <<'PY'
from pathlib import Path
import math, re, sys
root = Path(sys.argv[1])
def lammps(name):
    text = (root / 'lammps' / name).read_text()
    values = re.findall(r'^\s*200\s+([-+\deE.]+)\s+([-+\deE.]+)\s+([-+\deE.]+)\s+([-+\deE.]+)\s+([-+\deE.]+)\s*$', text, re.M)
    assert len(values) == 1, 'LAMMPS did not reach step 200'
    return list(map(float, values[0]))
cpu, gpu = lammps('cpu.log'), lammps('gpu.log')
assert all(math.isfinite(x) for x in cpu + gpu)
assert all(math.isclose(a, b, rel_tol=1e-6, abs_tol=1e-7) for a, b in zip(cpu, gpu)), (cpu, gpu)
print('LAMMPS: 32,000 atoms, 200 steps, CPU/two-GPU thermodynamics agree:', cpu)
for name in ('cpu.png', 'melt.png'):
    assert (root / 'lammps' / name).read_bytes().startswith(b'\x89PNG\r\n\x1a\n')
for name in ('cpu.jpg', 'melt.jpg'):
    data = (root / 'lammps' / name).read_bytes()
    assert data.startswith(b'\xff\xd8') and data.endswith(b'\xff\xd9')
def neko(name):
    text = (root / 'neko' / name).read_text()
    values = re.findall(r'POST: t:\s*([-+\deE.]+)\s+Ekin:\s*([-+\deE.]+)\s+enst:\s*([-+\deE.]+)', text)
    assert len(values) >= 2, 'Neko did not reach the final diagnostics'
    final = list(map(float, values[-1]))
    assert math.isclose(final[0], 0.5, abs_tol=1e-8)
    assert all(math.isfinite(value) and value > 0 for value in final)
    return final
one, two = neko('one-gpu.log'), neko('two-gpu.log')
assert all(math.isclose(a, b, rel_tol=1e-5, abs_tol=1e-8) for a, b in zip(one, two)), (one, two)
print('Neko: 512 elements, 50 steps, one/two-GPU energy and enstrophy agree:', two)
PY
success "Large application GPU tests with private glibc passed; logs: $output"
