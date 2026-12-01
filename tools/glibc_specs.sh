#!/usr/bin/env bash

# Emit GCC driver defaults for the private runtime. -B selects glibc's startup
# objects while retaining GCC's own crtbegin/crtend and runtime search paths.
# The later --dynamic-linker overrides the target's built-in interpreter.
# Keep glibc after GCC's C++ headers so their include_next directives find it.
# Mark /usr/include as a system fallback so an external package's explicit
# -I/usr/include cannot move host libc headers ahead of the private headers.
set -Eeuo pipefail
source "$(dirname "${BASH_SOURCE[0]}")/../scripts/colored_io.sh"

if [[ $# -lt 1 || $# -gt 2 || -z $1 || $1 == / || $1 != /* || $1 == *[[:space:]]* ||
      ( $# == 2 && $2 != --driver-flags ) ]]; then
    error "Usage: glibc_specs.sh <glibc-prefix-without-whitespace> [--driver-flags]"
    exit 2
fi

glibc_prefix=$1
case $(uname -m) in
    x86_64) loader=ld-linux-x86-64.so.2 ;;
    aarch64) loader=ld-linux-aarch64.so.1 ;;
    *) error "Unsupported private glibc architecture: $(uname -m)"; exit 2 ;;
esac
if [[ ! -f $glibc_prefix/lib/$loader || ! -f $glibc_prefix/lib/crt1.o ]]; then
    error "Incomplete private glibc installation: ${glibc_prefix}"
    exit 1
fi

if [[ ${2:-} == --driver-flags ]]; then
    printf '%s\n' "-B${glibc_prefix}/lib/ -idirafter ${glibc_prefix}/include -idirafter /usr/include %{!static:%{!static-pie:%{!nostdlib:%{!nostartfiles:-Wl,--dynamic-linker,${glibc_prefix}/lib/${loader} -Wl,-rpath,${glibc_prefix}/lib}}}}"
    exit 0
fi

# Distro roots from hardware-package flags must remain fallback directories.
# GCC/ld already search these roots; removing their explicit -L form lets the
# private -B directory precede them without shadowing a package's own -L paths.
printf '*self_spec:\n+ %%<L/usr/lib %%<L/usr/lib64 %%<L/lib %%<L/lib64 %%<L/usr/lib/x86_64-linux-gnu %%<L/usr/lib/aarch64-linux-gnu %%<L/lib/x86_64-linux-gnu %%<L/lib/aarch64-linux-gnu -B%s/lib/ -idirafter %s/include -idirafter /usr/include\n\n' \
    "${glibc_prefix}" "${glibc_prefix}"
# -B already supplies the library directory after explicit -L options. Adding
# -L here would shadow a package's own libraries while building a newer version.
printf '*link:\n+ %%{!static:%%{!static-pie:%%{!nostdlib:%%{!nostartfiles:--dynamic-linker %s/lib/%s -rpath %s/lib}}}}\n\n' \
    "${glibc_prefix}" "${loader}" "${glibc_prefix}"
