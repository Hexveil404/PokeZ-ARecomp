// Intel XeSS Super Resolution for the temporal anti-aliasing (exec.c fsr2_copy): fed what FSR 2 and DLSS are fed - the
// jittered picture, the scene's depth (reversed), the motion vectors.
//
// No file of Intel's is compiled in or shipped. libxess.dll is the player's own copy, next to lasrecomp.exe, loaded at run
// time; the few types used are declared here from the documented interface of XeSS 1.3 to 3 (plain C, 8 byte packing).
//
// XeSS makes its own images, pipelines and descriptors on our device and records compute work into a command buffer it is
// handed. It wants its inputs in VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL and makes no barriers for them (to_layout).
#include "vk_xess.h"
#include "vk.h"
#include "record.h"
#include "vk_framegen.h"  // (vk_fg_queue_lock)
#include "../../rt.h"
#include "../../platform.h"
#include "../../dll_check.h"

#ifdef _WIN32
#include <windows.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct { uint32_t x, y; } X2;  // a size, or a place in an image
typedef struct { VkImageView view; VkImage image; VkImageSubresourceRange range; VkFormat format; uint32_t w, h; } XView;
typedef struct {  // one frame
    XView color, velocity, depth, exposure_tex, mask, out;
    float jx, jy, exposure;
    uint32_t reset, w, h;  // (w, h: the part of the inputs that holds the picture)
    X2 color_base, mv_base, depth_base, mask_base, reserved, out_base;
} XExec;
typedef struct {
    X2 out;
    int quality;
    uint32_t flags, node, visible;
    VkDeviceMemory buf_heap;
    uint64_t buf_off;
    VkDeviceMemory tex_heap;
    uint64_t tex_off;
    VkPipelineCache cache;
} XInit;
typedef struct { uint16_t major, minor, patch, reserved; } XVer;
typedef struct { uint32_t descriptors; uint64_t buf, tex; } XProps;
_Static_assert(sizeof(XView) == 48 && sizeof(XExec) == 360 && sizeof(XInit) == 64 && sizeof(XVer) == 8 && sizeof(XProps) == 24, "libxess's interface");
enum { XQ_BALANCED = 102 };  // (2.0 times the width and height; takes 1.0 to 2.0)
enum { XF_INVERTED_DEPTH = 1 << 1, XF_LDR = 1 << 6 };
typedef int XResult;  // 0 done, above 0 a warning, below 0 an error
typedef struct XContext XContext;
typedef void (*XLog)(const char *msg, int level);  // (level: 0 debug, 1 info, 2 warning, 3 error)

#define XESS_FUNCTIONS(F) \
    F(GetVersion, (XVer *)) \
    F(VKGetRequiredInstanceExtensions, (uint32_t *, const char *const **, uint32_t *)) \
    F(VKGetRequiredDeviceExtensions, (VkInstance, VkPhysicalDevice, uint32_t *, const char *const **)) \
    F(VKGetRequiredDeviceFeatures, (VkInstance, VkPhysicalDevice, void **)) \
    F(VKCreateContext, (VkInstance, VkPhysicalDevice, VkDevice, XContext **)) \
    F(VKInit, (XContext *, const XInit *)) \
    F(VKExecute, (XContext *, VkCommandBuffer, const XExec *)) \
    F(GetOptimalInputResolution, (XContext *, const X2 *, int, X2 *, X2 *, X2 *)) \
    F(GetProperties, (XContext *, const X2 *, XProps *)) \
    F(SetLoggingCallback, (XContext *, int, XLog)) \
    F(IsOptimalDriver, (XContext *)) \
    F(DestroyContext, (XContext *))
#define F(name, args) typedef XResult (*XFn_##name) args;
XESS_FUNCTIONS(F)
#undef F

static struct {
#define F(name, args) XFn_##name name;
    XESS_FUNCTIONS(F)
#undef F
    XVer version;
    bool usable;   // loaded, and the device has all it asks for
    bool failed;   // no context, or off after three errors in a row: until the settings change
    unsigned key;  // (the settings that failed: vk_taa_settings_key)
    int bad;
    XContext *ctx;
    unsigned long thread;  // (the one that made the context: the library wants all calls from one)
    uint32_t ow, oh;       // the output size it was set up for
    X2 lo;                 // ... and the smallest picture it takes for that
    bool restart;          // the next frame starts the history again
    // what the device was made with (vk_xess_init)
    VkInstance inst;
    VkPhysicalDevice phys;
    VkDevice dev;
} X;

extern unsigned vk_taa_settings_key(void);  // (exec.c)
extern bool vk_upscale_fail_test(void);

// LARECOMP_XESS: 0 or not set never, 1 it resolves the scene whatever the settings say, 2 only the device is made for it
static int xess_switch(void) {
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("LARECOMP_XESS");
        v = e && *e ? atoi(e) : 0;
        if (v < 0 || v > 2) v = 0;
    }
    return v;
}

bool vk_xess_wanted(void) {
    static int w = -1;
    if (w >= 0) return w;
    w = 0;
    if (!xess_switch()) return false;
    unsigned e = dll_check("libxess.dll");
    if (e == DLL_MISSING) LOG("[xess] libxess.dll is missing from %s\n", dll_folder());
    else if (e) LOG("[xess] libxess.dll in %s can't be loaded (error %u)\n", dll_folder(), e);
    else w = 1;
    return w;
}

// ================================================================== the device
static VkPhysicalDeviceMutableDescriptorTypeFeaturesEXT mut = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MUTABLE_DESCRIPTOR_TYPE_FEATURES_EXT};

void vk_xess_features(VkPhysicalDevice phys, VkPhysicalDeviceFeatures2 *f, VkPhysicalDeviceVulkan13Features *f13) {
    if (g_vk.dozen) return;  // (DirectX 12: the device is Mesa's, not the GPU's own)
    VkPhysicalDeviceVulkan13Features h13 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    VkPhysicalDeviceMutableDescriptorTypeFeaturesEXT hm = {.sType = mut.sType, .pNext = f13 ? &h13 : NULL};
    VkPhysicalDeviceFeatures2 h = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &hm};
    vkGetPhysicalDeviceFeatures2(phys, &h);
    if (h.features.shaderStorageImageWriteWithoutFormat) f->features.shaderStorageImageWriteWithoutFormat = VK_TRUE;
    if (f13 && h13.shaderIntegerDotProduct) f13->shaderIntegerDotProduct = VK_TRUE;
    if (hm.mutableDescriptorType) mut.mutableDescriptorType = VK_TRUE, mut.pNext = f->pNext, f->pNext = &mut;
    LOG("[xess] device: mutable descriptors %s, storage images written without a format %s, integer dot product %s\n",
        hm.mutableDescriptorType ? "on" : "missing", h.features.shaderStorageImageWriteWithoutFormat ? "on" : "missing",
        !f13 ? "missing (Vulkan 1.2)" : h13.shaderIntegerDotProduct ? "on" : "missing");
}

// The features of one structure the library asks for against the same ones of ours: how many are off
static int lacking(const char *what, const VkBool32 *want, const VkBool32 *on, size_t n) {
    int k = 0;
    for (size_t i = 0; i < n; i++)
        if (want[i] && !(on && on[i])) k++, LOG("[xess] feature %d of %s is asked for and not on\n", (int)i, what);
        else if (want[i]) LOG("[xess] asks for feature %d of %s: on\n", (int)i, what);
    return k;
}
static const void *in_chain(const void *chain, VkStructureType t) {
    for (const VkBaseInStructure *s = chain; s; s = s->pNext) if (s->sType == t) return s;
    return NULL;
}
static int features_lacking(const void *want, const void *on) {
    static const struct { VkStructureType t; const char *name; size_t first, last; } known[] = {
#define S(type, st, a, b) {st, #type, offsetof(type, a), offsetof(type, b)}
        S(VkPhysicalDeviceFeatures2, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, features.robustBufferAccess, features.inheritedQueries),
        S(VkPhysicalDeviceVulkan11Features, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, storageBuffer16BitAccess, shaderDrawParameters),
        S(VkPhysicalDeviceVulkan12Features, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, samplerMirrorClampToEdge, subgroupBroadcastDynamicId),
        S(VkPhysicalDeviceVulkan13Features, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, robustImageAccess, maintenance4),
        S(VkPhysicalDeviceMutableDescriptorTypeFeaturesEXT, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MUTABLE_DESCRIPTOR_TYPE_FEATURES_EXT,
          mutableDescriptorType, mutableDescriptorType),
#undef S
    };
    int k = 0;
    for (const VkBaseInStructure *s = want; s; s = s->pNext) {
        size_t i = 0;
        while (i < sizeof known / sizeof *known && known[i].t != s->sType) i++;
        if (i < sizeof known / sizeof *known) {
            const char *o = in_chain(on, s->sType);
            k += lacking(known[i].name, (const VkBool32 *)((const char *)s + known[i].first), o ? (const VkBool32 *)(o + known[i].first) : NULL,
                         (known[i].last - known[i].first) / sizeof(VkBool32) + 1);
            continue;
        }
        // (two that Vulkan 1.2 and 1.3 hold among their own)
        const VkPhysicalDeviceVulkan12Features *o12 = in_chain(on, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES);
        const VkPhysicalDeviceVulkan13Features *o13 = in_chain(on, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES);
        if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES) {
            const VkPhysicalDeviceShaderFloat16Int8Features *w = (const void *)s;
            const VkBool32 a[2] = {w->shaderFloat16, w->shaderInt8}, b[2] = {o12 && o12->shaderFloat16, o12 && o12->shaderInt8};
            k += lacking("16-bit floats, 8-bit integers", a, b, 2);
        } else if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_INTEGER_DOT_PRODUCT_FEATURES) {
            const VkPhysicalDeviceShaderIntegerDotProductFeatures *w = (const void *)s;
            const VkBool32 b = o13 && o13->shaderIntegerDotProduct;
            k += lacking("integer dot product", &w->shaderIntegerDotProduct, &b, 1);
        } else k++, LOG("[xess] asks for features of a kind not known here (structure %d)\n", (int)s->sType);
    }
    return k;
}

static bool load(void) {
    char u[1400];
    wchar_t path[1400];
    snprintf(u, sizeof u, "%s\\libxess.dll", dll_folder());
    if (!MultiByteToWideChar(CP_UTF8, 0, u, -1, path, 1400)) return false;
    uint64_t t0 = plat_now_ns();
    HMODULE m = LoadLibraryExW(path, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!m) {  // (126: one of the DLLs it needs itself is missing - Microsoft's Visual C++ runtime)
        LOG("[xess] %s didn't load: error %lu\n", u, GetLastError());
        return false;
    }
#define F(name, args) \
    X.name = (XFn_##name)(void *)GetProcAddress(m, "xess" #name); \
    if (!X.name) { LOG("[xess] %s has no xess" #name ": too old?\n", u); return false; }
    XESS_FUNCTIONS(F)
#undef F
    XResult r = X.GetVersion(&X.version);
    LOG("[xess] XeSS %u.%u.%u (result %d), %s, loaded in %.0f ms\n", X.version.major, X.version.minor, X.version.patch, r, u, (plat_now_ns() - t0) / 1e6);
    return r >= 0;
}

void vk_xess_init(VkInstance inst, VkPhysicalDevice phys, VkDevice dev, const VkDeviceCreateInfo *ci) {
    if (!vk_xess_wanted() || xess_switch() != 1) return;
    if (g_vk.dozen) { LOG("[xess] not with DirectX 12\n"); return; }
    if (!load()) return;
    uint32_t n = 0, api = 0;
    const char *const *e = NULL;
    XResult r = X.VKGetRequiredInstanceExtensions(&n, &e, &api);
    LOG("[xess] instance: result %d, Vulkan %u.%u, %u extensions\n", r, VK_API_VERSION_MAJOR(api), VK_API_VERSION_MINOR(api), n);
    // (an instance extension can't be checked here: named, so that a log shows it)
    for (uint32_t i = 0; r >= 0 && i < n; i++) LOG("[xess]   %s\n", e[i]);
    if (r < 0) return;
    int lack = 0;
    n = 0, e = NULL;
    r = X.VKGetRequiredDeviceExtensions(inst, phys, &n, &e);
    LOG("[xess] device: result %d, %u extensions\n", r, n);
    if (r < 0) return;
    for (uint32_t i = 0; i < n; i++) {
        bool on = false;
        for (uint32_t k = 0; k < ci->enabledExtensionCount && !on; k++) on = !strcmp(ci->ppEnabledExtensionNames[k], e[i]);
        LOG("[xess]   %s: %s\n", e[i], on ? "on" : "not on");
        lack += !on;
    }
    void *want = NULL;
    r = X.VKGetRequiredDeviceFeatures(inst, phys, &want);
    LOG("[xess] features: result %d\n", r);
    if (r < 0) return;
    lack += features_lacking(want, ci->pNext);
    if (lack) { LOG("[xess] the device lacks %d of what it asks for: not used\n", lack); return; }
    X.inst = inst, X.phys = phys, X.dev = dev;
    X.usable = true;
}

// ================================================================== the context, on the thread that records
bool vk_xess_available(void) { return X.ctx && !X.failed; }

static void message(const char *msg, int level) {  // (from any thread)
    static const char *const kind[] = {"debug", "info", "warning", "error"};
    size_t l = msg ? strlen(msg) : 0;
    while (l && (msg[l - 1] == '\n' || msg[l - 1] == '\r')) l--;
    static LONG n;
    if (l && InterlockedIncrement(&n) <= 200) LOG("[xess] library, %s: %.*s\n", kind[level & 3], (int)l, msg);
}

static bool fail(const char *what, XResult r) {
    X.failed = ++X.bad >= 3, X.restart = true;
    LOG("[xess] %s failed (%d)%s\n", what, r, X.failed ? ": off" : "");
    return false;
}

void vk_xess_frame(void) {
    if (X.key != vk_taa_settings_key()) X.key = vk_taa_settings_key(), X.failed = false, X.bad = 0;  // (another choice: another chance)
    if (X.ctx || !X.usable || X.failed) return;
    uint64_t t0 = plat_now_ns();
    XResult r = X.VKCreateContext(X.inst, X.phys, X.dev, &X.ctx);
    if (r < 0 || !X.ctx) {
        X.ctx = NULL, X.failed = true;
        LOG("[xess] this GPU or driver was refused (%d)\n", r);
        return;
    }
    X.thread = GetCurrentThreadId();
    X.ow = X.oh = 0;
    const char *e = getenv("LARECOMP_XESS_LOG");  // (=1: all of the library's messages, not only errors)
    X.SetLoggingCallback(X.ctx, e && atoi(e) ? 0 : 3, message);
    LOG("[xess] context made in %.0f ms (%d) on thread %lu%s\n", (plat_now_ns() - t0) / 1e6, r, X.thread,
        X.IsOptimalDriver(X.ctx) ? "; the library calls this GPU driver old" : "");
}

static void still(void) {  // nothing of ours runs on the GPU, no thread uses its queues
    rec_idle();
    vkDeviceWaitIdle(g_vk.dev);
}

void vk_xess_destroy(VkDevice dev) {
    (void)dev;
    if (!X.ctx) return;
    still();
    XResult r = X.DestroyContext(X.ctx);
    LOG("[xess] context let go (%d)\n", r);
    X.ctx = NULL;
}

// Sets the context up for an output size: compiles its shaders, uploads the network, makes its images. The caller waits.
static bool set_up(uint32_t ow, uint32_t oh) {
    const X2 out = {ow, oh};
    X2 best = {0, 0}, hi = {0, 0};
    XProps p = {0};
    still();
    XInit in = {.out = out, .quality = XQ_BALANCED, .flags = XF_LDR | XF_INVERTED_DEPTH, .cache = g_vk.pcache};
    uint64_t t0 = plat_now_ns();
    vk_fg_queue_lock();  // (it uploads by itself: no other thread may use the queues meanwhile)
    XResult r = X.VKInit(X.ctx, &in);
    vk_fg_queue_unlock();
    double ms = (plat_now_ns() - t0) / 1e6;
    if (r < 0) return fail("setting up", r);
    X.GetOptimalInputResolution(X.ctx, &out, XQ_BALANCED, &best, &X.lo, &hi);
    X.GetProperties(X.ctx, &out, &p);
    LOG("[xess] set up for %ux%u, Balanced (%d) in %.0f ms: draw at %ux%u, takes %ux%u to %ux%u; %.0f + %.0f MB of buffers and images for each frame's work\n",
        ow, oh, r, ms, best.x, best.y, X.lo.x, X.lo.y, hi.x, hi.y, p.buf / 1e6, p.tex / 1e6);
    X.ow = ow, X.oh = oh, X.restart = true;
    return true;
}

// The inputs between the layout they stay in and the one XeSS reads them in
static void to_layout(VkCommandBuffer cmd, const VkFsr2Frame *f, bool back) {
    const bool stencil = f->depth_format == VK_FORMAT_D24_UNORM_S8_UINT || f->depth_format == VK_FORMAT_D32_SFLOAT_S8_UINT || f->depth_format == VK_FORMAT_D16_UNORM_S8_UINT;
    const VkImage im[3] = {f->color, f->mv, f->depth};
    VkImageMemoryBarrier b[3];
    for (int i = 0; i < 3; i++)
        b[i] = (VkImageMemoryBarrier){
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .srcAccessMask = back ? VK_ACCESS_SHADER_READ_BIT : VK_ACCESS_MEMORY_WRITE_BIT,
            .dstAccessMask = back ? VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT : VK_ACCESS_SHADER_READ_BIT,
            .oldLayout = back ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL,
            .newLayout = back ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = im[i],
            .subresourceRange = {i < 2 ? VK_IMAGE_ASPECT_COLOR_BIT : VK_IMAGE_ASPECT_DEPTH_BIT | (stencil ? VK_IMAGE_ASPECT_STENCIL_BIT : 0),
                                 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS}};
    vkCmdPipelineBarrier(cmd, back ? VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT : VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                         back ? VK_PIPELINE_STAGE_ALL_COMMANDS_BIT : VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, NULL, 0, NULL, 3, b);
}

static XView view(VkImageView v, VkImage im, VkImageAspectFlags aspect, VkFormat fmt, uint32_t w, uint32_t h) {
    return (XView){v, im, {aspect, 0, 1, 0, 1}, fmt, w, h};
}

bool vk_xess_record(VkCommandBuffer cmd, const VkFsr2Frame *f) {
    if (!vk_xess_available()) return false;
    static bool said;
    if (GetCurrentThreadId() != X.thread && !said) said = true, LOG("[xess] called from thread %lu, not the one that made it\n", GetCurrentThreadId());
    if ((f->ow != X.ow || f->oh != X.oh) && !set_up(f->ow, f->oh)) return false;
    if (f->w < X.lo.x || f->h < X.lo.y) return fail("a picture smaller than it takes", 0);
    // LARECOMP_XESS_JX / _JY = -1: the jitter handed over the other way on that axis (test)
    static float sx = 0, sy = 0;
    if (!sx) {
        const char *a = getenv("LARECOMP_XESS_JX"), *b = getenv("LARECOMP_XESS_JY");
        sx = a ? (float)atof(a) : 1, sy = b ? (float)atof(b) : 1;
    }
    to_layout(cmd, f, false);
    // (the picture and its depth: images of the shown size, drawn in their top-left w x h)
    const XExec e = {.color = view(f->color_view, f->color, VK_IMAGE_ASPECT_COLOR_BIT, f->color_format, f->cw, f->ch),
                     .velocity = view(f->mv_view, f->mv, VK_IMAGE_ASPECT_COLOR_BIT, VK_FORMAT_R16G16_SFLOAT, f->w, f->h),
                     .depth = view(f->depth_view, f->depth, VK_IMAGE_ASPECT_DEPTH_BIT, f->depth_format, f->cw, f->ch),
                     .out = view(f->out_view, f->out, VK_IMAGE_ASPECT_COLOR_BIT, f->out_format, f->ow, f->oh),
                     .jx = f->jx * sx, .jy = f->jy * sy, .exposure = 1, .reset = f->reset || X.restart, .w = f->w, .h = f->h};
    XResult r = vk_upscale_fail_test() ? -1000 : X.VKExecute(X.ctx, cmd, &e);
    to_layout(cmd, f, true);
    if (r < 0) return fail("a frame", r);
    X.bad = 0, X.restart = false;
    return true;
}

#else  // (no XeSS library for other systems)
bool vk_xess_wanted(void) { return false; }
void vk_xess_features(VkPhysicalDevice phys, VkPhysicalDeviceFeatures2 *f, VkPhysicalDeviceVulkan13Features *f13) { (void)phys, (void)f, (void)f13; }
void vk_xess_init(VkInstance inst, VkPhysicalDevice phys, VkDevice dev, const VkDeviceCreateInfo *ci) { (void)inst, (void)phys, (void)dev, (void)ci; }
bool vk_xess_available(void) { return false; }
void vk_xess_frame(void) {}
void vk_xess_destroy(VkDevice dev) { (void)dev; }
bool vk_xess_record(VkCommandBuffer cmd, const VkFsr2Frame *f) { (void)cmd, (void)f; return false; }
#endif
