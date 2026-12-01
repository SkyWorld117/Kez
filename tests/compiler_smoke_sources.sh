#!/usr/bin/env bash

# Generate common language probes for compiler and command-renderer checks.
set -Eeuo pipefail
if [[ $# != 1 ]]; then
    printf 'Usage: %s <source-directory>\n' "$0" >&2
    exit 2
fi
sources=$1
mkdir -p "$sources"

cat > "$sources/runtime.c" <<'C'
#define _GNU_SOURCE
#include <gnu/libc-version.h>
#include <link.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static int inspect(struct dl_phdr_info *info, size_t size, void *argument) {
    const char *path = info->dlpi_name;
    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;
    const char *components[] = {"libc.so", "libm.so", "libmvec.so", "libpthread.so",
        "libdl.so", "librt.so", "libresolv.so", "libutil.so", "libanl.so", "ld-linux"};
    for (size_t i = 0; i < sizeof(components) / sizeof(components[0]); ++i) {
        if (strncmp(base, components[i], strlen(components[i]))) continue;
        char resolved[PATH_MAX], prefix[PATH_MAX];
        const char *expected = getenv("KEZ_SYSTEM");
        if (!expected || !realpath(expected, prefix) || !realpath(path, resolved) ||
            strncmp(resolved, prefix, strlen(prefix)) || resolved[strlen(prefix)] != '/') {
            fprintf(stderr, "Unexpected glibc component: %s\n", path);
            exit(1);
        }
        printf("  private: %s\n", resolved);
    }
    if (!strcmp(base, "libstdc++.so.6") || !strcmp(base, "libgcc_s.so.1")) {
        char resolved[PATH_MAX], prefix[PATH_MAX];
        const char *expected = getenv("KEZ_TEST_CXX_RUNTIME");
        if (!expected || !realpath(expected, prefix) || !realpath(path, resolved) ||
            strncmp(resolved, prefix, strlen(prefix)) || resolved[strlen(prefix)] != '/') {
            fprintf(stderr, "Unexpected GNU runtime: %s\n", path);
            exit(1);
        }
        printf("  GNU runtime: %s\n", resolved);
    }
    if (strstr(path, "/vendors/")) printf("  vendor: %s\n", path);
    return 0;
}
void kez_report(void) {
    printf("headers=%d.%d runtime=%s\n", __GLIBC__, __GLIBC_MINOR__, gnu_get_libc_version());
#ifdef KEZ_PRIVATE
    char expected[32];
    snprintf(expected, sizeof(expected), "%d.%d", __GLIBC__, __GLIBC_MINOR__);
    if (strcmp(expected, gnu_get_libc_version())) exit(1);
    dl_iterate_phdr(inspect, NULL);
#endif
}
C
cat > "$sources/c.c" <<'C'
#include <gnu/libc-version.h>
#include <omp.h>
#include <stdio.h>
void kez_report(void);
int main(void) {
    long long total = 0;
    int threads = 0;
#pragma omp parallel reduction(+:total)
    {
#pragma omp single
        threads = omp_get_num_threads();
#pragma omp for
        for (int i = 1; i <= 100000; ++i) total += i;
    }
    if (threads != 2 || total != 5000050000LL) return 1;
    printf("C/OpenMP: threads=%d sum=%lld headers=%d.%d\n", threads, total, __GLIBC__, __GLIBC_MINOR__);
    kez_report();
}
C
cat > "$sources/cxx.cpp" <<'CPP'
#include <gnu/libc-version.h>
#include <omp.h>
#include <iostream>
#include <numeric>
#include <string>
#include <thread>
#include <vector>
extern "C" void kez_report(void);
int main() {
    std::vector<long long> values(100000);
    std::thread initialize([&] { std::iota(values.begin(), values.end(), 1LL); });
    initialize.join();
    long long total = 0;
    int threads = 0;
#pragma omp parallel reduction(+:total)
    {
#pragma omp single
        threads = omp_get_num_threads();
#pragma omp for
        for (int i = 0; i < 100000; ++i) total += values[i];
    }
    if (threads != 2 || total != 5000050000LL) return 1;
    std::cout << "C++17/threads/OpenMP: " << threads << " threads, sum=" << total
              << ", headers=" << __GLIBC__ << '.' << __GLIBC_MINOR__ << '\n';
    kez_report();
}
CPP
cat > "$sources/fortran.f90" <<'F90'
program vendor_fortran
  use iso_c_binding
  use omp_lib
  implicit none
  interface
    subroutine kez_report() bind(C)
    end subroutine
  end interface
  integer :: i, threads
  integer(c_int64_t) :: total
  real(c_double), allocatable :: values(:)
  allocate(values(100000))
  total = 0
  threads = 0
!$omp parallel reduction(+:total)
!$omp single
  threads = omp_get_num_threads()
!$omp end single
!$omp do
  do i = 1, size(values)
    values(i) = real(i, c_double)
    total = total + int(values(i), c_int64_t)
  end do
!$omp end do
!$omp end parallel
  if (threads /= 2 .or. total /= 5000050000_c_int64_t) stop 1
  print *, 'Fortran/OpenMP:', threads, ' threads; sum=', total
  call kez_report()
end program
F90
