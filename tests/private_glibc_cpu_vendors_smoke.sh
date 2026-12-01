#!/usr/bin/env bash

# Exercise host vendor tools and their CPU runtimes inside Kez applications.
set -Eeuo pipefail
script_dir=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
source "$script_dir/../scripts/colored_io.sh"
: "${KEZ_SYSTEM:?Source setup-env.sh first}"
: "${KEZ_HOME:?}"
: "${KEZ_WORKDIR:?}"
if [[ $# -lt 2 || $# -gt 3 ]]; then
    error "Usage: private_glibc_cpu_vendors_smoke.sh <nvhpc-compilers-prefix> <oneapi-prefix> [output-directory]"
    exit 2
fi
nv=$(realpath "$1")
oneapi=$(realpath "$2")
ic=$(realpath "$oneapi/compiler/latest")
mkl=$(realpath "$oneapi/mkl/latest")
tbb=$(realpath "$oneapi/tbb/latest")
mkdir -p "${3:-.cache/cpu-vendors/results}"
output=$(realpath "${3:-.cache/cpu-vendors/results}")
sources="$output/sources"
mkdir -p "$sources" "$output/host" "$output/kez" "$output/toolchains"
cxx_runtime=${KEZ_TEST_CXX_RUNTIME:-$KEZ_SYSTEM}
export KEZ_TEST_CXX_RUNTIME=$cxx_runtime
unset LD_LIBRARY_PATH LD_PRELOAD LD_AUDIT LIBRARY_PATH CPATH C_INCLUDE_PATH CPLUS_INCLUDE_PATH
export OMP_NUM_THREADS=2 OMP_DYNAMIC=FALSE MKL_NUM_THREADS=2 MKL_DYNAMIC=FALSE
export OPENBLAS_NUM_THREADS=2
private_path=$PATH
sha256sum "$nv/bin/"{nvc,nvc++,nvfortran} "$ic/bin/"{icx,icpx,ifx} > "$output/compiler-tools.sha256"

# Check the CPU component exports with the same vendor policy used at install
# time. The common oneAPI directory resolves dependencies in sibling components;
# it does not select unrelated GPU plugins as roots for these component audits.
for component in "$nv" "$ic" "$mkl" "$tbb"; do
    case $component in
        "$nv") name=nvhpc ;;
        "$ic") name=oneapi-compiler ;;
        "$mkl") name=oneapi-mkl ;;
        "$tbb") name=oneapi-tbb ;;
    esac
    "$KEZ_HOME/bin/kez_runtime" audit "$component" --system "$KEZ_SYSTEM" --vendor \
        --allow-root "$KEZ_WORKDIR/env" --import-root "$KEZ_WORKDIR/env/vendors" \
        --library-directory "$component/lib" --library-directory "$oneapi/$(basename "$ic")/lib" \
        --cxx-runtime-root "$cxx_runtime" --report "$output/$name-exports-audit.json"
done

bash "$script_dir/compiler_smoke_sources.sh" "$sources"
cat > "$sources/abi.cpp" <<'CPP'
#include <string>
std::string vendor_join(const std::string& input) { return std::string("vendor:") + input; }
CPP
cat > "$sources/consumer.cpp" <<'CPP'
#include <iostream>
#include <string>
std::string vendor_join(const std::string&);
extern "C" void kez_report(void);
int main() {
    const auto result = vendor_join("kez ABI");
    if (result != "vendor:kez ABI") return 1;
    std::cout << "Cross-compiler std::string ABI: " << result << '\n';
    kez_report();
}
CPP
cat > "$sources/mkl.c" <<'C'
#include <math.h>
#include <mkl.h>
#include <stdio.h>
#include <stdlib.h>
void kez_report(void);
int main(void) {
    const MKL_INT n = 128;
    double *a = malloc(n*n*sizeof(double)), *b = malloc(n*n*sizeof(double));
    double *c = calloc(n*n, sizeof(double));
    if (!a || !b || !c) return 1;
    for (int i=0; i<n; ++i) for (int j=0; j<n; ++j) { a[i*n+j]=i+1; b[i*n+j]=j+1; }
    cblas_dgemm(CblasRowMajor, CblasNoTrans, CblasNoTrans, n,n,n,1,a,n,b,n,0,c,n);
    for (int i=0; i<n; ++i) for (int j=0; j<n; ++j)
        if (fabs(c[i*n+j] - (double)n*(i+1)*(j+1)) > 1e-9) return 2;
    printf("oneMKL DGEMM: %dx%d passed; max threads=%d\n", n,n,mkl_get_max_threads());
    kez_report();
    free(a); free(b); free(c);
}
C
cat > "$sources/tbb.cpp" <<'CPP'
#include <oneapi/tbb/blocked_range.h>
#include <oneapi/tbb/global_control.h>
#include <oneapi/tbb/parallel_reduce.h>
#include <functional>
#include <iostream>
extern "C" void kez_report(void);
int main() {
    oneapi::tbb::global_control limit(oneapi::tbb::global_control::max_allowed_parallelism, 2);
    const auto total = oneapi::tbb::parallel_reduce(oneapi::tbb::blocked_range<int>(1,1000001),
        0LL, [](const auto& range, long long value) {
            for (int i=range.begin(); i<range.end(); ++i) value += i;
            return value;
        }, std::plus<long long>());
    if (total != 500000500000LL) return 1;
    std::cout << "oneTBB parallel reduction: " << total << '\n';
    kez_report();
}
CPP

/usr/bin/gcc -O2 -c "$sources/runtime.c" -o "$output/host/runtime.o"
"$KEZ_SYSTEM/bin/gcc" -O2 -DKEZ_PRIVATE -c "$sources/runtime.c" -o "$output/kez/runtime.o"
for suite in nvhpc oneapi; do
    case $suite in
        nvhpc)
            cc="$nv/bin/nvc"; cxx="$nv/bin/nvc++"; fc="$nv/bin/nvfortran"
            omp=(-mp=multicore); fort_extra=(-Bdynamic)
            kind=nvhpc; compiler_prefix=$nv
            runtime_lib="$nv/lib"
            ;;
        oneapi)
            cc="$ic/bin/icx"; cxx="$ic/bin/icpx"; fc="$ic/bin/ifx"
            omp=(-qopenmp); fort_extra=(-shared-intel)
            kind=intel; compiler_prefix=$ic
            runtime_lib="$ic/lib"
            ;;
    esac
    host_cc=$cc; host_cxx=$cxx; host_fc=$fc
    "$KEZ_HOME/bin/kez_runtime" create-toolchain "$output/toolchains/$suite" \
        --system "$KEZ_SYSTEM" --compiler-kind "$kind" --compiler-prefix "$compiler_prefix" \
        --cxx-runtime-root "$cxx_runtime"
    mkdir -p "$output/host/$suite" "$output/kez/$suite"
    for mode in host kez; do
        cc=$host_cc; cxx=$host_cxx; fc=$host_fc
        unset NVLOCALRC
        export PATH=/usr/bin:/bin
        if [[ $mode == kez ]]; then
            export PATH=$private_path
            cc="$output/toolchains/$suite/bin/cc"
            cxx="$output/toolchains/$suite/bin/c++"
            fc="$output/toolchains/$suite/bin/fc"
        fi
        info "Building $suite $mode C, C++ and Fortran programs"
        "$cc" -O2 "${omp[@]}" "$sources/c.c" "$output/$mode/runtime.o" \
            -Wl,-rpath,"$runtime_lib" -o "$output/$mode/$suite/c"
        "$cxx" -O2 -std=c++17 -pthread "${omp[@]}" "$sources/cxx.cpp" \
            "$output/$mode/runtime.o" -Wl,-rpath,"$runtime_lib" -o "$output/$mode/$suite/cxx"
        "$fc" -O2 "${omp[@]}" "${fort_extra[@]}" "$sources/fortran.f90" \
            "$output/$mode/runtime.o" -Wl,-rpath,"$runtime_lib" -o "$output/$mode/$suite/fortran"
    done
    export PATH=$private_path
    unset NVLOCALRC
    "$cxx" -O2 -std=c++17 -shared -fPIC "$sources/abi.cpp" \
        -Wl,-soname,libvendor_abi.so -Wl,-rpath,"$runtime_lib" \
        -o "$output/kez/$suite/libvendor_abi.so"
    gnu_compilers=("$KEZ_SYSTEM/bin/g++")
    if [[ $cxx_runtime != "$KEZ_SYSTEM" && -x $cxx_runtime/bin/g++ ]]; then
        gnu_compilers+=("$cxx_runtime/bin/g++")
    fi
    for gcc in "${gnu_compilers[@]}"; do
        [[ -x $gcc ]] || continue
        version=$("$gcc" -dumpfullversion)
        "$gcc" -O2 -std=c++17 "$sources/consumer.cpp" "$output/kez/runtime.o" \
            -L"$output/kez/$suite" -lvendor_abi -Wl,-rpath,"$output/kez/$suite" \
            -Wl,-rpath-link,"$runtime_lib" \
            -o "$output/kez/$suite/gcc-$version-consumer"
    done
    unset NVLOCALRC
    "$KEZ_HOME/bin/kez_runtime" finalize "$output/kez/$suite" --system "$KEZ_SYSTEM" \
        --allow-root "$KEZ_WORKDIR/env" --import-root "$KEZ_WORKDIR/env/vendors" \
        --library-directory "$runtime_lib" --cxx-runtime-root "$cxx_runtime" --report "$output/$suite-audit.json"
    for mode in host kez; do
        for language in c cxx fortran; do
            info "Running $suite $mode $language"
            "$output/$mode/$suite/$language"
        done
    done
    for consumer in "$output/kez/$suite/"gcc-*-consumer; do "$consumer"; done
done

for mode in host kez; do
    gcc=/usr/bin/gcc
    export PATH=/usr/bin:/bin
    if [[ $mode == kez ]]; then gcc="$KEZ_SYSTEM/bin/gcc"; export PATH=$private_path; fi
    "$gcc" -O2 -I"$mkl/include" "$sources/mkl.c" "$output/$mode/runtime.o" \
        -L"$mkl/lib" -Wl,-rpath,"$mkl/lib" -lmkl_rt -lpthread -lm -ldl -o "$output/$mode/mkl"
done
export PATH=$private_path
"$KEZ_SYSTEM/bin/g++" -O2 -std=c++17 -I"$tbb/include" "$sources/tbb.cpp" \
    "$output/kez/runtime.o" -L"$tbb/lib" -Wl,-rpath,"$tbb/lib" -ltbb -pthread -o "$output/kez/tbb"
"$KEZ_HOME/bin/kez_runtime" finalize "$output/kez" --system "$KEZ_SYSTEM" \
    --allow-root "$KEZ_WORKDIR/env" --import-root "$KEZ_WORKDIR/env/vendors" \
    --library-directory "$nv/lib" --library-directory "$ic/lib" --library-directory "$mkl/lib" \
    --library-directory "$tbb/lib" --cxx-runtime-root "$cxx_runtime" --report "$output/all-audit.json"
for mode in host kez; do
    for threading in SEQUENTIAL GNU; do
        info "Running oneMKL in $mode with $threading threading"
        MKL_THREADING_LAYER=$threading "$output/$mode/mkl"
    done
done
"$output/kez/tbb"
sha256sum -c "$output/compiler-tools.sha256"
success "CPU vendor compiler/runtime tests passed; logs and binaries: $output"
