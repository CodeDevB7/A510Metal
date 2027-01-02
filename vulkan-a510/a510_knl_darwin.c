/* SPDX-License-Identifier: MIT */
#include "a510_knl_darwin.h"

#ifdef __APPLE__

#include <dlfcn.h>
#include <mach/mach.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#define A510_TUNNEL_MAGIC 0x4E544E4Cu /* 'NTNL' */
#define A510_TUNNEL_PROBE 0xFFFFFFFFu
#define A510_MAP_WRITE_COMBINE 0x401u /* kIOMapAnywhere | kIOMapWriteCombineCache */
#define A510_MAP_READONLY      0x011u /* kIOMapAnywhere | kIOMapReadOnly */
#define A510_TUNNEL_MAX_IN     4088u  /* 4096 B MIG io_struct_inband_t minus 8 B tunnel hdr */

typedef void *(*CFMutableDictionaryFn)(const char *);
typedef unsigned (*IOServiceGetMatchingFn)(unsigned, void *);
typedef int (*IOServiceOpenFn)(unsigned, unsigned, uint32_t, unsigned *);
typedef int (*IOServiceCloseFn)(unsigned);
typedef int (*IOObjectReleaseFn)(unsigned);
typedef int (*IOConnectCallStructFn)(unsigned, uint32_t, const void *, size_t, void *, size_t *);
typedef int (*IOConnectMapMem64Fn)(unsigned, uint32_t, unsigned, uint64_t *, uint64_t *, uint32_t);
typedef int (*IOConnectUnmapMem64Fn)(unsigned, uint32_t, unsigned, uint64_t);

struct A510DarwinConn {
    void *iokit;
    IOServiceOpenFn service_open;
    IOServiceCloseFn service_close;
    IOObjectReleaseFn object_release;
    IOConnectCallStructFn call_struct;
    IOConnectMapMem64Fn map_mem64;
    IOConnectUnmapMem64Fn unmap_mem64;
    unsigned conn;
    uint32_t selector;
    bool tunnel;
    pthread_mutex_t lock;
};

static int darwin_call_struct(void *vctx,
                              uint32_t method,
                              const void *in_buf,
                              size_t in_size,
                              void *out_buf,
                              size_t out_size) {
    A510DarwinConn *c = (A510DarwinConn *)vctx;
    if (!c || !c->conn || !c->call_struct) {
        return -1;
    }
    size_t out_bytes = out_size;
    int kr;
    pthread_mutex_lock(&c->lock);
    if (!c->tunnel) {
        kr = c->call_struct(c->conn, method, in_buf, in_size,
                            out_size ? out_buf : NULL, out_size ? &out_bytes : NULL);
    } else {
        uint8_t buf[8u + A510_TUNNEL_MAX_IN];
        if (in_size > A510_TUNNEL_MAX_IN) {
            pthread_mutex_unlock(&c->lock);
            return -2;
        }
        uint32_t hdr[2] = { A510_TUNNEL_MAGIC, method };
        memcpy(buf, hdr, sizeof(hdr));
        if (in_size && in_buf) {
            memcpy(buf + sizeof(hdr), in_buf, in_size);
        }
        kr = c->call_struct(c->conn, c->selector, buf, sizeof(hdr) + in_size,
                            out_size ? out_buf : NULL, out_size ? &out_bytes : NULL);
    }
    pthread_mutex_unlock(&c->lock);
    return kr == 0 ? 0 : kr;
}

static void *darwin_map_token(void *vctx, uint32_t token, uint64_t bytes) {
    A510DarwinConn *c = (A510DarwinConn *)vctx;
    if (!c || !c->conn || !c->map_mem64 || token == 0u) {
        return NULL;
    }
    uint64_t addr = 0u;
    uint64_t len = 0u;
    int kr = c->map_mem64(c->conn, token, mach_task_self(), &addr, &len, A510_MAP_WRITE_COMBINE);
    if (kr != 0 || addr == 0u || len < bytes) {
        return NULL;
    }
    return (void *)(uintptr_t)addr;
}

static void darwin_unmap_token(void *vctx, uint32_t token, void *ptr, uint64_t bytes) {
    (void)bytes;
    A510DarwinConn *c = (A510DarwinConn *)vctx;
    if (!c || !c->conn || !c->unmap_mem64 || token == 0u || !ptr) {
        return;
    }
    (void)c->unmap_mem64(c->conn, token, mach_task_self(), (uint64_t)(uintptr_t)ptr);
}

static const void *darwin_map_status_page(void *vctx, uint64_t bytes) {
    A510DarwinConn *c = (A510DarwinConn *)vctx;
    if (!c || !c->conn || !c->map_mem64) {
        return NULL;
    }
    uint64_t addr = 0u;
    uint64_t len = 0u;
    int kr = c->map_mem64(c->conn, NativeAdrenoStatusPageType, mach_task_self(),
                          &addr, &len, A510_MAP_READONLY);
    if (kr != 0 || addr == 0u || len < bytes) {
        return NULL;
    }
    return (const void *)(uintptr_t)addr;
}

static void darwin_unmap_status_page(void *vctx, const void *ptr, uint64_t bytes) {
    (void)bytes;
    A510DarwinConn *c = (A510DarwinConn *)vctx;
    if (!c || !c->conn || !c->unmap_mem64 || !ptr) {
        return;
    }
    (void)c->unmap_mem64(c->conn, NativeAdrenoStatusPageType, mach_task_self(),
                         (uint64_t)(uintptr_t)ptr);
}

int a510_knl_darwin_open(A510DarwinConn **out_conn, A510KnlDevice *out_dev) {
    if (!out_conn || !out_dev) {
        return -1;
    }
    *out_conn = NULL;

    void *iokit = dlopen("/System/Library/Frameworks/IOKit.framework/IOKit", RTLD_NOW | RTLD_LOCAL);
    if (!iokit) {
        return -2;
    }

    CFMutableDictionaryFn matching_fn = (CFMutableDictionaryFn)dlsym(iokit, "IOServiceMatching");
    IOServiceGetMatchingFn get_svc_fn = (IOServiceGetMatchingFn)dlsym(iokit, "IOServiceGetMatchingService");
    IOServiceOpenFn open_fn = (IOServiceOpenFn)dlsym(iokit, "IOServiceOpen");
    IOServiceCloseFn close_fn = (IOServiceCloseFn)dlsym(iokit, "IOServiceClose");
    IOObjectReleaseFn release_fn = (IOObjectReleaseFn)dlsym(iokit, "IOObjectRelease");
    IOConnectCallStructFn call_fn = (IOConnectCallStructFn)dlsym(iokit, "IOConnectCallStructMethod");
    IOConnectMapMem64Fn map_fn = (IOConnectMapMem64Fn)dlsym(iokit, "IOConnectMapMemory64");
    IOConnectUnmapMem64Fn unmap_fn = (IOConnectUnmapMem64Fn)dlsym(iokit, "IOConnectUnmapMemory64");

    if (!matching_fn || !get_svc_fn || !open_fn || !close_fn ||
        !release_fn || !call_fn || !map_fn || !unmap_fn) {
        dlclose(iokit);
        return -3;
    }

    const char *svc_name = getenv("TU_DARWIN_SERVICE");
    if (!svc_name || !*svc_name) {
        svc_name = "IOAcceleratorES";
    }
    const char *type_env = getenv("TU_DARWIN_OPEN_TYPE");
    uint32_t open_type = (type_env && *type_env) ? (uint32_t)strtoul(type_env, NULL, 0) : 0x4147u;

    unsigned service = get_svc_fn(0u /* kIOMainPortDefault */, matching_fn(svc_name));
    if (!service) {
        dlclose(iokit);
        return -4;
    }

    unsigned conn = 0u;
    int kr = open_fn(service, mach_task_self(), open_type, &conn);
    release_fn(service);
    if (kr != 0 || !conn) {
        dlclose(iokit);
        return -5;
    }

    A510DarwinConn *c = (A510DarwinConn *)calloc(1u, sizeof(*c));
    if (!c) {
        close_fn(conn);
        dlclose(iokit);
        return -6;
    }
    c->iokit = iokit;
    c->service_open = open_fn;
    c->service_close = close_fn;
    c->object_release = release_fn;
    c->call_struct = call_fn;
    c->map_mem64 = map_fn;
    c->unmap_mem64 = unmap_fn;
    c->conn = conn;
    c->tunnel = true;
    pthread_mutex_init(&c->lock, NULL);

    /* Probe selectors 0..255 for an admitted 'NTNL' tunnel selector. */
    uint32_t probe_hdr[2] = { A510_TUNNEL_MAGIC, A510_TUNNEL_PROBE };
    bool found = false;
    for (uint32_t s = 0u; s < 256u; ++s) {
        if (call_fn(conn, s, probe_hdr, sizeof(probe_hdr), NULL, NULL) == 0) {
            c->selector = s;
            found = true;
            break;
        }
    }
    if (!found) {
        a510_knl_darwin_close(c);
        return -7;
    }

    A510KnlTransport xport = {
        .ctx = c,
        .call_struct = darwin_call_struct,
        .map_token = darwin_map_token,
        .unmap_token = darwin_unmap_token,
        .map_status_page = darwin_map_status_page,
        .unmap_status_page = darwin_unmap_status_page,
    };
    int rc = a510_knl_open(out_dev, &xport);
    if (rc != 0) {
        a510_knl_darwin_close(c);
        return -100 + rc;
    }

    *out_conn = c;
    return 0;
}

void a510_knl_darwin_close(A510DarwinConn *conn) {
    if (!conn) {
        return;
    }
    if (conn->conn && conn->service_close) {
        conn->service_close(conn->conn);
    }
    pthread_mutex_destroy(&conn->lock);
    if (conn->iokit) {
        dlclose(conn->iokit);
    }
    free(conn);
}

#else

int a510_knl_darwin_open(A510DarwinConn **out_conn, A510KnlDevice *out_dev) {
    (void)out_conn;
    (void)out_dev;
    return -1;
}

void a510_knl_darwin_close(A510DarwinConn *conn) {
    (void)conn;
}

#endif
