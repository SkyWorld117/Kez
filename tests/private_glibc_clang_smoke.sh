#!/usr/bin/env bash

# Verify Clang/AOCC C, C++ and Fortran consumers, including GCC C++ ABI interop.
set -Eeuo pipefail
source "$(dirname "${BASH_SOURCE[0]}")/../scripts/colored_io.sh"
: "${KEZ_SYSTEM:?Source setup-env.sh first}"
: "${KEZ_HOME:?}"
if [[ $# -lt 1 || $# -gt 2 ]]; then
    error "Usage: private_glibc_clang_smoke.sh <compiler-prefix> [output-directory]"
    exit 2
fi
compiler=$(realpath "$1")
mkdir -p "${2:-.cache/clang-compat/results}"
output=$(realpath "${2:-.cache/clang-compat/results}")
runtime=${KEZ_TEST_CXX_RUNTIME:-$KEZ_SYSTEM}
mkdir -p "$output/source"
unset LD_LIBRARY_PATH LD_PRELOAD LD_AUDIT LIBRARY_PATH CPATH C_INCLUDE_PATH CPLUS_INCLUDE_PATH
export OMP_NUM_THREADS=2 OMP_DYNAMIC=FALSE

cat > "$output/source/report.c" <<'C'
#define _GNU_SOURCE
#include <gnu/libc-version.h>
#include <link.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static int inspect(struct dl_phdr_info *info, size_t size, void *argument) {
    const char *base = strrchr(info->dlpi_name, '/');
    if (!base) return 0;
    ++base;
    const char *expected = NULL;
    if (!strcmp(base, "libstdc++.so.6") || !strcmp(base, "libgcc_s.so.1"))
        expected = getenv("KEZ_TEST_CXX_RUNTIME");
    const char *glibc[] = {"libc.so", "libm.so", "libmvec.so", "libpthread.so", "libdl.so",
                          "librt.so", "libresolv.so", "libutil.so", "libanl.so", "ld-linux"};
    for (size_t i = 0; i < sizeof(glibc) / sizeof(glibc[0]); ++i)
        if (!strncmp(base, glibc[i], strlen(glibc[i]))) expected = getenv("KEZ_SYSTEM");
    if (expected) {
        char path[PATH_MAX], root[PATH_MAX];
        if (!realpath(expected, root) || !realpath(info->dlpi_name, path) ||
            strncmp(path, root, strlen(root)) || path[strlen(root)] != '/') {
            fprintf(stderr, "Unexpected runtime: %s\n", info->dlpi_name);
            exit(1);
        }
        printf("  runtime: %s\n", path);
    }
    return 0;
}
void report(void) {
    char headers[32];
    snprintf(headers, sizeof(headers), "%d.%d", __GLIBC__, __GLIBC_MINOR__);
    if (strcmp(headers, gnu_get_libc_version())) exit(1);
    printf("headers=%s runtime=%s\n", headers, gnu_get_libc_version());
    dl_iterate_phdr(inspect, NULL);
}
C
cat > "$output/source/c.c" <<'C'
#include <omp.h>
void report(void);
int main(void) {
    int threads = 0;
#pragma omp parallel reduction(+:threads)
    threads += 1;
    if (threads != 2) return 1;
    report();
}
C
cat > "$output/source/gcc.cpp" <<'CPP'
#include <stdexcept>
#include <string>
std::string gcc_message() { return "GCC C++ ABI"; }
void gcc_throw() { throw std::runtime_error(gcc_message()); }
CPP
"$KEZ_SYSTEM/bin/g++" -O2 -fPIC -c "$output/source/gcc.cpp" -o "$output/gcc.o"
"$KEZ_SYSTEM/bin/ar" rcs "$output/libgcc-bridge.a" "$output/gcc.o"
cat > "$output/source/cxx.cpp" <<'CPP'
#include <omp.h>
#include <stdexcept>
#include <string>
#include <thread>
extern "C" void report(void);
std::string gcc_message();
void gcc_throw();
int main() {
    int value = 0;
    std::thread worker([&] { value = 42; });
    worker.join();
    if (value != 42 || gcc_message() != "GCC C++ ABI") return 1;
    int threads = 0;
#pragma omp parallel reduction(+:threads)
    threads += 1;
    if (threads != 2) return 1;
    try { gcc_throw(); return 1; }
    catch (const std::runtime_error& error) {
        if (std::string(error.what()) != gcc_message()) return 1;
    }
    report();
}
CPP
cat > "$output/source/f.f90" <<'F'
program probe
  use omp_lib
  use iso_c_binding
  implicit none
  interface
    subroutine report() bind(C)
    end subroutine
  end interface
  integer :: i, total, threads
  total = 0
  threads = 0
  !$omp parallel reduction(+:total,threads)
  threads = threads + 1
  !$omp do
  do i=1,1000
    total = total + i
  end do
  !$omp end do
  !$omp end parallel
  if (threads /= 2 .or. total /= 500500) stop 1
  call report()
end program
F
cat > "$output/source/CMakeLists.txt" <<'CMAKE'
cmake_minimum_required(VERSION 3.20)
project(clang_runtime_probe C CXX Fortran)
include(CheckCXXSourceRuns)
check_cxx_source_runs("#include <cstdlib>\n#include <gnu/libc-version.h>\n#include <cstdio>\n#include <cstring>\nint main(){char v[32]; std::snprintf(v,sizeof(v),\"%d.%d\",__GLIBC__,__GLIBC_MINOR__); (void)arc4random(); return std::strcmp(v,gnu_get_libc_version());}" PRIVATE_CXX_HEADERS)
if(NOT PRIVATE_CXX_HEADERS)
  message(FATAL_ERROR "C++ stdlib.h does not match the private glibc")
endif()
find_package(OpenMP REQUIRED COMPONENTS C CXX Fortran)
add_library(report SHARED report.c)
target_link_libraries(report PRIVATE dl)
add_executable(probe-c c.c)
add_executable(probe-cxx cxx.cpp)
add_executable(probe-f f.f90)
foreach(language c cxx f)
  target_link_libraries(probe-${language} PRIVATE report)
  install(TARGETS probe-${language} DESTINATION bin)
endforeach()
target_link_libraries(probe-c PRIVATE OpenMP::OpenMP_C)
target_link_libraries(probe-cxx PRIVATE OpenMP::OpenMP_CXX ${GCC_BRIDGE})
target_link_libraries(probe-f PRIVATE OpenMP::OpenMP_Fortran)
install(TARGETS report DESTINATION lib)
CMAKE
"$KEZ_HOME/bin/kez_runtime" create-toolchain "$output/toolchain" --system "$KEZ_SYSTEM" \
    --compiler-kind clang --compiler-prefix "$compiler" --cxx-runtime-root "$runtime"
cmake -S "$output/source" -B "$output/build" -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_INSTALL_PREFIX="$output/install" -DCMAKE_INSTALL_RPATH="$output/install/lib" \
    -DCMAKE_C_COMPILER="$output/toolchain/bin/cc" \
    -DCMAKE_CXX_COMPILER="$output/toolchain/bin/c++" \
    -DCMAKE_Fortran_COMPILER="$output/toolchain/bin/fc" -DGCC_BRIDGE="$output/libgcc-bridge.a"
cmake --build "$output/build" --parallel 4
cmake --install "$output/build"
"$KEZ_HOME/bin/kez_runtime" finalize "$output/install" --system "$KEZ_SYSTEM" \
    --allow-root "$output" --allow-root "$compiler" --allow-root "$runtime" \
    --library-directory "$compiler/lib" --library-directory "$output/install/lib" \
    --cxx-runtime-root "$runtime" --report "$output/audit.json"
export KEZ_TEST_CXX_RUNTIME=$runtime
for language in c cxx f; do
    "$output/install/bin/probe-$language"
done
success "Clang C/C++/Fortran, OpenMP, private headers and GCC ABI checks passed: $compiler"
