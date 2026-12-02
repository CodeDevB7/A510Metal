// SPDX-License-Identifier: MIT
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "a510_smoke_runner.h"
#ifdef A510_HAVE_METAL_BRIDGE
#include "bridge/NativeMetalBridge.h"
#include "NativeBridgeMetalFrontend.h"
#endif

@interface _MTLDevice : NSObject
@end

@interface NativeAdrenoMetalDevice : _MTLDevice
- (id)initWithAcceleratorPort:(unsigned)port;
@end

static void a510_resolve_bundle_sibling(const char *sibling, char *out, size_t out_sz) {
    snprintf(out, out_sz, "/System/Library/Extensions/NativeAdrenoMetal.bundle/%s", sibling);
    Dl_info info = {};
    if (dladdr((const void *)&a510_resolve_bundle_sibling, &info) && info.dli_fname) {
        snprintf(out, out_sz, "%s", info.dli_fname);
        char *slash = strrchr(out, '/');
        if (slash) {
            snprintf(slash + 1, out_sz - (size_t)(slash + 1 - out), "%s", sibling);
        }
    }
}

static bool a510_publish_requested(void) {
    char path[512] = {};
    Dl_info info = {};
    if (!dladdr((const void *)&a510_publish_requested, &info) || !info.dli_fname) return false;
    snprintf(path, sizeof(path), "%s", info.dli_fname);
    char *bundle = strstr(path, "/NativeAdrenoMetal.bundle/");
    if (!bundle) return false;
    snprintf(bundle + 1, sizeof(path) - (size_t)(bundle + 1 - path), "NativeAdrenoMetal.publish");
    return access(path, R_OK) == 0;
}

static void a510_make_cache_dir(char *out, size_t out_sz) {
    out[0] = '\0';
    if (!confstr(_CS_DARWIN_USER_CACHE_DIR, out, out_sz - 16u)) {
        snprintf(out, out_sz, "/tmp/");
    }
    size_t len = strlen(out);
    if (len > 0 && out[len - 1] != '/') strlcat(out, "/", out_sz);
    strlcat(out, "m2v", out_sz);
    mkdir(out, 0700);
}

#ifdef A510_HAVE_METAL_BRIDGE
static struct A510MarkerClient g_m2v_mc;
static void a510_m2v_mark_cb(uint32_t value) {
    a510_mark(&g_m2v_mc, (uint16_t)(value & 0xFFFFu));
}
#endif

struct A510SmokeThreadArg {
    unsigned port;
    char prog[32];
    char icd_path[512];
};

static void *a510_smoke_thread(void *varg) {
    struct A510SmokeThreadArg *arg = (struct A510SmokeThreadArg *)varg;
    unsigned port = arg->port;
    void *iokit = dlopen("/System/Library/Frameworks/IOKit.framework/IOKit", RTLD_NOW | RTLD_LOCAL);
    if (iokit) {
        auto matching = (void *(*)(const char *))dlsym(iokit, "IOServiceMatching");
        auto getService = (unsigned (*)(unsigned, void *))dlsym(iokit, "IOServiceGetMatchingService");
        if (matching && getService) {
            unsigned own = getService(0, matching("IOAcceleratorES"));
            if (own) port = own;
        }
    }

    int vk_rc = a510_run_vulkan_smoke(port, arg->prog, arg->icd_path);

#ifdef A510_HAVE_METAL_BRIDGE
    if (vk_rc == 0 && iokit) {
        memset(&g_m2v_mc, 0, sizeof(g_m2v_mc));
        g_m2v_mc.port = port;
        g_m2v_mc.open_fn = (A510IOServiceOpenFn)dlsym(iokit, "IOServiceOpen");
        g_m2v_mc.close_fn = (A510IOServiceCloseFn)dlsym(iokit, "IOServiceClose");
        g_m2v_mc.call_fn = (A510IOCallStructFn)dlsym(iokit, "IOConnectCallStructMethod");
        if (g_m2v_mc.open_fn && g_m2v_mc.call_fn &&
            g_m2v_mc.open_fn(port, mach_task_self(), 0x4147u, &g_m2v_mc.conn) == 0 && g_m2v_mc.conn) {
            uint32_t probe[2] = { 0x4E544E4Cu, 0xFFFFFFFFu };
            for (uint32_t s = 0; s < 256u; ++s) {
                if (g_m2v_mc.call_fn(g_m2v_mc.conn, s, probe, sizeof(probe), NULL, NULL) == 0) {
                    g_m2v_mc.selector = s;
                    break;
                }
            }
        }

        setenv("METAL2VULKAN_SHADER_CACHE_OPTIONAL", "1", 0);
        char cache_dir[512];
        a510_make_cache_dir(cache_dir, sizeof(cache_dir));

        a510_mark(&g_m2v_mc, 0x6500u);
        struct NmbSelftest st;
        memset(&st, 0, sizeof(st));
        uint32_t code = nmb_selftest(arg->icd_path, cache_dir, NULL, 0, a510_m2v_mark_cb, &st);

        char msg[64];
        snprintf(msg, sizeof(msg), "M s%x c%u r%u i%u %.24s",
                 st.stage, st.compute_bad, st.render_bad, st.import_bad, st.message);
        a510_report_text(&g_m2v_mc, msg);

        if (code == 0 && st.compute_bad == 0 && st.render_bad == 0 && st.import_bad == 0) {
            a510_mark(&g_m2v_mc, 0x65f0u);
        } else if (code != 0) {
            uint16_t err_mark = (uint16_t)(0x65e0u | (st.stage & 0xFu));
            if (st.stage == 0x6501u) {
                if (strstr(st.message, "ShaderCache")) err_mark = 0x65a1u;
                else if (strstr(st.message, "Vulkan")) err_mark = 0x65a2u;
                else if (strstr(st.message, "Unsupported")) err_mark = 0x65a3u;
                else if (strstr(st.message, "LoaderNotFound")) err_mark = 0x65a4u;
                else if (strstr(st.message, "NoDevice")) err_mark = 0x65a5u;
                else if (strstr(st.message, "InvalidDescriptor")) err_mark = 0x65a6u;
            }
            a510_mark(&g_m2v_mc, err_mark);
        } else {
            /* Encode hardware primitive pass mask + exact mismatch buckets into yD<S><C><RI>:
             * S: bit3=m2m, bit2=ldgb, bit1=ubo, bit0=vs_ssbo
             * C: 0=ok, 1=<500, 2=999(all0), 3=1000, 4=other
             * RI: (r_cat<<2)|i_cat where 0=ok, 1=quad_only(16/1024), 2=clear_only(48/3072), 3=all */
            uint16_t s_nib = (uint16_t)(g_a510_smoke_diag_mask & 0xFu);
            uint16_t c_nib = (st.compute_bad == 0u) ? 0u :
                             (st.compute_bad == 999u) ? 2u :
                             (st.compute_bad == 1000u) ? 3u :
                             (st.compute_bad < 500u) ? 1u : 4u;
            uint16_t r_cat = (st.render_bad == 0u) ? 0u :
                             (st.render_bad == 16u) ? 1u :
                             (st.render_bad == 48u) ? 2u : 3u;
            uint16_t i_cat = (st.import_bad == 0u) ? 0u :
                             (st.import_bad == 1024u) ? 1u :
                             (st.import_bad == 3072u) ? 2u : 3u;
            uint16_t diag = (uint16_t)(0xD000u | (s_nib << 8) | (c_nib << 4) | (r_cat << 2) | i_cat);
            a510_mark(&g_m2v_mc, diag);
        }

        if (g_m2v_mc.conn && g_m2v_mc.close_fn) g_m2v_mc.close_fn(g_m2v_mc.conn);
        memset(&g_m2v_mc, 0, sizeof(g_m2v_mc));
    }
#else
    (void)vk_rc;
#endif

    free(arg);
    return NULL;
}

@implementation NativeAdrenoMetalDevice
- (id)initWithAcceleratorPort:(unsigned)port {
    /* CRITICAL: _MTLDevice dealloc runs under ARC when returning nil; must call [super init] first! */
    self = [super init];
    if (!self || !port) return nil;

#ifdef A510_HAVE_METAL_BRIDGE
    if (a510_publish_requested()) {
        setenv("METAL2VULKAN_SHADER_CACHE_OPTIONAL", "1", 0);
        char icd_path[512];
        char cache_dir[512];
        a510_resolve_bundle_sibling("libvulkan_freedreno.dylib", icd_path, sizeof(icd_path));
        a510_make_cache_dir(cache_dir, sizeof(cache_dir));
        id dev = native_bridge_metal_open(icd_path, cache_dir, 0, NULL);
        if (dev) return dev;
    }
#endif

    static dispatch_once_t once;
    dispatch_once(&once, ^{
        const char *prog = getprogname();
        if (!prog || (strcmp(prog, "backboardd") != 0 && strcmp(prog, "adrenoprobed") != 0)) {
            return;
        }
        if (void *iokit = dlopen("/System/Library/Frameworks/IOKit.framework/IOKit", RTLD_NOW | RTLD_LOCAL)) {
            if (auto retain = (int (*)(unsigned))dlsym(iokit, "IOObjectRetain")) retain(port);
        }
        struct A510SmokeThreadArg *arg = (struct A510SmokeThreadArg *)calloc(1, sizeof(*arg));
        if (!arg) return;
        arg->port = port;
        snprintf(arg->prog, sizeof(arg->prog), "%s", prog);
        a510_resolve_bundle_sibling("libvulkan_freedreno.dylib", arg->icd_path, sizeof(arg->icd_path));

        pthread_t th;
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setstacksize(&attr, 8u << 20); /* 8 MiB stack for Rust metal2vulkan AIR->SPIR-V */
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        if (pthread_create(&th, &attr, a510_smoke_thread, arg) != 0) {
            free(arg);
        }
        pthread_attr_destroy(&attr);
    });
    return nil;
}
@end
