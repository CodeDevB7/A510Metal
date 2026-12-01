// SPDX-License-Identifier: MIT
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include "a510_smoke_runner.h"

@interface _MTLDevice : NSObject
@end

@interface NativeAdrenoMetalDevice : _MTLDevice
- (id)initWithAcceleratorPort:(unsigned)port;
@end

struct A510SmokeThreadArg {
    unsigned port;
    char prog[32];
    char icd_path[512];
};

static void *a510_smoke_thread(void *varg) {
    struct A510SmokeThreadArg *arg = (struct A510SmokeThreadArg *)varg;
    unsigned port = arg->port;
    if (void *iokit = dlopen("/System/Library/Frameworks/IOKit.framework/IOKit", RTLD_NOW | RTLD_LOCAL)) {
        auto matching = (void *(*)(const char *))dlsym(iokit, "IOServiceMatching");
        auto getService = (unsigned (*)(unsigned, void *))dlsym(iokit, "IOServiceGetMatchingService");
        if (matching && getService) {
            unsigned own = getService(0, matching("IOAcceleratorES"));
            if (own) port = own;
        }
    }
    (void)a510_run_vulkan_smoke(port, arg->prog, arg->icd_path);
    free(arg);
    return NULL;
}

@implementation NativeAdrenoMetalDevice
- (id)initWithAcceleratorPort:(unsigned)port {
    /* CRITICAL: _MTLDevice dealloc runs under ARC when returning nil; must call [super init] first! */
    self = [super init];
    if (!self || !port) return nil;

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
        snprintf(arg->icd_path, sizeof(arg->icd_path),
                 "/System/Library/Extensions/NativeAdrenoMetal.bundle/libvulkan_freedreno.dylib");
        Dl_info info = {};
        if (dladdr((const void *)&a510_smoke_thread, &info) && info.dli_fname) {
            snprintf(arg->icd_path, sizeof(arg->icd_path), "%s", info.dli_fname);
            char *slash = strrchr(arg->icd_path, '/');
            if (slash) {
                snprintf(slash + 1, sizeof(arg->icd_path) - (size_t)(slash + 1 - arg->icd_path),
                         "libvulkan_freedreno.dylib");
            }
        }
        pthread_t th;
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        if (pthread_create(&th, &attr, a510_smoke_thread, arg) != 0) {
            free(arg);
        }
        pthread_attr_destroy(&attr);
    });
    return nil;
}
@end
