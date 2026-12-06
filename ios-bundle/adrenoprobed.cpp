// SPDX-License-Identifier: MIT
#include <dlfcn.h>
#include <unistd.h>
#include "a510_smoke_runner.h"

using MatchingFn = void *(*)(const char *);
using GetServiceFn = unsigned (*)(unsigned, void *);

int main() {
    /* When Phase 3B publish is active, let backboardd / QuartzCore own the GPU exclusively. */
    if (access("/private/var/ngpu/addons/NativeAdrenoMetal.publish", R_OK) == 0) {
        return 0;
    }

    void *iokit = dlopen("/System/Library/Frameworks/IOKit.framework/IOKit", RTLD_NOW | RTLD_LOCAL);
    if (!iokit) return 1;
    auto matching = (MatchingFn)dlsym(iokit, "IOServiceMatching");
    auto getService = (GetServiceFn)dlsym(iokit, "IOServiceGetMatchingService");
    if (!matching || !getService) return 2;

    unsigned port = 0;
    for (unsigned i = 0; i < 120 && !port; ++i) {
        port = getService(0, matching("IOAcceleratorES"));
        if (!port) usleep(500000);
    }
    if (!port) return 3;
    return a510_run_vulkan_smoke(port, "probed", "/private/var/ngpu/addons/NativeAdrenoMetal.bundle/libvulkan_freedreno.dylib");
}
