/* SPDX-License-Identifier: MIT */
#ifndef A510_SMOKE_RUNNER_H
#define A510_SMOKE_RUNNER_H

#define VK_NO_PROTOTYPES 1
#include <vulkan/vulkan_core.h>

#include <dlfcn.h>
#include <mach/mach.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wmissing-field-initializers"

#include "../kernel/NativeAdrenoABI_v2.h"
#include "../kernel/NativeAdrenoA510PM4.h"
#include "A510SmokeShaders.h"

typedef int (*A510IOServiceOpenFn)(unsigned, unsigned, uint32_t, unsigned *);
typedef int (*A510IOServiceCloseFn)(unsigned);
typedef int (*A510IOCallStructFn)(unsigned, uint32_t, const void *, size_t, void *, size_t *);
typedef int (*A510IOMapMem64Fn)(unsigned, uint32_t, unsigned, uint64_t *, uint64_t *, uint32_t);
typedef int (*A510IOUnmapMem64Fn)(unsigned, uint32_t, unsigned, uint64_t);

struct A510MarkerClient {
    unsigned port;
    unsigned conn;
    uint32_t selector;
    A510IOServiceOpenFn open_fn;
    A510IOServiceCloseFn close_fn;
    A510IOCallStructFn call_fn;
    A510IOMapMem64Fn map_fn;
    A510IOUnmapMem64Fn unmap_fn;
};

static inline void a510_mark(struct A510MarkerClient *mc, uint16_t val) {
    unsigned c = 0;
    if (mc && mc->open_fn && mc->port) {
        if (mc->open_fn(mc->port, mach_task_self(), 0x41470000u | val, &c) == 0 && c && mc->close_fn)
            mc->close_fn(c);
    }
}

static inline int a510_tunnel_call(struct A510MarkerClient *mc, uint32_t method,
                                   const void *in_buf, size_t in_sz, void *out_buf, size_t out_sz) {
    uint8_t buf[8u + sizeof(struct NativeAdrenoAbiSubmit)];
    if (in_sz > sizeof(struct NativeAdrenoAbiSubmit)) return -1;
    uint32_t hdr[2] = { 0x4E544E4Cu, method };
    memcpy(buf, hdr, 8u);
    if (in_sz && in_buf) memcpy(buf + 8u, in_buf, in_sz);
    size_t os = out_sz;
    return mc->call_fn(mc->conn, mc->selector, buf, 8u + in_sz, out_sz ? out_buf : NULL, out_sz ? &os : NULL);
}

static inline void a510_report_text(struct A510MarkerClient *mc, const char *text) {
    if (!mc || !mc->conn) return;
    struct NativeAdrenoAbiMetadata meta;
    memset(&meta, 0, sizeof(meta));
    meta.handle = 0;
    size_t len = strlen(text);
    if (len > NativeAdrenoAbiMetadataBytes) len = NativeAdrenoAbiMetadataBytes;
    meta.bytes = (uint32_t)len;
    memcpy(meta.text, text, len);
    (void)a510_tunnel_call(mc, NativeAdrenoMethodSetMetadata, &meta, sizeof(meta), NULL, 0u);
}

static inline int a510_run_vulkan_smoke(unsigned port, const char *who, const char *icd_path) {
    void *iokit = dlopen("/System/Library/Frameworks/IOKit.framework/IOKit", RTLD_NOW | RTLD_LOCAL);
    if (!iokit) return -1;

    struct A510MarkerClient mc;
    memset(&mc, 0, sizeof(mc));
    mc.port = port;
    mc.open_fn = (A510IOServiceOpenFn)dlsym(iokit, "IOServiceOpen");
    mc.close_fn = (A510IOServiceCloseFn)dlsym(iokit, "IOServiceClose");
    mc.call_fn = (A510IOCallStructFn)dlsym(iokit, "IOConnectCallStructMethod");
    mc.map_fn = (A510IOMapMem64Fn)dlsym(iokit, "IOConnectMapMemory64");
    mc.unmap_fn = (A510IOUnmapMem64Fn)dlsym(iokit, "IOConnectUnmapMemory64");
    if (!mc.open_fn || !mc.call_fn || !mc.map_fn) return -2;

    a510_mark(&mc, 0x0001u);

    /* Open KMD connection for reporting & raw smoke check */
    if (mc.open_fn(port, mach_task_self(), 0x4147u, &mc.conn) == 0 && mc.conn) {
        uint32_t probe[2] = { 0x4E544E4Cu, 0xFFFFFFFFu };
        for (uint32_t s = 0; s < 256u; ++s) {
            if (mc.call_fn(mc.conn, s, probe, sizeof(probe), NULL, NULL) == 0) {
                mc.selector = s;
                break;
            }
        }
    }
    a510_mark(&mc, 0x6000u);

    void *vklib = dlopen(icd_path, RTLD_NOW | RTLD_LOCAL);
    if (!vklib) {
        char msg[64];
        snprintf(msg, sizeof(msg), "%.8s vk dlopen fail", who);
        a510_report_text(&mc, msg);
        a510_mark(&mc, 0x6f01u);
        if (mc.conn) mc.close_fn(mc.conn);
        return -3;
    }
    a510_mark(&mc, 0x6001u);

    PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)dlsym(vklib, "vk_icdGetInstanceProcAddr");
    if (!gipa) gipa = (PFN_vkGetInstanceProcAddr)dlsym(vklib, "vkGetInstanceProcAddr");
    if (!gipa) { a510_mark(&mc, 0x6f02u); return -4; }
    a510_mark(&mc, 0x6002u);

    PFN_vkCreateInstance pCreateInst = (PFN_vkCreateInstance)gipa(VK_NULL_HANDLE, "vkCreateInstance");
    if (!pCreateInst) { a510_mark(&mc, 0x6f03u); return -5; }

    VkApplicationInfo app = { VK_STRUCTURE_TYPE_APPLICATION_INFO };
    app.apiVersion = VK_MAKE_API_VERSION(0, 1, 2, 0);
    VkInstanceCreateInfo ici = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };
    ici.pApplicationInfo = &app;
    VkInstance inst = VK_NULL_HANDLE;
    if (pCreateInst(&ici, NULL, &inst) != VK_SUCCESS) { a510_mark(&mc, 0x6f03u); return -6; }
    a510_mark(&mc, 0x6003u);

    PFN_vkEnumeratePhysicalDevices pEnumPdev = (PFN_vkEnumeratePhysicalDevices)gipa(inst, "vkEnumeratePhysicalDevices");
    PFN_vkCreateDevice pCreateDev = (PFN_vkCreateDevice)gipa(inst, "vkCreateDevice");
    PFN_vkGetDeviceProcAddr gdpa = (PFN_vkGetDeviceProcAddr)gipa(inst, "vkGetDeviceProcAddr");
    PFN_vkDestroyInstance pDestroyInst = (PFN_vkDestroyInstance)gipa(inst, "vkDestroyInstance");

    uint32_t pdevCount = 1;
    VkPhysicalDevice pdev = VK_NULL_HANDLE;
    if (!pEnumPdev || pEnumPdev(inst, &pdevCount, &pdev) != VK_SUCCESS || pdevCount == 0) {
        a510_mark(&mc, 0x6f04u);
        return -7;
    }
    a510_mark(&mc, 0x6004u);

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO };
    qci.queueFamilyIndex = 0;
    qci.queueCount = 1;
    qci.pQueuePriorities = &prio;
    VkDeviceCreateInfo dci = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO };
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    VkDevice dev = VK_NULL_HANDLE;
    if (!pCreateDev || pCreateDev(pdev, &dci, NULL, &dev) != VK_SUCCESS) {
        a510_mark(&mc, 0x6f05u);
        return -8;
    }
    a510_mark(&mc, 0x6005u);

#define LOAD_DEV(fn) PFN_##fn p_##fn = (PFN_##fn)gdpa(dev, #fn)
    LOAD_DEV(vkDestroyDevice); LOAD_DEV(vkGetDeviceQueue); LOAD_DEV(vkCreateCommandPool);
    LOAD_DEV(vkDestroyCommandPool); LOAD_DEV(vkAllocateCommandBuffers); LOAD_DEV(vkResetCommandBuffer);
    LOAD_DEV(vkBeginCommandBuffer); LOAD_DEV(vkEndCommandBuffer); LOAD_DEV(vkCmdFillBuffer);
    LOAD_DEV(vkCreateBuffer); LOAD_DEV(vkDestroyBuffer); LOAD_DEV(vkGetBufferMemoryRequirements);
    LOAD_DEV(vkAllocateMemory); LOAD_DEV(vkFreeMemory); LOAD_DEV(vkBindBufferMemory);
    LOAD_DEV(vkMapMemory); LOAD_DEV(vkCreateFence); LOAD_DEV(vkDestroyFence);
    LOAD_DEV(vkQueueSubmit); LOAD_DEV(vkWaitForFences); LOAD_DEV(vkCreateShaderModule);
    LOAD_DEV(vkDestroyShaderModule); LOAD_DEV(vkCreateDescriptorSetLayout); LOAD_DEV(vkDestroyDescriptorSetLayout);
    LOAD_DEV(vkCreatePipelineLayout); LOAD_DEV(vkDestroyPipelineLayout); LOAD_DEV(vkCreateComputePipelines);
    LOAD_DEV(vkDestroyPipeline); LOAD_DEV(vkCreateDescriptorPool); LOAD_DEV(vkDestroyDescriptorPool);
    LOAD_DEV(vkAllocateDescriptorSets); LOAD_DEV(vkUpdateDescriptorSets); LOAD_DEV(vkCmdBindPipeline);
    LOAD_DEV(vkCmdBindDescriptorSets); LOAD_DEV(vkCmdPushConstants); LOAD_DEV(vkCmdDispatch);
#undef LOAD_DEV

    VkQueue queue = VK_NULL_HANDLE;
    p_vkGetDeviceQueue(dev, 0, 0, &queue);
    VkCommandPoolCreateInfo cpci = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
    cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    VkCommandPool pool = VK_NULL_HANDLE;
    p_vkCreateCommandPool(dev, &cpci, NULL, &pool);
    VkCommandBufferAllocateInfo cbai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
    cbai.commandPool = pool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 1;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    p_vkAllocateCommandBuffers(dev, &cbai, &cmd);

    /* ---- Test 1: vkCmdFillBuffer (4096 B, first half = 0xC0FFEE42) ---- */
    VkBufferCreateInfo bci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
    bci.size = 4096;
    bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    VkBuffer buf = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    p_vkCreateBuffer(dev, &bci, NULL, &buf);
    VkMemoryRequirements req;
    p_vkGetBufferMemoryRequirements(dev, buf, &req);
    VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = 0;
    p_vkAllocateMemory(dev, &mai, NULL, &mem);
    p_vkBindBufferMemory(dev, buf, mem, 0);
    void *mapped = NULL;
    p_vkMapMemory(dev, mem, 0, 4096, 0, &mapped);
    volatile uint32_t *words = (volatile uint32_t *)mapped;
    for (uint32_t i = 0; i < 1024; ++i) words[i] = 0xDEADBEEFu;
    a510_mark(&mc, 0x6007u);

    VkCommandBufferBeginInfo cbi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    p_vkBeginCommandBuffer(cmd, &cbi);
    p_vkCmdFillBuffer(cmd, buf, 0, 2048, 0xC0FFEE42u);
    p_vkEndCommandBuffer(cmd);

    VkFenceCreateInfo fci = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    VkFence fence = VK_NULL_HANDLE;
    p_vkCreateFence(dev, &fci, NULL, &fence);
    VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;
    p_vkQueueSubmit(queue, 1, &si, fence);
    p_vkWaitForFences(dev, 1, &fence, VK_TRUE, 5000000000ull);
    p_vkDestroyFence(dev, fence, NULL);

    int fill_good = 0;
    for (uint32_t i = 0; i < 512; ++i) fill_good += (words[i] == 0xC0FFEE42u);
    for (uint32_t i = 512; i < 1024; ++i) fill_good += (words[i] == 0xDEADBEEFu);
    if (fill_good == 1024) a510_mark(&mc, 0x600au);

    /* ---- Test 2A: Minimal constant SSBO store (data[0] = 0x12345678u) ---- */
    uint32_t w_const = 0xDEADBEEFu;
    int comp_good = -1;
    a510_mark(&mc, 0x6100u);

    VkDescriptorSetLayoutBinding bind = { 0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL };
    VkDescriptorSetLayoutCreateInfo dslci = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
    dslci.bindingCount = 1;
    dslci.pBindings = &bind;
    VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
    p_vkCreateDescriptorSetLayout(dev, &dslci, NULL, &dsl);

    VkDescriptorPoolSize dps = { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1 };
    VkDescriptorPoolCreateInfo dpci = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
    dpci.maxSets = 1;
    dpci.poolSizeCount = 1;
    dpci.pPoolSizes = &dps;
    VkDescriptorPool dpool = VK_NULL_HANDLE;
    p_vkCreateDescriptorPool(dev, &dpci, NULL, &dpool);
    VkDescriptorSetAllocateInfo dsai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
    dsai.descriptorPool = dpool;
    dsai.descriptorSetCount = 1;
    dsai.pSetLayouts = &dsl;
    VkDescriptorSet dset = VK_NULL_HANDLE;
    p_vkAllocateDescriptorSets(dev, &dsai, &dset);
    VkDescriptorBufferInfo dbi = { buf, 0, 4096 };
    VkWriteDescriptorSet wds = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
    wds.dstSet = dset;
    wds.descriptorCount = 1;
    wds.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    wds.pBufferInfo = &dbi;
    p_vkUpdateDescriptorSets(dev, 1, &wds, 0, NULL);

    if (p_vkCreateShaderModule && p_vkCreateComputePipelines) {
        uint32_t pass_mask = 0u;
        int lid_good = 0, wgid_good = 0;
        uint32_t id0_w0 = 0xDEADBEEFu, id0_w1 = 0xDEADBEEFu, id0_w2 = 0xDEADBEEFu, id0_w3 = 0xDEADBEEFu;

        /* ---- Test 2A: smoke_id0.comp (1x1x1: data[0]=lid, data[1]=wgid, data[2]=gid, data[3]=0xCAFE0001) ---- */
        for (uint32_t i = 0; i < 16; ++i) words[i] = 0xDEADBEEFu;
        {
            VkShaderModuleCreateInfo cmci = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
            cmci.codeSize = sizeof(kSpv_smoke_id0_comp);
            cmci.pCode = kSpv_smoke_id0_comp;
            VkShaderModule cmod = VK_NULL_HANDLE;
            if (p_vkCreateShaderModule(dev, &cmci, NULL, &cmod) == VK_SUCCESS) {
                VkPipelineLayoutCreateInfo cplci = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
                cplci.setLayoutCount = 1;
                cplci.pSetLayouts = &dsl;
                VkPipelineLayout cpl = VK_NULL_HANDLE;
                p_vkCreatePipelineLayout(dev, &cplci, NULL, &cpl);
                VkComputePipelineCreateInfo cci = { VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO };
                cci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
                cci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
                cci.stage.module = cmod;
                cci.stage.pName = "main";
                cci.layout = cpl;
                VkPipeline cpipe = VK_NULL_HANDLE;
                if (p_vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cci, NULL, &cpipe) == VK_SUCCESS) {
                    p_vkResetCommandBuffer(cmd, 0);
                    p_vkBeginCommandBuffer(cmd, &cbi);
                    p_vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, cpipe);
                    p_vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, cpl, 0, 1, &dset, 0, NULL);
                    p_vkCmdDispatch(cmd, 1, 1, 1);
                    p_vkEndCommandBuffer(cmd);
                    p_vkCreateFence(dev, &fci, NULL, &fence);
                    p_vkQueueSubmit(queue, 1, &si, fence);
                    p_vkWaitForFences(dev, 1, &fence, VK_TRUE, 5000000000ull);
                    p_vkDestroyFence(dev, fence, NULL);
                    id0_w0 = words[0]; id0_w1 = words[1]; id0_w2 = words[2]; id0_w3 = words[3];
                    w_const = id0_w3;
                    if (id0_w0 == 0u && id0_w1 == 0u && id0_w2 == 0u && id0_w3 == 0xCAFE0001u) pass_mask |= 1u;
                    p_vkDestroyPipeline(dev, cpipe, NULL);
                }
                p_vkDestroyPipelineLayout(dev, cpl, NULL);
                p_vkDestroyShaderModule(dev, cmod, NULL);
            }
        }

        /* ---- Test 2B: smoke_lid.comp (local_size_x=64, dispatch 1x1x1: data[lid] = lid + 0x100) ---- */
        for (uint32_t i = 0; i < 128; ++i) words[i] = 0xDEADBEEFu;
        {
            VkShaderModuleCreateInfo imci = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
            imci.codeSize = sizeof(kSpv_smoke_lid_comp);
            imci.pCode = kSpv_smoke_lid_comp;
            VkShaderModule imod = VK_NULL_HANDLE;
            if (p_vkCreateShaderModule(dev, &imci, NULL, &imod) == VK_SUCCESS) {
                VkPipelineLayoutCreateInfo iplci = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
                iplci.setLayoutCount = 1;
                iplci.pSetLayouts = &dsl;
                VkPipelineLayout ipl = VK_NULL_HANDLE;
                p_vkCreatePipelineLayout(dev, &iplci, NULL, &ipl);
                VkComputePipelineCreateInfo ici = { VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO };
                ici.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
                ici.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
                ici.stage.module = imod;
                ici.stage.pName = "main";
                ici.layout = ipl;
                VkPipeline ipipe = VK_NULL_HANDLE;
                if (p_vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &ici, NULL, &ipipe) == VK_SUCCESS) {
                    p_vkResetCommandBuffer(cmd, 0);
                    p_vkBeginCommandBuffer(cmd, &cbi);
                    p_vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, ipipe);
                    p_vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, ipl, 0, 1, &dset, 0, NULL);
                    p_vkCmdDispatch(cmd, 1, 1, 1);
                    p_vkEndCommandBuffer(cmd);
                    p_vkCreateFence(dev, &fci, NULL, &fence);
                    p_vkQueueSubmit(queue, 1, &si, fence);
                    p_vkWaitForFences(dev, 1, &fence, VK_TRUE, 5000000000ull);
                    p_vkDestroyFence(dev, fence, NULL);
                    for (uint32_t i = 0; i < 64; ++i) lid_good += (words[i] == i + 0x100u);
                    if (lid_good == 64) pass_mask |= 2u;
                    p_vkDestroyPipeline(dev, ipipe, NULL);
                }
                p_vkDestroyPipelineLayout(dev, ipl, NULL);
                p_vkDestroyShaderModule(dev, imod, NULL);
            }
        }

        /* ---- Test 2C: smoke_wgid.comp (local_size_x=1, dispatch 16x1x1: data[wgid] = wgid + 0x200) ---- */
        for (uint32_t i = 0; i < 64; ++i) words[i] = 0xDEADBEEFu;
        {
            VkShaderModuleCreateInfo pmci = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
            pmci.codeSize = sizeof(kSpv_smoke_wgid_comp);
            pmci.pCode = kSpv_smoke_wgid_comp;
            VkShaderModule pmod = VK_NULL_HANDLE;
            if (p_vkCreateShaderModule(dev, &pmci, NULL, &pmod) == VK_SUCCESS) {
                VkPipelineLayoutCreateInfo pplci = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
                pplci.setLayoutCount = 1;
                pplci.pSetLayouts = &dsl;
                VkPipelineLayout ppl = VK_NULL_HANDLE;
                p_vkCreatePipelineLayout(dev, &pplci, NULL, &ppl);
                VkComputePipelineCreateInfo pci = { VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO };
                pci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
                pci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
                pci.stage.module = pmod;
                pci.stage.pName = "main";
                pci.layout = ppl;
                VkPipeline ppipe = VK_NULL_HANDLE;
                if (p_vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &pci, NULL, &ppipe) == VK_SUCCESS) {
                    p_vkResetCommandBuffer(cmd, 0);
                    p_vkBeginCommandBuffer(cmd, &cbi);
                    p_vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, ppipe);
                    p_vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, ppl, 0, 1, &dset, 0, NULL);
                    p_vkCmdDispatch(cmd, 16, 1, 1);
                    p_vkEndCommandBuffer(cmd);
                    p_vkCreateFence(dev, &fci, NULL, &fence);
                    p_vkQueueSubmit(queue, 1, &si, fence);
                    p_vkWaitForFences(dev, 1, &fence, VK_TRUE, 5000000000ull);
                    p_vkDestroyFence(dev, fence, NULL);
                    for (uint32_t i = 0; i < 16; ++i) wgid_good += (words[i] == i + 0x200u);
                    if (wgid_good == 16) pass_mask |= 4u;
                    p_vkDestroyPipeline(dev, ppipe, NULL);
                }
                p_vkDestroyPipelineLayout(dev, ppl, NULL);
                p_vkDestroyShaderModule(dev, pmod, NULL);
            }
        }

        /* ---- Test 2D: Full smoke_fill.comp (Push Constants + WorkGroupID + LocalID!) ---- */
        for (uint32_t i = 0; i < 1024; ++i) words[i] = 0xDEADBEEFu;
        VkShaderModuleCreateInfo smci = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
        smci.codeSize = sizeof(kSpv_smoke_fill_comp);
        smci.pCode = kSpv_smoke_fill_comp;
        VkShaderModule mod = VK_NULL_HANDLE;
        if (p_vkCreateShaderModule(dev, &smci, NULL, &mod) == VK_SUCCESS) {
            a510_mark(&mc, 0x610au);
            VkPushConstantRange pcr = { VK_SHADER_STAGE_COMPUTE_BIT, 0, 8 };
            VkPipelineLayoutCreateInfo plci = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
            plci.setLayoutCount = 1;
            plci.pSetLayouts = &dsl;
            plci.pushConstantRangeCount = 1;
            plci.pPushConstantRanges = &pcr;
            VkPipelineLayout pl = VK_NULL_HANDLE;
            p_vkCreatePipelineLayout(dev, &plci, NULL, &pl);
            a510_mark(&mc, 0x610bu);

            VkComputePipelineCreateInfo cpipe_ci = { VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO };
            cpipe_ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
            cpipe_ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
            cpipe_ci.stage.module = mod;
            cpipe_ci.stage.pName = "main";
            cpipe_ci.layout = pl;
            VkPipeline pipe = VK_NULL_HANDLE;
            if (p_vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cpipe_ci, NULL, &pipe) == VK_SUCCESS) {
                a510_mark(&mc, 0x6101u);
                p_vkResetCommandBuffer(cmd, 0);
                p_vkBeginCommandBuffer(cmd, &cbi);
                p_vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
                p_vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0, 1, &dset, 0, NULL);
                uint32_t pc[2] = { 3u, 0x1000u };
                p_vkCmdPushConstants(cmd, pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), pc);
                p_vkCmdDispatch(cmd, 16, 1, 1);
                p_vkEndCommandBuffer(cmd);
                a510_mark(&mc, 0x6102u);

                p_vkCreateFence(dev, &fci, NULL, &fence);
                p_vkQueueSubmit(queue, 1, &si, fence);
                p_vkWaitForFences(dev, 1, &fence, VK_TRUE, 5000000000ull);
                p_vkDestroyFence(dev, fence, NULL);
                a510_mark(&mc, 0x6103u);

                comp_good = 0;
                for (uint32_t i = 0; i < 1024; ++i) comp_good += (words[i] == i * 3u + 0x1000u);
                if (comp_good == 1024) pass_mask |= 8u;
                if (pass_mask == 0xFu) {
                    a510_mark(&mc, 0x6104u);
                } else {
                    /* y9MXX: M = pass bitmask (1=id0, 2=lid64, 4=wgid16, 8=fill1024), XX = diag byte */
                    uint8_t diag;
                    if (!(pass_mask & 1u)) {
                        diag = (id0_w3 != 0xCAFE0001u) ? 0xEEu : (uint8_t)(((id0_w0 & 0xFu) << 4) | (id0_w1 & 0xFu));
                    } else if (!(pass_mask & 2u)) {
                        diag = (uint8_t)lid_good;
                    } else if (!(pass_mask & 4u)) {
                        diag = (uint8_t)wgid_good;
                    } else {
                        diag = (uint8_t)(comp_good >> 2);
                    }
                    a510_mark(&mc, (uint16_t)(0x9000u | ((pass_mask & 0xFu) << 8) | diag));
                }
                p_vkDestroyPipeline(dev, pipe, NULL);
            }
            p_vkDestroyPipelineLayout(dev, pl, NULL);
            p_vkDestroyShaderModule(dev, mod, NULL);
        }
        char report2[64];
        snprintf(report2, sizeof(report2), "m=%x id0=%x,%x,%x lid=%d wg=%d f=%d",
                 pass_mask, id0_w0, id0_w1, id0_w2, lid_good, wgid_good, comp_good);
        a510_report_text(&mc, report2);
    }
    p_vkDestroyDescriptorPool(dev, dpool, NULL);
    p_vkDestroyDescriptorSetLayout(dev, dsl, NULL);

    uint32_t w0 = words[0], w1 = words[1];
    char report[64];
    snprintf(report, sizeof(report), "%.5s f=%d c=%d k=%08x w0=%08x w1=%08x",
             who, fill_good, comp_good, w_const, w0, w1);
    a510_report_text(&mc, report);

    p_vkDestroyBuffer(dev, buf, NULL);
    p_vkFreeMemory(dev, mem, NULL);
    p_vkDestroyCommandPool(dev, pool, NULL);
    p_vkDestroyDevice(dev, NULL);
    pDestroyInst(inst, NULL);
    if (mc.conn) mc.close_fn(mc.conn);
    return (fill_good == 1024 && comp_good == 1024) ? 0 : 1;
}

#pragma clang diagnostic pop

#endif
