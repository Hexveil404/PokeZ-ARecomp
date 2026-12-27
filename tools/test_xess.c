// Intel XeSS (runtime/nvn/vulkan/xess.c, xess_rules.h) without Intel's library, a GPU or game files: the sizes and the jitter
// it is handed on every system; on Windows also the calls themselves, against functions in here that check their order.
//   clang -std=gnu11 -O1 -Iruntime tools/test_xess.c -o build/test-xess -lm && build/test-xess
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "nvn/vulkan/xess_rules.h"

static int bad, checks;
#define CHECK(c, ...) ((c) ? (void)checks++ : (checks++, bad++, printf("FAIL line %d %s: ", __LINE__, #c), printf(__VA_ARGS__), (void)printf("\n")))

static void rules(void) {
    static const uint32_t size[][2] = {{640, 360}, {854, 480}, {960, 540}, {1024, 768}, {1280, 720}, {1280, 800}, {1366, 768}, {1440, 1080}, {1600, 900},
        {1680, 1050}, {1707, 960}, {1920, 1080}, {1920, 1200}, {2048, 1152}, {2160, 1440}, {2256, 1504}, {2560, 1080}, {2560, 1440}, {2560, 1600}, {2880, 1620},
        {2880, 1800}, {2880, 2160}, {3000, 2000}, {3200, 1800}, {3440, 1440}, {3840, 1080}, {3840, 1600}, {3840, 2160}, {3840, 2400}, {4096, 2160}, {5120, 1440},
        {5120, 2160}, {5120, 2880}, {6016, 3384}, {7680, 2160}, {7680, 4320}, {1001, 563}, {1279, 719}, {3413, 1920}, {2561, 1441}};
    for (size_t s = 0; s < sizeof size / sizeof *size; s++)
        for (int pct = 33; pct <= 100; pct++) {
            const uint32_t W = size[s][0], H = size[s][1];
            const float k = xess_share(pct, W, H, 0);
            CHECK(k > 0 && k <= 1, "%d%% of %ux%u: %f", pct, W, H, k);
            // (as device.c and exec.c do it: the render scale times the share, back to pixels of the image)
            const float ax = W / 1920.0f, ay = H / 1080.0f;
            const uint32_t w = (uint32_t)lroundf(W * (float)(ax * k) / ax), h = (uint32_t)lroundf(H * (float)(ay * k) / ay);
            const int m = xess_mode(pct, w, h, W, H);
            CHECK(m >= 0, "no mode takes %ux%u for %ux%u (%d%%)", w, h, W, H, pct);
            if (m < 0) continue;
            CHECK(m == xess_mode_of(pct), "%d%% of %ux%u: %ux%u is mode %d, not %d", pct, W, H, w, h, xess_modes[m].q, xess_modes[xess_mode_of(pct)].q);
            CHECK(w * 3 >= W && h * 3 >= H, "%ux%u is less than a third of %ux%u", w, h, W, H);
            // (a mode's own size: the smallest it takes, a pixel more at most on one side where the other needs it)
            if (xess_modes[m].pct == pct) CHECK(w <= xess_least(m, W) + 1 + W / H && h <= xess_least(m, H) + 1 + H / W, "%d%% of %ux%u: %ux%u", pct, W, H, w, h);
            // (one pixel to spare, handheld mode: rounded once more, down at worst)
            const float k1 = xess_share(pct, W, H, 1);
            CHECK(k1 >= k && xess_mode(pct, (uint32_t)(W * k1), (uint32_t)(H * k1), W, H) >= 0, "%d%% of %ux%u with one to spare", pct, W, H);
        }
    // what the library itself answered on an RTX 4070 (xessGetOptimalInputResolution, 2.0.2), best mode first
    static const uint32_t asked[][15] = {
        {3840, 3840, 2954, 2560, 2259, 1920, 1670, 1280}, {2160, 2160, 1662, 1440, 1271, 1080, 940, 720}, {2560, 2560, 1970, 1707, 1506, 1280, 1114, 854},
        {1440, 1440, 1108, 960, 848, 720, 627, 480}, {3440, 3440, 2647, 2294, 2024, 1720, 1496, 1147}, {1366, 1366, 1051, 911, 804, 683, 594, 456}};
    for (size_t s = 0; s < sizeof asked / sizeof *asked; s++)
        for (int m = 0; m < XESS_MODES; m++) CHECK(xess_least(m, asked[s][0]) == asked[s][m + 1], "mode %d of %u: %u", xess_modes[m].q, asked[s][0], xess_least(m, asked[s][0]));
    // another size than the chosen mode's: one that takes it, the chosen one where it can
    CHECK(xess_mode(50, 1920, 1080, 1920, 1080) == xess_mode_of(50), "a whole frame while upscaling keeps the mode");
    CHECK(xess_mode(100, 1920, 1080, 1920, 1080) == 0, "Native Anti-Aliasing");
    CHECK(xess_mode(100, 1919, 1080, 1920, 1080) > 0, "not the whole: another mode");
    CHECK(xess_mode(59, 400, 225, 1920, 1080) == -1 && xess_mode(59, 1921, 1080, 1920, 1080) == -1, "too small, too large");
    for (int i = 0; i <= 1000; i++) {  // the jitter: in range, and the same sample
        const float j = i / 1000.0f;
        uint32_t from;
        const float x = xess_jitter(j, &from);
        CHECK(x >= -0.5f && x <= 0.5f && from <= 1 && fabsf((float)from + x - j) < 1e-6f, "jitter %f: %f from %u", j, x, from);
    }
}

#ifdef _WIN32
#include "../runtime/nvn/vulkan/xess.c"

// ---- what xess.c needs of the program
VkG g_vk;
Settings g_settings = {.taa = TAA_XESS, .xess_render = 59};
static unsigned key = 1, file_error;
static bool gpu_lacks, fail_test;
static int idles, waits, locks;
uint64_t plat_now_ns(void) { static uint64_t t; return t += 1000000; }
unsigned dll_check(const char *rel) { (void)rel; return file_error; }
const char *dll_folder(void) { return "."; }
unsigned vk_taa_settings_key(void) { return key; }
bool vk_upscale_fail_test(void) { return fail_test; }
void rec_idle(void) { idles++; }
void vk_fg_queue_lock(void) { locks++; }
void vk_fg_queue_unlock(void) { locks--; }
VKAPI_ATTR VkResult VKAPI_CALL vkDeviceWaitIdle(VkDevice d) { (void)d, waits++; return VK_SUCCESS; }
VKAPI_ATTR void VKAPI_CALL vkGetPhysicalDeviceFeatures2(VkPhysicalDevice p, VkPhysicalDeviceFeatures2 *f) {
    (void)p;
    for (VkBaseOutStructure *s = (void *)f; s; s = s->pNext) {
        const int k = known_at(s->sType);
        for (int i = 0; k >= 0 && i < known[k].n; i++) bools(k, s)[i] = !(gpu_lacks && k == K_VkPhysicalDeviceMutableDescriptorTypeFeaturesEXT);
    }
}
static VkDriverId driver = VK_DRIVER_ID_NVIDIA_PROPRIETARY;
VKAPI_ATTR void VKAPI_CALL vkGetPhysicalDeviceProperties2(VkPhysicalDevice p, VkPhysicalDeviceProperties2 *o) {
    (void)p;
    for (VkBaseOutStructure *s = (void *)o; s; s = s->pNext)
        if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES) ((VkPhysicalDeviceDriverProperties *)s)->driverID = driver;
}
static VkResult offers(uint32_t *n, VkExtensionProperties *p) {
    if (p) snprintf(p[0].extensionName, sizeof p[0].extensionName, "%s", VK_EXT_MUTABLE_DESCRIPTOR_TYPE_EXTENSION_NAME);
    *n = 1;
    return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL vkEnumerateDeviceExtensionProperties(VkPhysicalDevice d, const char *l, uint32_t *n, VkExtensionProperties *p) { (void)d, (void)l; return offers(n, p); }
VKAPI_ATTR VkResult VKAPI_CALL vkEnumerateInstanceExtensionProperties(const char *l, uint32_t *n, VkExtensionProperties *p) { (void)l; return offers(n, p); }
static VkImageLayout layouts[3];  // colour, motion, depth
VKAPI_ATTR void VKAPI_CALL vkCmdPipelineBarrier(VkCommandBuffer c, VkPipelineStageFlags a, VkPipelineStageFlags b, VkDependencyFlags f, uint32_t nm, const VkMemoryBarrier *m,
                                                uint32_t nb, const VkBufferMemoryBarrier *bb, uint32_t ni, const VkImageMemoryBarrier *im) {
    (void)c, (void)a, (void)b, (void)f, (void)nm, (void)m, (void)nb, (void)bb;
    CHECK(ni == 3, "%u images", ni);
    for (uint32_t i = 0; i < ni; i++) CHECK(im[i].oldLayout == layouts[i], "image %u leaves a layout it isn't in", i), layouts[i] = im[i].newLayout;
}

// ---- Intel's library as it behaves: what it says of a wrong order, and that a context broken by an error mustn't be used
static struct { int contexts, builds, inits, frames, destroys, polls, status, init_result, frame_result, broken; uint32_t flags; VkPipelineCache cache; XInit in; XExec e; } lib;
static const char *const lib_ext[] = {VK_EXT_MUTABLE_DESCRIPTOR_TYPE_EXTENSION_NAME};
static XResult l_version(XVer *v) { *v = (XVer){2, 0, 2, 0}; return 0; }
static XResult l_inst(uint32_t *n, const char *const **e, uint32_t *api) { *n = 0, *e = NULL, *api = VK_API_VERSION_1_1; return 0; }
static XResult l_exts(VkInstance i, VkPhysicalDevice p, uint32_t *n, const char *const **e) { (void)i, (void)p; *n = 1, *e = lib_ext; return 0; }
static XResult l_feats(VkInstance i, VkPhysicalDevice p, void **f) {
    (void)i, (void)p;
    static VkPhysicalDeviceMutableDescriptorTypeFeaturesEXT m = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MUTABLE_DESCRIPTOR_TYPE_FEATURES_EXT, .mutableDescriptorType = 1};
    static VkPhysicalDeviceShaderFloat16Int8Features i8 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES, .pNext = &m, .shaderInt8 = 1};
    static VkPhysicalDeviceFeatures2 f2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &i8, .features.shaderStorageImageWriteWithoutFormat = 1};
    *f = &f2;
    return 0;
}
static XResult l_create(VkInstance i, VkPhysicalDevice p, VkDevice d, XContext **c) { (void)i, (void)p, (void)d; lib.contexts++, lib.builds = lib.inits = lib.broken = 0; *c = (XContext *)&lib; return 0; }
static XResult l_build(XContext *c, VkPipelineCache h, bool wait, uint32_t flags) {
    CHECK(c && !wait && !lib.inits && !lib.broken, "a build after an init, or one that blocks");
    lib.builds++, lib.flags = flags, lib.cache = h, lib.polls = 0;
    return 0;
}
static XResult l_status(XContext *c) { CHECK(c && lib.builds, "asked before a build"); return lib.polls++ < 3 ? XE_IN_PROGRESS : lib.status; }
static XResult l_init(XContext *c, const XInit *in) {
    CHECK(c && lib.builds && lib.polls > 3 && !lib.broken && locks == 1 && idles && waits, "an init before the build is ready, on a broken context, or with the GPU or the queues in use");
    idles = waits = 0;
    CHECK(in->flags == lib.flags && in->cache == lib.cache, "other flags or another cache than the build's");
    lib.inits++, lib.in = *in;
    if (lib.init_result < 0) lib.broken = 1;
    return lib.init_result;
}
static XResult l_run(XContext *c, VkCommandBuffer cmd, const XExec *e) {
    (void)cmd;
    CHECK(c && lib.inits && !lib.broken, "a frame before the init");
    CHECK(fabsf(e->jx) <= 0.5f && fabsf(e->jy) <= 0.5f, "jitter %f %f", e->jx, e->jy);
    CHECK(e->color_base.x + e->w <= e->color.w && e->color_base.y + e->h <= e->color.h && e->mv_base.x + e->w <= e->velocity.w && e->depth_base.y + e->h <= e->depth.h, "past the images");
    for (int i = 0; i < 3; i++) CHECK(layouts[i] == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, "image %d in layout %d", i, layouts[i]);
    lib.frames++, lib.e = *e;
    return lib.frame_result;
}
static XResult l_props(XContext *c, const X2 *o, XProps *p) { (void)c, (void)o, (void)p; return 0; }
static XResult l_log(XContext *c, int l, XLog f) { (void)c, (void)l, (void)f; return 0; }
static XResult l_driver(XContext *c) { (void)c; return 0; }
static XResult l_destroy(XContext *c) { CHECK(c && !lib.broken && idles && waits, "let go in use, or a broken one: the library crashes in it"); idles = waits = 0, lib.destroys++; return 0; }

static bool frame(uint32_t w, uint32_t h, uint32_t ow, uint32_t oh, float jx, float jy, int pct) {
    const uint32_t more = w < ow && h < oh;
    const VkFsr2Frame f = {.w = w, .h = h, .ow = ow, .oh = oh, .cw = ow, .ch = oh, .mw = w + more, .mh = h + more, .jx = jx, .jy = jy, .depth_format = VK_FORMAT_D24_UNORM_S8_UINT};
    const bool ok = vk_xess_record(VK_NULL_HANDLE, &f, pct);
    for (int i = 0; i < 3; i++) CHECK(layouts[i] == VK_IMAGE_LAYOUT_GENERAL, "image %d isn't back in its layout", i);
    return ok;
}
static void until_ready(void) { for (int i = 0; i < 10 && vk_xess_state() != XESS_READY; i++) vk_xess_frame(true); }

// A feature asked for through one of Vulkan's older, small structures is turned on in the core one the device is made with
static void small_structures(void) {
    VkPhysicalDeviceVulkan13Features all13 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    VkPhysicalDeviceVulkan12Features all12 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, .pNext = &all13};
    VkPhysicalDeviceVulkan11Features all11 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, .pNext = &all12};
    int rows = 0;
#define SAME(small, v, a, b) CHECK(place(&all11, K_VkPhysicalDevice##small##Features, 0) == &all##v.a && \
                                   place(&all11, K_VkPhysicalDevice##small##Features, known[K_VkPhysicalDevice##small##Features].n - 1) == &all##v.b, "another place"), rows++
    SAME(16BitStorage, 11, storageBuffer16BitAccess, storageInputOutput16);
    SAME(8BitStorage, 12, storageBuffer8BitAccess, storagePushConstant8);
    SAME(ShaderAtomicInt64, 12, shaderBufferInt64Atomics, shaderSharedInt64Atomics);
    SAME(DescriptorIndexing, 12, shaderInputAttachmentArrayDynamicIndexing, runtimeDescriptorArray);
    SAME(BufferDeviceAddress, 12, bufferDeviceAddress, bufferDeviceAddressMultiDevice);
    SAME(VulkanMemoryModel, 12, vulkanMemoryModel, vulkanMemoryModelAvailabilityVisibilityChains);
    SAME(ShaderFloat16Int8, 12, shaderFloat16, shaderInt8);
    SAME(SubgroupSizeControl, 13, subgroupSizeControl, computeFullSubgroups);
    SAME(ScalarBlockLayout, 12, scalarBlockLayout, scalarBlockLayout);
    SAME(ShaderSubgroupExtendedTypes, 12, shaderSubgroupExtendedTypes, shaderSubgroupExtendedTypes);
    SAME(TimelineSemaphore, 12, timelineSemaphore, timelineSemaphore);
    SAME(ShaderIntegerDotProduct, 13, shaderIntegerDotProduct, shaderIntegerDotProduct);
    SAME(Synchronization2, 13, synchronization2, synchronization2);
    SAME(Maintenance4, 13, maintenance4, maintenance4);
#undef SAME
    CHECK(rows == (int)(sizeof in_core / sizeof *in_core), "%d of the rows looked at", rows);
    for (size_t c = 0; c < sizeof in_core / sizeof *in_core; c++) {
        VkPhysicalDeviceVulkan13Features f13 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
        VkPhysicalDeviceVulkan12Features f12 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, .pNext = &f13};
        VkPhysicalDeviceVulkan11Features f11 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, .pNext = &f12};
        VkPhysicalDeviceFeatures2 f = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &f11};
        const int k = in_core[c].k, core = in_core[c].core;
        for (int i = 0; i < known[k].n; i++) turn_on(VK_NULL_HANDLE, &f, k, i);
        int on = 0;
        for (int i = 0; i < known[core].n; i++) on += bools(core, in_chain(&f, known[core].t))[i] != 0;
        CHECK(on == known[k].n && f.pNext == &f11 && !in_chain(&f, known[k].t), "%s: %d of %d on", known[k].name, on, known[k].n);
        f.pNext = NULL;  // (a device made without them: the small one)
        turn_on(VK_NULL_HANDLE, &f, k, 0);
        CHECK(in_chain(&f, known[k].t) && *place(&f, k, 0), "%s isn't there", known[k].name);
    }
}

static void library(void) {
    int code;
    for (int i = 0; i < 3; i++) layouts[i] = VK_IMAGE_LAYOUT_GENERAL;
    // no file: the device is left alone, FSR runs, and the reason is there to be told
    file_error = DLL_MISSING;
    vk_xess_prepare();
    const char *ext[8];
    uint32_t n = 0;
    VkExtensionProperties have = {.extensionName = VK_EXT_MUTABLE_DESCRIPTOR_TYPE_EXTENSION_NAME};
    VkPhysicalDeviceVulkan12Features f12 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    VkPhysicalDeviceFeatures2 f = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &f12};
    vk_xess_device_exts(VK_NULL_HANDLE, VK_NULL_HANDLE, &have, 1, ext, &n, 8);
    vk_xess_features(VK_NULL_HANDLE, &f, NULL);
    CHECK(!n && f.pNext == &f12 && !f.features.shaderStorageImageWriteWithoutFormat && !f12.shaderInt8, "the device changed without the file");
    VkDeviceCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &f};
    vk_xess_device(VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, &ci);
    CHECK(vk_xess_state() == XESS_OFF, "started by itself");
    vk_xess_frame(false);
    CHECK(vk_xess_state() == XESS_OFF, "started without being chosen");
    vk_xess_frame(true);
    CHECK(vk_xess_state() == XESS_FAILED && vk_xess_why(&code) == XESS_WHY_FILE && code == DLL_MISSING, "a missing file: %d %d", vk_xess_why(&code), code);

    // the file is put there while the game runs: seen when F1 opens, but the device wasn't made for it
#define F(name, fn) X.name = fn;
    F(GetVersion, l_version) F(VKGetRequiredInstanceExtensions, l_inst) F(VKGetRequiredDeviceExtensions, l_exts) F(VKGetRequiredDeviceFeatures, l_feats)
    F(VKCreateContext, l_create) F(VKBuildPipelines, l_build) F(GetPipelineBuildStatus, l_status) F(VKInit, l_init) F(VKExecute, l_run) F(GetProperties, l_props)
    F(SetLoggingCallback, l_log) F(IsOptimalDriver, l_driver) F(DestroyContext, l_destroy)
#undef F
    file_error = 0, X.lib = true;
    vk_xess_frame(true);
    CHECK(vk_xess_state() == XESS_FAILED && !lib.contexts, "tried again without a reason");
    vk_xess_look_again();
    vk_xess_frame(true);
    CHECK(vk_xess_why(&code) == XESS_WHY_RESTART && !lib.contexts, "a restart is needed: %d", vk_xess_why(&code));

    // DirectX 12: Mesa's device is left alone too, and the reason is told
    driver = VK_DRIVER_ID_MESA_DOZEN, g_vk.dozen = true, key++;
    vk_xess_prepare();
    vk_xess_device_exts(VK_NULL_HANDLE, VK_NULL_HANDLE, &have, 1, ext, &n, 8);
    vk_xess_features(VK_NULL_HANDLE, &f, NULL);
    CHECK(!n && f.pNext == &f12 && !f.features.shaderStorageImageWriteWithoutFormat && !f12.shaderInt8, "DirectX 12's device changed");
    vk_xess_frame(true);
    CHECK(vk_xess_why(&code) == XESS_WHY_DX12 && !lib.contexts, "on DirectX 12: %d", vk_xess_why(&code));
    driver = VK_DRIVER_ID_NVIDIA_PROPRIETARY, g_vk.dozen = false, key++;

    // the next start: the device gets what the library asks for, each feature where Vulkan 1.2 wants it
    memset(&X.on, 0, sizeof X.on), X.n_ext = 0;
    vk_xess_prepare();
    vk_xess_device_exts(VK_NULL_HANDLE, VK_NULL_HANDLE, &have, 1, ext, &n, 8);
    vk_xess_features(VK_NULL_HANDLE, &f, NULL);
    CHECK(n == 1 && f.features.shaderStorageImageWriteWithoutFormat && f12.shaderInt8, "%u extensions", n);
    CHECK(!in_chain(&f, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES), "the small structure beside Vulkan 1.2's");
    ci.enabledExtensionCount = n, ci.ppEnabledExtensionNames = ext;
    vk_xess_device(VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, &ci);
    gpu_lacks = true, X.on[K_VkPhysicalDeviceMutableDescriptorTypeFeaturesEXT].u_VkPhysicalDeviceMutableDescriptorTypeFeaturesEXT.mutableDescriptorType = 0, key++;
    vk_xess_frame(true);
    CHECK(vk_xess_why(&code) == XESS_WHY_CARD && !lib.contexts, "a GPU without it: %d", vk_xess_why(&code));
    gpu_lacks = false, X.on[K_VkPhysicalDeviceMutableDescriptorTypeFeaturesEXT].u_VkPhysicalDeviceMutableDescriptorTypeFeaturesEXT.mutableDescriptorType = 1, key++;
    vk_xess_frame(true);
    if (vk_xess_why(&code) == XESS_WHY_D3D12) { printf("(no Direct3D 12 here: %08x; the calls are not tested)\n", (unsigned)code); return; }
    CHECK(vk_xess_state() == XESS_BUILDING && lib.contexts == 1 && lib.builds == 1, "building in the background");
    CHECK(!frame(1130, 636, 1920, 1080, 0, 0, 59) && !lib.inits, "a frame while it builds");
    vk_xess_destroy(VK_NULL_HANDLE);
    CHECK(!lib.destroys, "let go while it builds");
    until_ready();
    CHECK(vk_xess_state() == XESS_READY && lib.contexts == 1, "ready");

    // frames: one init for each size and mode, the history started again after it and only then
    CHECK(frame(1130, 636, 1920, 1080, 0.7f, 0.2f, 59) && lib.inits == 1 && lib.in.quality == 103 && lib.e.reset, "the first frame");
    CHECK(lib.e.color_base.x == 1 && lib.e.color_base.y == 0 && fabsf(lib.e.jx + 0.3f) < 1e-6f && lib.e.jy == 0.2f, "a jitter past half a pixel");
    CHECK(frame(1130, 636, 1920, 1080, 0.2f, 0.9f, 59) && lib.inits == 1 && !lib.e.reset, "the second");
    CHECK(frame(1920, 1080, 1920, 1080, 0, 0, 59) && lib.inits == 1, "a whole frame in the same mode");
    CHECK(frame(1920, 1080, 1920, 1080, 0, 0, 100) && lib.inits == 2 && lib.in.quality == 106 && lib.e.reset, "Native Anti-Aliasing");
    CHECK(frame(1280, 720, 2560, 1440, 0.5f, 0.5f, 50) && lib.inits == 3 && lib.in.out.x == 2560 && lib.e.reset, "another size");
    CHECK(!frame(1920, 1080, 1920, 1080, 0.7f, 0, 100) && vk_xess_state() == XESS_READY, "no room for that jitter");
    CHECK(lib.contexts == 1 && !lib.destroys, "one context for all of them");

    // errors: three in a row and it is off, one between good ones is not; a changed setting starts it again
    lib.frame_result = -6;
    CHECK(!frame(1280, 720, 2560, 1440, 0, 0, 50) && !frame(1280, 720, 2560, 1440, 0, 0, 50) && vk_xess_state() == XESS_READY, "two errors");
    lib.frame_result = 0;
    CHECK(frame(1280, 720, 2560, 1440, 0, 0, 50) && lib.e.reset && vk_xess_state() == XESS_READY, "a good one after them");
    fail_test = true;
    for (int i = 0; i < 3; i++) frame(1280, 720, 2560, 1440, 0, 0, 50);
    fail_test = false;
    vk_xess_frame(true);
    CHECK(vk_xess_state() == XESS_FAILED && vk_xess_why(&code) == XESS_WHY_STOPPED, "three in a row");
    key++;
    until_ready();
    CHECK(vk_xess_state() == XESS_READY && frame(1280, 720, 2560, 1440, 0, 0, 50) && lib.contexts == 1, "another setting: again");
    vk_xess_destroy(VK_NULL_HANDLE);
    CHECK(lib.destroys == 1 && vk_xess_state() == XESS_OFF, "let go when unused");
    until_ready();
    CHECK(lib.contexts == 2 && frame(1280, 720, 2560, 1440, 0, 0, 50), "chosen again");

    // an init that fails: that context isn't touched again (l_destroy, l_init check it), and it isn't tried for ever
    lib.init_result = -5;
    CHECK(!frame(640, 360, 1280, 720, 0, 0, 50) && vk_xess_state() == XESS_FAILED && vk_xess_why(&code) == XESS_WHY_START && code == -5, "an init that fails");
    vk_xess_destroy(VK_NULL_HANDLE);
    for (int i = 0; i < 5; i++) key++, until_ready(), frame(640, 360, 1280, 720, 0, 0, 50), vk_xess_destroy(VK_NULL_HANDLE);
    CHECK(lib.contexts == 4 && lib.destroys == 1 && vk_xess_why(&code) == XESS_WHY_START && code == -5, "%d contexts", lib.contexts);
    // a build that fails
    lib.init_result = 0, lib.status = -1000, X.left = 0, key++;
    for (int i = 0; i < 10; i++) vk_xess_frame(true);
    CHECK(vk_xess_state() == XESS_FAILED && lib.contexts == 5 && lib.destroys == 1, "a build that fails");
    CHECK(!locks, "the queues left locked");
}
#endif

int main(void) {
    rules();
#ifdef _WIN32
    library();
    small_structures();
#endif
    printf("%d checks, %d failed\n", checks, bad);
    return bad != 0;
}
