#!/usr/bin/env bash

# Integration check after kez init. Optional arguments are external shared
# libraries to load, including hardware providers normally loaded by dlopen.
set -Eeuo pipefail
source "$(dirname "${BASH_SOURCE[0]}")/../scripts/colored_io.sh"
: "${KEZ_SYSTEM:?Source setup-env.sh first}"
: "${KEZ_WORKDIR:?}"
compiler=${CC:-${KEZ_WORKDIR}/env/system/bin/gcc}
scratch=$(mktemp -d)
trap 'rm -rf "$scratch"' EXIT

cat > "$scratch/probe.c" <<'C'
#define _GNU_SOURCE
#include <dlfcn.h>
#include <gnu/libc-version.h>
#include <link.h>
#include <netdb.h>
#include <pthread.h>
#include <pwd.h>
#include <grp.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *private_prefix;

static int inspect(struct dl_phdr_info *info, size_t size, void *data) {
    (void)size;
    (void)data;
    const char *name = strrchr(info->dlpi_name, '/');
    name = name ? name + 1 : info->dlpi_name;
    if (strcmp(name, "libc.so.6") == 0 || strcmp(name, "libm.so.6") == 0 ||
        strcmp(name, "libpthread.so.0") == 0 || strcmp(name, "libdl.so.2") == 0 ||
        strcmp(name, "librt.so.1") == 0 || strncmp(name, "ld-linux", 8) == 0) {
        char resolved[4096];
        if (!realpath(info->dlpi_name, resolved)) return 1;
        printf("runtime: %s\n", resolved);
        const size_t length = strlen(private_prefix);
        if (strncmp(resolved, private_prefix, length) != 0 || resolved[length] != '/') {
            fprintf(stderr, "Unexpected host glibc component: %s\n", info->dlpi_name);
            return 1;
        }
    }
    return 0;
}

static void *thread_main(void *value) { return value; }

int main(int argc, char **argv) {
    if (argc < 2) return 2;
    private_prefix = argv[1];
    char headers[32];
    snprintf(headers, sizeof(headers), "%d.%d", __GLIBC__, __GLIBC_MINOR__);
    printf("glibc headers: %s; runtime: %s\n", headers, gnu_get_libc_version());
    if (strcmp(headers, gnu_get_libc_version()) != 0) return 1;
    int parsed = 0;
    if (sscanf("39", "%d", &parsed) != 1 || parsed != 39) return 1;
    pthread_t thread;
    void *result = NULL;
    if (pthread_create(&thread, NULL, thread_main, argv) != 0 ||
        pthread_join(thread, &result) != 0 || result != argv) return 1;
    struct addrinfo *addresses = NULL;
    if (getaddrinfo("localhost", NULL, NULL, &addresses) != 0) return 1;
    freeaddrinfo(addresses);
    struct passwd *user = getpwuid(getuid());
    if (!user || !getpwnam(user->pw_name)) { perror("user lookup"); return 1; }
    printf("site user lookup: %s uid=%lu\n", user->pw_name, (unsigned long)getuid());
    struct group *group = getgrgid(getgid());
    if (!group) { perror("group lookup"); return 1; }
    printf("site group lookup: %s\n", group->gr_name);
    const char *names = getenv("KEZ_TEST_DNS_NAMES");
    char *copy = names ? strdup(names) : NULL;
    for (char *name = copy ? strtok(copy, " ,\t\r\n") : NULL; name; name = strtok(NULL, " ,\t\r\n")) {
        const int status = getaddrinfo(name, NULL, NULL, &addresses);
        if (status != 0) {
            fprintf(stderr, "Site hostname lookup failed: %s: %s\n", name, gai_strerror(status)); return 1;
        }
        freeaddrinfo(addresses);
        printf("site hostname lookup: %s\n", name);
    }
    free(copy);
    if (!dlopen("libm.so.6", RTLD_NOW | RTLD_GLOBAL)) return 1;
    for (int i = 2; i < argc; ++i) {
        if (!dlopen(argv[i], RTLD_NOW | RTLD_GLOBAL)) {
            fprintf(stderr, "dlopen %s: %s\n", argv[i], dlerror());
            return 1;
        }
        printf("loaded external library: %s\n", argv[i]);
    }
    return dl_iterate_phdr(inspect, NULL) != 0;
}
C

# RDMA recipes commonly add -I/usr/include. The compiler must still prefer
# its private libc headers when this explicit host include path is present.
"$compiler" -Wall -Wextra -I/usr/include -L/usr/lib64 \
    "$scratch/probe.c" -pthread -ldl -o "$scratch/probe"
interpreter=$(readelf -l "$scratch/probe" | sed -n 's/.*interpreter: \(.*\)]/\1/p')
interpreter=$(readlink -f "$interpreter")
if [[ $interpreter != "$KEZ_SYSTEM"/lib/ld-linux* ]]; then
    error "Unexpected ELF interpreter: $interpreter"
    exit 1
fi
info "ELF interpreter: $interpreter"
ldd_output=$("$KEZ_SYSTEM/bin/ldd" "$scratch/probe")
if [[ $ldd_output != *libc.so.6* || $ldd_output == *"not found"* ]]; then
    error "Private ldd failed to resolve the probe's libraries: $ldd_output"
    exit 1
fi
printf '%s\n' "$ldd_output"
"$scratch/probe" "$KEZ_SYSTEM" "$@"
cat > "$scratch/static.c" <<'C'
#include <gnu/libc-version.h>
#include <stdio.h>
#include <string.h>
int main(void) {
    char headers[32];
    snprintf(headers, sizeof(headers), "%d.%d", __GLIBC__, __GLIBC_MINOR__);
    printf("static PIE glibc: %s\n", gnu_get_libc_version());
    return strcmp(headers, gnu_get_libc_version()) != 0;
}
C
"$compiler" -fPIE -static-pie "$scratch/static.c" -o "$scratch/static"
"$scratch/static"
success "Private glibc headers, loader, threads, name lookup and library loading passed"
