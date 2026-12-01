#!/usr/bin/env bash

# Run with the producer prefix unavailable to prove this tree is independent.
set -Eeuo pipefail
script_dir=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
source "${script_dir}/../scripts/colored_io.sh"
if [[ $# != 1 || ! -x $1/bin/gcc ]]; then
    error "Usage: system_image_smoke.sh <inflated-system-prefix>"
    exit 2
fi
prefix=$(cd "$1" && pwd -P)
export KEZ_SYSTEM="$prefix" PATH="$prefix/bin:/usr/bin:/bin"
unset LD_LIBRARY_PATH LD_PRELOAD PYTHONHOME PYTHONPATH
scratch=$(mktemp -d)
trap 'rm -rf "$scratch"' EXIT

CC="$prefix/bin/gcc" bash "$script_dir/private_glibc_smoke.sh"
cat > "$scratch/cxx.cpp" <<'CPP'
#include <gnu/libc-version.h>
#include <iostream>
#include <numeric>
#include <thread>
#include <vector>
int main() {
    std::vector<int> values{1, 2, 3, 4};
    int total = 0;
    std::thread worker([&] { total = std::accumulate(values.begin(), values.end(), 0); });
    worker.join();
    if (total != 10) return 1;
    std::cout << "C++ threads and LTO: glibc=" << gnu_get_libc_version() << '\n';
}
CPP
"$prefix/bin/g++" -std=c++17 -O2 -flto -pthread "$scratch/cxx.cpp" -o "$scratch/cxx"
"$scratch/cxx"
cat > "$scratch/fortran.f90" <<'F90'
program image_fortran
  use omp_lib
  implicit none
  integer :: count
  count = 0
!$omp parallel reduction(+:count)
  count = count + 1
!$omp end parallel
  if (count /= 2) stop 1
  print *, 'Fortran/OpenMP threads:', count
end program
F90
"$prefix/bin/gfortran" -fopenmp -O2 -flto "$scratch/fortran.f90" -o "$scratch/fortran"
OMP_NUM_THREADS=2 "$scratch/fortran"

# A package must be able to build a different version of a system library.
# Explicit -L options must win over the compiler's private fallback directories.
printf '%s\n' 'int kez_local_z(void) { return 0; }' > "$scratch/z.c"
"$prefix/bin/gcc" -c "$scratch/z.c" -o "$scratch/z.o"
"$prefix/bin/ar" rcs "$scratch/libz.a" "$scratch/z.o"
printf '%s\n' 'extern int kez_local_z(void); int main(void) { return kez_local_z(); }' > "$scratch/local.c"
"$prefix/bin/gcc" "$scratch/local.c" -L"$scratch" -lz -o "$scratch/local"
"$scratch/local"

mkdir "$scratch/project"
cp "$scratch/local.c" "$scratch/project/main.c"
cat > "$scratch/project/CMakeLists.txt" <<'CMAKE'
cmake_minimum_required(VERSION 3.20)
project(image_build_tools C)
add_executable(image_build main.c)
CMAKE
printf '%s\n' 'int main(void) { return 0; }' > "$scratch/project/main.c"
"$prefix/bin/cmake" -S "$scratch/project" -B "$scratch/cmake-build" -G Ninja
"$prefix/bin/cmake" --build "$scratch/cmake-build"
"$scratch/cmake-build/image_build"
printf "%s\n" "project('image_build_tools', 'c')" "executable('image_build', 'main.c')" > "$scratch/project/meson.build"
"$prefix/bin/meson" setup "$scratch/meson-build" "$scratch/project"
"$prefix/bin/ninja" -C "$scratch/meson-build"
"$scratch/meson-build/image_build"

cat > "$scratch/png.c" <<'C'
#include <png.h>
#include <string.h>
int main(int argc, char **argv) {
    png_image image = {0};
    const unsigned char pixels[] = {255, 0, 0, 0, 255, 0, 0, 0, 255, 127, 63, 31};
    unsigned char decoded[sizeof(pixels)];
    image.version = PNG_IMAGE_VERSION;
    image.width = image.height = 2;
    image.format = PNG_FORMAT_RGB;
    if (argc != 2 || !png_image_write_to_file(&image, argv[1], 0, pixels, 0, 0)) return 1;
    if (!png_image_begin_read_from_file(&image, argv[1])) return 2;
    image.format = PNG_FORMAT_RGB;
    if (!png_image_finish_read(&image, 0, decoded, 0, 0)) return 3;
    png_image_free(&image);
    return memcmp(pixels, decoded, sizeof(pixels)) != 0;
}
C
"$prefix/bin/gcc" "$scratch/png.c" -lpng16 -o "$scratch/png"
"$scratch/png" "$scratch/image.png"
printf 'P6\n2 2\n255\n\377\000\000\000\377\000\000\000\377\177\077\037' > "$scratch/image.ppm"
"$prefix/bin/cjpeg" -outfile "$scratch/image.jpg" "$scratch/image.ppm"
"$prefix/bin/djpeg" -outfile "$scratch/decoded.ppm" "$scratch/image.jpg"
"$prefix/bin/nasm" -v

"$prefix/bin/python3" - <<'PY'
import bz2
import ctypes
import curses
import dbm.gnu
import dbm.ndbm
import _decimal
import lzma
from pathlib import Path
import readline
import sqlite3
import ssl
import sys
import uuid
from compression import zstd
payload = b'private system image' * 128
for module in (bz2, lzma, zstd):
    assert module.decompress(module.compress(payload)) == payload
callback = ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_int)(lambda value: value + 1)
assert callback(2) == 3
assert sqlite3.connect(':memory:').execute('select 1 + 2').fetchone()[0] == 3
ssl.create_default_context()
assert Path(ssl.get_default_verify_paths().cafile).is_file()
assert uuid.uuid4().version == 4
print('Python:', sys.version.split()[0], 'prefix=' + sys.prefix)
print('Python SSL:', ssl.OPENSSL_VERSION, 'SQLite:', sqlite3.sqlite_version)
PY
KEZ_IMAGE_PREFIX="$prefix" "$prefix/bin/perl" -MConfig -MCwd=abs_path -MDigest::SHA=sha256_hex \
    -e 'die "incorrect Perl prefix" unless abs_path($Config{prefix}) eq $ENV{KEZ_IMAGE_PREFIX}; print "Perl modules: ", sha256_hex("kez"), "\n";'
"$prefix/bin/pkg-config" --modversion libffi openssl sqlite3
for tool in cmake ninja rustc cargo uv meson git curl bash gawk tar; do
    "$prefix/bin/$tool" --version > "$scratch/version" 2>&1
    sed -n '1p' "$scratch/version"
done
"$prefix/bin/openssl" version
"$prefix/bin/id" -un
"$prefix/bin/kez_runtime" audit "$prefix" --system "$prefix"
success "Inflated system compiler, language runtimes and dependency closures passed"
