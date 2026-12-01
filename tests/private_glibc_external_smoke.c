/** @file private_glibc_external_smoke.c
 * @brief Exercise host RDMA and optional GDRCopy APIs with the private libc.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <gnu/libc-version.h>
#include <infiniband/verbs.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#ifdef HAVE_GDRCOPY
#include <gdrapi.h>
#endif

int main(void) {
    printf("External API runtime glibc: %s\n", gnu_get_libc_version());
    int count                   = 0;
    struct ibv_device** devices = ibv_get_device_list(&count);
    if (!devices || count == 0) {
        fprintf(stderr, "No accessible RDMA devices (errno=%d)\n", errno);
        return EXIT_FAILURE;
    }
    for (int index = 0; index < count; ++index) {
        struct ibv_context* context = ibv_open_device(devices[index]);
        struct ibv_device_attr attributes;
        if (!context || ibv_query_device(context, &attributes)) {
            fprintf(stderr, "Cannot query RDMA device %s (errno=%d)\n",
                    ibv_get_device_name(devices[index]), errno);
            return EXIT_FAILURE;
        }
        printf("RDMA device %s: firmware=%s ports=%u\n", ibv_get_device_name(devices[index]),
               attributes.fw_ver, attributes.phys_port_cnt);
        if (ibv_close_device(context)) return EXIT_FAILURE;
    }
    ibv_free_device_list(devices);
    Dl_info info;
    if (!dladdr(dlsym(RTLD_DEFAULT, "ibv_get_device_list"), &info)) return EXIT_FAILURE;
    printf("RDMA library: %s\n", info.dli_fname);
#ifdef HAVE_GDRCOPY
    int major = 0;
    int minor = 0;
    gdr_runtime_get_version(&major, &minor);
    if (major == 0 || !dladdr(dlsym(RTLD_DEFAULT, "gdr_runtime_get_version"), &info)) {
        return EXIT_FAILURE;
    }
    printf("GDRCopy userspace API: %d.%d; library=%s\n", major, minor, info.dli_fname);
    gdr_t handle = gdr_open();
    if (handle) {
        if (gdr_driver_get_version(handle, &major, &minor) || gdr_close(handle)) {
            return EXIT_FAILURE;
        }
        printf("GDRCopy driver API: %d.%d\n", major, minor);
    } else if (access("/dev/gdrdrv", F_OK) != 0) {
        printf("SKIP GDRCopy device operations: /dev/gdrdrv is absent\n");
    } else {
        fprintf(stderr, "GDRCopy device exists but gdr_open failed (errno=%d)\n", errno);
        return EXIT_FAILURE;
    }
#endif
    return EXIT_SUCCESS;
}
