// SPDX-License-Identifier: MIT
#import <CoreFoundation/CoreFoundation.h>
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "a510_smoke_runner.h"
#ifdef A510_HAVE_METAL_BRIDGE
#include "bridge/NativeMetalBridge.h"
#include "bridge/NativeMetalObjects.h"
#include "NativeBridgeMetalFrontend.h"
#include "SharedShaderCache.h"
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

static bool a510_publish_requested_for_process(const char *prog) {
    char path[512] = {};
    FILE *f = NULL;
    Dl_info info = {};
    if (dladdr((const void *)&a510_publish_requested_for_process, &info) && info.dli_fname) {
        snprintf(path, sizeof(path), "%s", info.dli_fname);
        char *bundle = strstr(path, "/NativeAdrenoMetal.bundle/");
        if (bundle) {
            snprintf(bundle + 1, sizeof(path) - (size_t)(bundle + 1 - path), "NativeAdrenoMetal.publish");
            f = fopen(path, "r");
        }
    }
    if (!f) f = fopen("/private/var/ngpu/addons/NativeAdrenoMetal.publish", "r");
    if (!f) return false;
    char buf[256] = {};
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = '\0';
    /* Empty file or "*" publishes for every process allowed by KMD;
     * otherwise check if `prog` appears as a comma/whitespace-separated token. */
    bool any_nonws = false;
    for (size_t i = 0; i < n; ++i) {
        if (buf[i] != ' ' && buf[i] != '\t' && buf[i] != '\r' && buf[i] != '\n') {
            any_nonws = true;
            break;
        }
    }
    if (!any_nonws) return true;
    if (!prog || !prog[0]) return false;
    char *save = NULL;
    for (char *tok = strtok_r(buf, ", \t\r\n", &save); tok; tok = strtok_r(NULL, ", \t\r\n", &save)) {
        if (strcmp(tok, "*") == 0 || strcmp(tok, prog) == 0) return true;
    }
    return false;
}

static bool a510_open_marker_client(unsigned port, struct A510MarkerClient *mc) {
    memset(mc, 0, sizeof(*mc));
    void *iokit = dlopen("/System/Library/Frameworks/IOKit.framework/IOKit", RTLD_NOW | RTLD_LOCAL);
    if (!iokit) return false;
    auto matching = (void *(*)(const char *))dlsym(iokit, "IOServiceMatching");
    auto getService = (unsigned (*)(unsigned, void *))dlsym(iokit, "IOServiceGetMatchingService");
    if (!port && matching && getService) {
        port = getService(0, matching("IOAcceleratorES"));
    }
    mc->port = port;
    mc->open_fn = (A510IOServiceOpenFn)dlsym(iokit, "IOServiceOpen");
    mc->close_fn = (A510IOServiceCloseFn)dlsym(iokit, "IOServiceClose");
    mc->call_fn = (A510IOCallStructFn)dlsym(iokit, "IOConnectCallStructMethod");
    if (!mc->port || !mc->open_fn || !mc->call_fn) return false;
    if (mc->open_fn(mc->port, mach_task_self(), 0x4147u, &mc->conn) != 0 || !mc->conn) {
        mc->conn = 0;
        return false;
    }
    uint32_t probe[2] = { 0x4E544E4Cu, 0xFFFFFFFFu };
    for (uint32_t s = 0; s < 256u; ++s) {
        if (mc->call_fn(mc->conn, s, probe, sizeof(probe), NULL, NULL) == 0) {
            mc->selector = s;
            return true;
        }
    }
    if (mc->close_fn) mc->close_fn(mc->conn);
    mc->conn = 0;
    return false;
}

static void a510_make_cache_dir(char *out, size_t out_sz) {
    char cands[3][512] = {};
    snprintf(cands[0], sizeof(cands[0]), "/private/var/mobile/Library/Caches/com.apple.metal/m2v");
    if (confstr(_CS_DARWIN_USER_CACHE_DIR, cands[1], sizeof(cands[1]) - 32u)) {
        size_t l = strlen(cands[1]);
        if (l > 0 && cands[1][l - 1] != '/') strlcat(cands[1], "/", sizeof(cands[1]));
        strlcat(cands[1], "com.apple.metal", sizeof(cands[1]));
        mkdir(cands[1], 0700);
        strlcat(cands[1], "/m2v", sizeof(cands[1]));
    }
    if (confstr(_CS_DARWIN_USER_TEMP_DIR, cands[2], sizeof(cands[2]) - 16u)) {
        size_t l = strlen(cands[2]);
        if (l > 0 && cands[2][l - 1] != '/') strlcat(cands[2], "/", sizeof(cands[2]));
        strlcat(cands[2], "m2v", sizeof(cands[2]));
    }
    mkdir("/private/var/mobile/Library/Caches/com.apple.metal", 0755);
    for (int i = 0; i < 3; ++i) {
        if (!cands[i][0]) continue;
        mkdir(cands[i], 0700);
        if (access(cands[i], W_OK) == 0) {
            snprintf(out, out_sz, "%s", cands[i]);
            return;
        }
    }
    snprintf(out, out_sz, "/tmp/m2v");
    mkdir(out, 0700);
}

#ifdef A510_HAVE_METAL_BRIDGE
static struct A510MarkerClient g_m2v_mc;
static struct A510MarkerClient g_pub_mc;

static void a510_m2v_mark_cb(uint32_t value) {
    a510_mark(&g_m2v_mc, (uint16_t)(value & 0xFFFFu));
}

static void a510_pub_problem_cb(const char *problem) {
    if (!problem || !problem[0] || !g_pub_mc.conn) return;
    if (strncmp(problem, "native-metal: base limits:", 26) == 0) return;
    const char *p = problem;
    if (strncmp(p, "native-metal: ", 14) == 0) p += 14;
    if (strncmp(p, "render pipeline refused: ", 25) == 0) p += 25;
    if (strncmp(p, "render pipeline: ", 17) == 0) p += 17;
    char msg[64];
    snprintf(msg, sizeof(msg), "P %.60s", p);
    a510_report_text(&g_pub_mc, msg);
    if (strlen(p) > 60u) {
        snprintf(msg, sizeof(msg), "P2 %.59s", p + 60u);
        a510_report_text(&g_pub_mc, msg);
    }
}

static void a510_pub_missing_cb(const char *cls, const char *sel) {
    static int reported = 0;
    if (reported >= 4 || !g_pub_mc.conn) return;
    reported++;
    char msg[64];
    snprintf(msg, sizeof(msg), "MISS %.20s %.34s", cls ? cls : "?", sel ? sel : "?");
    a510_report_text(&g_pub_mc, msg);
}

static void *a510_pub_monitor_thread(void *arg) {
    (void)arg;
    char prev[64] = {};
    for (int i = 0; i < 24; ++i) {
        sleep(5);
        if (!g_pub_mc.conn) break;
        char st[256] = {};
        if (native_bridge_metal_status(st, sizeof(st)) > 0 && st[0]) {
            char row[64];
            snprintf(row, sizeof(row), "S %.60s", st);
            if (strcmp(row, prev) != 0) {
                a510_report_text(&g_pub_mc, row);
                memcpy(prev, row, sizeof(prev));
            }
        }
    }
    return NULL;
}

static id a510_publish_device(unsigned port) {
    static id g_device = nil;
    static bool g_tried = false;
    @synchronized([NativeAdrenoMetalDevice class]) {
        if (g_tried) return g_device;
        g_tried = true;

        uint64_t registryID = 0;
        if (void *iokit = dlopen("/System/Library/Frameworks/IOKit.framework/IOKit", RTLD_NOW | RTLD_LOCAL)) {
            if (auto retain = (int (*)(unsigned))dlsym(iokit, "IOObjectRetain")) retain(port);
            if (auto entryID = (int (*)(unsigned, uint64_t *))dlsym(iokit, "IORegistryEntryGetRegistryEntryID")) {
                entryID(port, &registryID);
            }
        }

        /* Force plain linear BGRA8 framebuffers & IOSurfaces (no Apple UBWC / RGhA compression)
         * so Adreno 510 linear RB/TP and KenzoLegacyDisplay GOP scanout interoperate directly. */
        setenv("CA_DISABLE_FRAMEBUFFER_COMPRESSION", "1", 1);
        setenv("CA_DISPLAY_EDR_HEADROOM", "1", 1);
        setenv("CA_FP16_MIN_HEADROOM", "1e30", 1);
        setenv("CA_ALLOW_EDR_MIRRORING", "0", 1);
        CFPreferencesSetAppValue(CFSTR("CAEnableFramebufferCompression"), kCFBooleanFalse, kCFPreferencesCurrentApplication);
        CFPreferencesSetAppValue(CFSTR("CAEnableIOSurfaceCompression"), kCFBooleanFalse, kCFPreferencesCurrentApplication);

        a510_open_marker_client(port, &g_pub_mc);
        a510_mark(&g_pub_mc, 0x6800u);

        char icd_path[512];
        a510_resolve_bundle_sibling("libvulkan_freedreno.dylib", icd_path, sizeof(icd_path));
        if (access(icd_path, R_OK) != 0) {
            a510_mark(&g_pub_mc, 0x68f1u);
            return nil;
        }
        a510_mark(&g_pub_mc, 0x6801u);

        setenv("METAL2VULKAN_SHADER_CACHE_OPTIONAL", "1", 0);
        char cache_dir[512];
        std::string shared_dir = sharedShaderCacheDirectory();
        if (!shared_dir.empty()) {
            snprintf(cache_dir, sizeof(cache_dir), "%s", shared_dir.c_str());
        } else {
            a510_make_cache_dir(cache_dir, sizeof(cache_dir));
        }
        configureShaderDiskCache(cache_dir);

        @try {
            g_device = native_bridge_metal_open(icd_path, cache_dir, registryID, a510_pub_missing_cb);
        } @catch (NSException *ex) {
            g_device = nil;
            a510_report_text(&g_pub_mc, ex.reason.UTF8String ?: "objc-exception");
        }

        if (!g_device) {
            const char *err = nmb_last_error();
            if (err && err[0]) {
                char msg[64];
                snprintf(msg, sizeof(msg), "E %.60s", err);
                a510_report_text(&g_pub_mc, msg);
            }
            a510_mark(&g_pub_mc, 0x68f2u);
            return nil;
        }

        a510_mark(&g_pub_mc, 0x6802u);
        native_bridge_metal_problem_hook = a510_pub_problem_cb;

        pthread_t mon;
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        if (pthread_create(&mon, &attr, a510_pub_monitor_thread, NULL) == 0) {
            /* detached monitor logs periodic QuartzCore status to KenzoGpuKmd */
        }
        pthread_attr_destroy(&attr);

        a510_mark(&g_pub_mc, 0x6803u);
        return g_device;
    }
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
        a510_open_marker_client(port, &g_m2v_mc);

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

    const char *prog = getprogname();
#ifdef A510_HAVE_METAL_BRIDGE
    if (a510_publish_requested_for_process(prog)) {
        return a510_publish_device(port);
    }
#endif

    static dispatch_once_t once;
    dispatch_once(&once, ^{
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
