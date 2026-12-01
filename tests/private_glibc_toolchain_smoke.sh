#!/usr/bin/env bash

# Exercise the production command renderer and configure-time execution with
# vendor compilers. The temporary recipe database overlays the real recipes.
set -Eeuo pipefail
: "${KEZ_HOME:?Source setup-env.sh first}"
: "${KEZ_WORKDIR:?}"
: "${KEZ_TEST_CXX_RUNTIME:?Select the Kez GNU runtime used by this test}"
if [[ $# -lt 2 || ! -x $KEZ_TEST_CXX_RUNTIME/bin/gcc ]]; then
    printf 'Usage: %s <output-directory> <compiler@version>...\n' "$0" >&2
    printf 'KEZ_TEST_CXX_RUNTIME must name an installed full GCC prefix.\n' >&2
    exit 2
fi
script_dir=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
output=$1
shift
runtime_version=$("$KEZ_TEST_CXX_RUNTIME/bin/gcc" -dumpfullversion)
mkdir -p "$output/database/compatibility-probe" "$output/source"
output=$(realpath "$output")
for package in "$KEZ_HOME/database/"*; do
    ln -sfn "$package" "$output/database/$(basename "$package")"
done
bash "$script_dir/compiler_smoke_sources.sh" "$output/source"
cat > "$output/source/CMakeLists.txt" <<'CMAKE'
cmake_minimum_required(VERSION 3.20)
project(kez_vendor_defaults LANGUAGES C CXX Fortran)
find_package(OpenMP REQUIRED COMPONENTS C CXX Fortran)
find_package(Threads REQUIRED)
include(CheckCSourceRuns)
set(CMAKE_REQUIRED_FLAGS "-I/usr/include")
if(CMAKE_C_COMPILER_ID STREQUAL "IntelLLVM")
  string(APPEND CMAKE_REQUIRED_FLAGS " -Werror")
endif()
check_c_source_runs([=[
#include <gnu/libc-version.h>
#include <stdio.h>
#include <string.h>
int main(void) {
  char version[32];
  snprintf(version, sizeof(version), "%d.%d", __GLIBC__, __GLIBC_MINOR__);
  return strcmp(gnu_get_libc_version(), version);
}
]=] PRIVATE_RUNTIME)
if(NOT PRIVATE_RUNTIME)
  message(FATAL_ERROR "Configure-time executable did not use Kez headers and glibc")
endif()
include(CheckCXXSourceRuns)
check_cxx_source_runs([=[
#include <cstdlib>
#include <gnu/libc-version.h>
#include <cstdio>
#include <cstring>
int main() {
  char version[32];
  std::snprintf(version, sizeof(version), "%d.%d", __GLIBC__, __GLIBC_MINOR__);
#if __GLIBC_PREREQ(2, 36)
  (void)arc4random();
#endif
  return std::strcmp(version, gnu_get_libc_version());
}
]=] PRIVATE_CXX_HEADERS)
if(NOT PRIVATE_CXX_HEADERS)
  message(FATAL_ERROR "Private C++ header ordering or configure-time runtime failed")
endif()
add_executable(c-probe c.c runtime.c)
add_executable(cxx-probe cxx.cpp runtime.c)
add_executable(fortran-probe fortran.f90 runtime.c)
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/override.c" "int kez_local_z(void) { return 0; }\n")
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/override-main.c" "extern int kez_local_z(void); int main(void) { return kez_local_z(); }\n")
add_library(private_z STATIC "${CMAKE_CURRENT_BINARY_DIR}/override.c")
set_target_properties(private_z PROPERTIES OUTPUT_NAME z ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/override")
add_executable(local-library-probe "${CMAKE_CURRENT_BINARY_DIR}/override-main.c")
add_dependencies(local-library-probe private_z)
target_link_libraries(local-library-probe PRIVATE "-L${CMAKE_CURRENT_BINARY_DIR}/override" z)
target_compile_features(cxx-probe PRIVATE cxx_std_17)
target_link_libraries(c-probe PRIVATE OpenMP::OpenMP_C)
target_link_libraries(cxx-probe PRIVATE OpenMP::OpenMP_CXX Threads::Threads)
target_link_libraries(fortran-probe PRIVATE OpenMP::OpenMP_Fortran)
foreach(target c-probe cxx-probe fortran-probe)
  target_compile_definitions(${target} PRIVATE KEZ_PRIVATE)
endforeach()
install(TARGETS c-probe cxx-probe fortran-probe local-library-probe DESTINATION bin)
CMAKE
cat > "$output/database/compatibility-probe/latest.yaml" <<'YAML'
recipe:
    name: compatibility-probe
    type: package
    toolchain: cmake
    source:
        type: tarball
        releases:
            - version: '1.0'
              url: https://example.invalid/compatibility-probe.tar.gz
    build:
        configurations: {}
        stages:
            - target:
            - target: install
        postprocessing: |-
            ${compatibility-probe.prefix}/bin/c-probe
            ${compatibility-probe.prefix}/bin/cxx-probe
            ${compatibility-probe.prefix}/bin/fortran-probe
            ${compatibility-probe.prefix}/bin/local-library-probe
YAML
printf '\n    dependencies: [gcc@==%s]\n' "$runtime_version" >> "$output/database/compatibility-probe/latest.yaml"
export KEZ_DB="$output/database"
export OMP_NUM_THREADS=2 OMP_DYNAMIC=FALSE
for specification in "$@"; do
    family=${specification%%@*}
    kez install compatibility-probe --env "compat-$family-${runtime_version//./-}" --silence --force \
        --config "compatibility-probe.version=1.0@$output/source" \
        --config "compatibility-probe.compiler=$specification"
done
