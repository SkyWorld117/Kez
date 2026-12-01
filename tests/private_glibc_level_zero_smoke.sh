#!/usr/bin/env bash

# Check the loader and Intel MPI's plugin without requiring Intel GPU hardware.
set -Eeuo pipefail
source "$(dirname "${BASH_SOURCE[0]}")/../scripts/colored_io.sh"
: "${KEZ_SYSTEM:?Source setup-env.sh first}"
: "${KEZ_HOME:?}"
: "${KEZ_WORKDIR:?}"
if [[ $# -lt 2 || $# -gt 3 ]]; then
    error "Usage: private_glibc_level_zero_smoke.sh <level-zero-prefix> <oneapi-prefix> [output]"
    exit 2
fi
loader=$(realpath "$1/lib/libze_loader.so.1")
sdk=$(realpath "$2")
output=${3:-$KEZ_HOME/.cache/level-zero/runtime}
mkdir -p "$output"
output=$(realpath "$output")
cxx=${KEZ_TEST_CXX_RUNTIME:-$KEZ_SYSTEM}
export KEZ_TEST_CXX_RUNTIME=$cxx
unset LD_LIBRARY_PATH LD_PRELOAD LD_AUDIT
cat > "$output/probe.c" <<'C'
#define _GNU_SOURCE
#include <dlfcn.h>
#include <gnu/libc-version.h>
#include <level_zero/loader/ze_loader.h>
#include <limits.h>
#include <link.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int inspect(struct dl_phdr_info *info, size_t size, void *data) {
    (void)size; (void)data;
    const char *path=info->dlpi_name, *name=strrchr(path,'/');
    name=name ? name+1 : path;
    const char *root=NULL;
    const char *glibc[]={"libc.so.","libm.so.","libmvec.so.","libpthread.so.",
        "libdl.so.","librt.so.","libresolv.so.","libutil.so.","libanl.so.","ld-linux"};
    for (size_t i=0; i<sizeof(glibc)/sizeof(glibc[0]); ++i)
        if (!strncmp(name,glibc[i],strlen(glibc[i]))) root=getenv("KEZ_SYSTEM");
    if (!strncmp(name,"libstdc++.",strlen("libstdc++.")) || !strncmp(name,"libgcc_s.",9))
        root=getenv("KEZ_TEST_CXX_RUNTIME");
    if (root) {
        char actual[PATH_MAX], expected[PATH_MAX];
        if (!realpath(path,actual) || !realpath(root,expected) ||
            strncmp(actual,expected,strlen(expected)) || actual[strlen(expected)]!='/') {
            fprintf(stderr,"Unexpected runtime: %s\n",path); exit(1);
        }
        printf("runtime: %s\n",actual);
    }
    return 0;
}

int main(int argc, char **argv) {
    if (argc!=4) return 2;
    void *library=dlopen(argv[2],RTLD_NOW|RTLD_GLOBAL);
    if (!library) { fprintf(stderr,"dlopen: %s\n",dlerror()); return 1; }
    if (!strcmp(argv[1],"hook")) {
        library=dlopen("libze_loader.so.1",RTLD_NOW|RTLD_NOLOAD);
        if (!library) { fprintf(stderr,"MPI hook did not load Level Zero\n"); return 1; }
    }
    ze_result_t (*version_fn)(zel_component_version_t *)=dlsym(library,"zelGetLoaderVersion");
    ze_result_t (*init_fn)(ze_init_flags_t)=dlsym(library,"zeInit");
    ze_result_t (*drivers_fn)(uint32_t *,ze_driver_handle_t *)=dlsym(library,"zeDriverGet");
    if (!version_fn || !init_fn || !drivers_fn) return 1;
    Dl_info information;
    char actual[PATH_MAX], expected[PATH_MAX];
    if (!dladdr((void *)version_fn,&information) || !realpath(information.dli_fname,actual) ||
        !realpath(argv[3],expected) || strcmp(actual,expected)) return 1;
    zel_component_version_t version={0};
    if (version_fn(&version)!=ZE_RESULT_SUCCESS) return 1;
    printf("%s: loader=%s version=%d.%d.%d glibc=%s\n",argv[1],actual,
        version.component_lib_version.major,version.component_lib_version.minor,
        version.component_lib_version.patch,gnu_get_libc_version());
    const ze_result_t result=init_fn(ZE_INIT_FLAG_GPU_ONLY);
    if (result==ZE_RESULT_ERROR_UNINITIALIZED) {
        puts("No Level Zero GPU driver available; loader/API checks passed");
    } else if (result==ZE_RESULT_SUCCESS) {
        uint32_t count=0;
        if (drivers_fn(&count,NULL)!=ZE_RESULT_SUCCESS) return 1;
        printf("Level Zero driver count: %u\n",count);
    } else {
        fprintf(stderr,"Unexpected zeInit result: %#x\n",result); return 1;
    }
    return dl_iterate_phdr(inspect,NULL);
}
C
"$KEZ_SYSTEM/bin/gcc" -O2 -I"$1/include" "$output/probe.c" -ldl -o "$output/probe"
"$KEZ_HOME/bin/kez_runtime" finalize "$output" --system "$KEZ_SYSTEM" \
    --cxx-runtime-root "$cxx" --allow-root "$KEZ_WORKDIR/env" \
    --import-root "$KEZ_WORKDIR/env/vendors" --report "$output/audit.json"
"$output/probe" loader "$loader" "$loader"
"$output/probe" hook "$sdk/mpi/latest/lib/mpi/libmpi_ze_hooks.so" "$sdk/lib/libze_loader.so.1"
success "Level Zero loader and Intel MPI plugin checks passed"
