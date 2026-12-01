#!/usr/bin/env bash

# Build host-runtime tools capable of compiling the selected private glibc.
# These are temporary build inputs, separate from the final private-runtime GCC.
set -Eeuo pipefail
source "$(dirname "${BASH_SOURCE[0]}")/../scripts/colored_io.sh"

: "${KEZ_HOME:?}"
: "${KEZ_WORKDIR:?}"
: "${KEZ_SYSTEM:?}"
: "${KEZ_SYSTEM_TMP:?}"
: "${KEZ_NPROC:?}"

seed_prefix="${KEZ_SYSTEM}/.seed"
gcc_version=$(yq -r '.bootstrap-toolchain.gcc' "${KEZ_HOME}/manifest.yaml")
binutils_version=$(yq -r '.bootstrap-toolchain.binutils' "${KEZ_HOME}/manifest.yaml")

# Do not inherit tools or libraries from an earlier Kez environment.
export PATH=/usr/bin:/bin
export CC=/usr/bin/gcc CXX=/usr/bin/g++ FC=/usr/bin/gfortran
unset CFLAGS CXXFLAGS CPPFLAGS LDFLAGS LIBRARY_PATH LD_LIBRARY_PATH LD_PRELOAD
unset CPATH C_INCLUDE_PATH CPLUS_INCLUDE_PATH GCC_EXEC_PREFIX COMPILER_PATH

info "Building host-runtime binutils ${binutils_version} and GCC ${gcc_version}..."
mkdir -p "${seed_prefix}" binutils-source binutils-build gcc-source gcc-build
curl -fL --retry 2 "https://ftp.gnu.org/gnu/binutils/binutils-${binutils_version}.tar.xz" \
    -o binutils.tar.xz
tar -xf binutils.tar.xz --strip-components=1 -C binutils-source
cd binutils-build
../binutils-source/configure --prefix="${seed_prefix}" --disable-nls \
    --disable-multilib --disable-gprofng --disable-werror --without-debuginfod
make -j"${KEZ_NPROC}"
make install
cd ..

# Kez's source cache may already contain the compiler requested for this stage.
if [[ -f ${KEZ_WORKDIR}/.cache/gcc-${gcc_version}.tar.gz ]]; then
    tar -xf "${KEZ_WORKDIR}/.cache/gcc-${gcc_version}.tar.gz" \
        --strip-components=1 -C gcc-source
else
    curl -fL --retry 2 \
        "https://ftp.gnu.org/gnu/gcc/gcc-${gcc_version}/gcc-${gcc_version}.tar.xz" \
        -o gcc.tar.xz
    tar -xf gcc.tar.xz --strip-components=1 -C gcc-source
fi
cd gcc-source
./contrib/download_prerequisites --no-isl
cd ../gcc-build
export PATH="${seed_prefix}/bin:/usr/bin:/bin"
export LD_RUN_PATH="${seed_prefix}/lib64:${seed_prefix}/lib"
../gcc-source/configure --prefix="${seed_prefix}" --enable-languages=c,c++,fortran \
    --disable-bootstrap --disable-multilib --disable-nls --disable-libsanitizer \
    --with-as="${seed_prefix}/bin/as" --with-ld="${seed_prefix}/bin/ld" \
    --with-specs="%{!static:%{!static-pie:%{!nostdlib:%{!nostartfiles:-Wl,-rpath,${seed_prefix}/lib64 -Wl,-rpath,${seed_prefix}/lib}}}}"
make -j"${KEZ_NPROC}"
make install
