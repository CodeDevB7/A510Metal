// SPDX-License-Identifier: MIT
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <string.h>
#include "a510_smoke_runner.h"

@interface _MTLDevice : NSObject
@end

@interface NativeAdrenoMetalDevice : _MTLDevice
- (id)initWithAcceleratorPort:(unsigned)port;
@end

@implementation NativeAdrenoMetalDevice
- (id)initWithAcceleratorPort:(unsigned)port {
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        Dl_info info = {};
        char path[512] = "/System/Library/Extensions/NativeAdrenoMetal.bundle/libvulkan_freedreno.dylib";
        if (dladdr((const void *)&a510_run_vulkan_smoke, &info) && info.dli_fname) {
            snprintf(path, sizeof(path), "%s", info.dli_fname);
            char *slash = strrchr(path, '/');
            if (slash) snprintf(slash + 1, sizeof(path) - (size_t)(slash + 1 - path), "libvulkan_freedreno.dylib");
        }
        const char *prog = getprogname();
        (void)a510_run_vulkan_smoke(port, prog ? prog : "plugin", path);
    });
    return nil;
}
@end
