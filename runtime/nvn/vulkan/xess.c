/*
 * Intel XeSS-SR (Xe Super Sampling) dynamic-loader for the Vulkan backend.
 * Loads libxess.dll next to the executable on Windows via LoadLibraryA/GetProcAddress.
 * ABI matches Intel XeSS SDK v3.0.2 (inc/xess/xess.h + inc/xess/xess_vk.h).
 * On non-Windows all functions are safe no-ops.
 */

#include "vk_xess.h"
#include "vk_fsr2.h"

#include <stddef.h>
#include <stdio.h>
#include <string.h>

#if defined(_WIN32) || defined(__CYGWIN__)
#include <windows.h>
extern void rec_idle(void);  // (record.c: the recorder submits on its own thread; call before vkDeviceWaitIdle)
#endif

/* ---------- Exact Intel XeSS SDK v3.0.2 types (Windows x64) ---------- */

typedef struct {
    uint32_t x;
    uint32_t y;
} xess_2d_t;

typedef xess_2d_t xess_coord_t;
typedef void *xess_context_handle_t;
typedef int32_t xess_result_t;

enum {
    XESS_RESULT_SUCCESS = 0,
    XESS_RESULT_WARNING_NONEXISTING_FOLDER = 1,
    XESS_RESULT_WARNING_OLD_DRIVER = 2,
    XESS_RESULT_ERROR_UNSUPPORTED_DEVICE = -1,
    XESS_RESULT_ERROR_UNSUPPORTED_DRIVER = -2,
    XESS_RESULT_ERROR_UNINITIALIZED = -3,
    XESS_RESULT_ERROR_INVALID_ARGUMENT = -4,
    XESS_RESULT_ERROR_DEVICE_OUT_OF_MEMORY = -5,
    XESS_RESULT_ERROR_DEVICE = -6,
    XESS_RESULT_ERROR_NOT_IMPLEMENTED = -7,
    XESS_RESULT_ERROR_INVALID_CONTEXT = -8,
    XESS_RESULT_ERROR_OPERATION_IN_PROGRESS = -9,
    XESS_RESULT_ERROR_UNSUPPORTED = -10,
    XESS_RESULT_ERROR_CANT_LOAD_LIBRARY = -11,
    XESS_RESULT_ERROR_WRONG_CALL_ORDER = -12,
    XESS_RESULT_ERROR_UNKNOWN = -1000,
};

typedef uint32_t xess_quality_settings_t;
enum {
    XESS_QUALITY_SETTING_ULTRA_PERFORMANCE = 100,
    XESS_QUALITY_SETTING_PERFORMANCE = 101,
    XESS_QUALITY_SETTING_BALANCED = 102,
    XESS_QUALITY_SETTING_QUALITY = 103,
    XESS_QUALITY_SETTING_ULTRA_QUALITY = 104,
    XESS_QUALITY_SETTING_ULTRA_QUALITY_PLUS = 105,
    XESS_QUALITY_SETTING_AA = 106,
};

typedef uint32_t xess_init_flags_t;
enum {
    XESS_INIT_FLAG_NONE = 0,
    XESS_INIT_FLAG_HIGH_RES_MV = 1 << 0,
    XESS_INIT_FLAG_INVERTED_DEPTH = 1 << 1,
    XESS_INIT_FLAG_EXPOSURE_SCALE_TEXTURE = 1 << 2,
    XESS_INIT_FLAG_RESPONSIVE_PIXEL_MASK = 1 << 3,
    XESS_INIT_FLAG_USE_NDC_VELOCITY = 1 << 4,
    XESS_INIT_FLAG_EXTERNAL_DESCRIPTOR_HEAP = 1 << 5,
    XESS_INIT_FLAG_LDR_INPUT_COLOR = 1 << 6,
    XESS_INIT_FLAG_JITTERED_MV = 1 << 7,
    XESS_INIT_FLAG_ENABLE_AUTOEXPOSURE = 1 << 8,
};

typedef struct {
    VkImageView imageView;
    VkImage image;
    VkImageSubresourceRange subresourceRange;
    VkFormat format;
    unsigned int width;
    unsigned int height;
} xess_vk_image_view_info;

typedef struct {
    xess_2d_t outputResolution;
    xess_quality_settings_t qualitySetting;
    uint32_t initFlags;
    uint32_t creationNodeMask;
    uint32_t visibleNodeMask;
    VkDeviceMemory tempBufferHeap;
    uint64_t bufferHeapOffset;
    VkDeviceMemory tempTextureHeap;
    uint64_t textureHeapOffset;
    VkPipelineCache pipelineCache;
} xess_vk_init_params_t;

typedef struct {
    xess_vk_image_view_info colorTexture;
    xess_vk_image_view_info velocityTexture;
    xess_vk_image_view_info depthTexture;
    xess_vk_image_view_info exposureScaleTexture;
    xess_vk_image_view_info responsivePixelMaskTexture;
    xess_vk_image_view_info outputTexture;
    float jitterOffsetX;
    float jitterOffsetY;
    float exposureScale;
    uint32_t resetHistory;
    uint32_t inputWidth;
    uint32_t inputHeight;
    xess_coord_t inputColorBase;
    xess_coord_t inputMotionVectorBase;
    xess_coord_t inputDepthBase;
    xess_coord_t inputResponsiveMaskBase;
    xess_coord_t reserved0;
    xess_coord_t outputColorBase;
} xess_vk_execute_params_t;

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L && (defined(__x86_64__) || defined(_M_X64))
_Static_assert(sizeof(xess_vk_image_view_info) == 48, "xess_vk_image_view_info ABI mismatch");
_Static_assert(sizeof(xess_vk_init_params_t) == 64, "xess_vk_init_params_t ABI mismatch");
_Static_assert(sizeof(xess_vk_execute_params_t) == 360, "xess_vk_execute_params_t ABI mismatch");
#endif

/* ---------- Function pointer types (exact SDK v3.0.2 exports) ---------- */

typedef xess_result_t (*pfn_xessVKCreateContext)(
    VkInstance instance, VkPhysicalDevice physicalDevice, VkDevice device, xess_context_handle_t *phContext);
typedef xess_result_t (*pfn_xessVKInit)(
    xess_context_handle_t hContext, const xess_vk_init_params_t *pInitParams);
typedef xess_result_t (*pfn_xessVKExecute)(
    xess_context_handle_t hContext, VkCommandBuffer commandBuffer, const xess_vk_execute_params_t *pExecParams);
typedef xess_result_t (*pfn_xessDestroyContext)(xess_context_handle_t hContext);
typedef xess_result_t (*pfn_xessGetInputResolution)(
    xess_context_handle_t hContext, const xess_2d_t *pOutputResolution,
    xess_quality_settings_t qualitySettings, xess_2d_t *pInputResolution);

#if defined(_WIN32) || defined(__CYGWIN__)

static const char *xess_result_name(xess_result_t r) {
    switch (r) {
    case XESS_RESULT_SUCCESS: return "success";
    case XESS_RESULT_WARNING_NONEXISTING_FOLDER: return "warning: non-existing folder";
    case XESS_RESULT_WARNING_OLD_DRIVER: return "warning: old driver";
    case XESS_RESULT_ERROR_UNSUPPORTED_DEVICE: return "unsupported device";
    case XESS_RESULT_ERROR_UNSUPPORTED_DRIVER: return "unsupported driver";
    case XESS_RESULT_ERROR_UNINITIALIZED: return "uninitialized";
    case XESS_RESULT_ERROR_INVALID_ARGUMENT: return "invalid argument";
    case XESS_RESULT_ERROR_DEVICE_OUT_OF_MEMORY: return "device out of memory";
    case XESS_RESULT_ERROR_DEVICE: return "device error";
    case XESS_RESULT_ERROR_NOT_IMPLEMENTED: return "not implemented";
    case XESS_RESULT_ERROR_INVALID_CONTEXT: return "invalid context";
    case XESS_RESULT_ERROR_OPERATION_IN_PROGRESS: return "operation in progress";
    case XESS_RESULT_ERROR_UNSUPPORTED: return "unsupported";
    case XESS_RESULT_ERROR_CANT_LOAD_LIBRARY: return "cannot load library";
    case XESS_RESULT_ERROR_WRONG_CALL_ORDER: return "wrong call order";
    case XESS_RESULT_ERROR_UNKNOWN: return "unknown error";
    default: return "unknown result";
    }
}

static struct {
    HMODULE dll;
    bool tried;
    bool ok;
    bool stopped;    // (a failed context or frame: off until the size / quality changes or F1 opens)
    bool ctx_fresh;  // (the first frame after the context was made: its history starts over)
    pfn_xessVKCreateContext create_ctx;
    pfn_xessVKInit init;
    pfn_xessVKExecute execute;
    pfn_xessDestroyContext destroy_ctx;
    pfn_xessGetInputResolution get_input_res;

    // the device XeSS runs on (device.c; kept across vk_xess_destroy)
    VkInstance instance;
    VkPhysicalDevice phys;
    VkDevice dev;
    VkQueue queue;

    xess_context_handle_t ctx;
    uint32_t out_w, out_h;
    xess_quality_settings_t quality;
} X;

static bool xess_load(void) {
    if (X.tried) return X.ok;
    X.tried = true;
    // (next to the executable, as the other run-time libraries: the working folder is whatever the launcher's is)
    char exe[1024], path[1024];
    DWORD n = GetModuleFileNameA(NULL, exe, (DWORD)sizeof exe);
    if (n > 0 && n < sizeof exe) {
        char *slash = strrchr(exe, '\\');
        size_t dir = slash ? (size_t)(slash - exe + 1) : 0;
        if (dir + strlen("libxess.dll") < sizeof path) snprintf(path, sizeof path, "%.*slibxess.dll", (int)dir, exe);
        else snprintf(path, sizeof path, "libxess.dll");
    } else {
        snprintf(path, sizeof path, "libxess.dll");
    }
    X.dll = LoadLibraryA(path);
    if (!X.dll) {
        vk_fsr_log("[xess] %s can't be loaded (error %lu)\n", path, (unsigned long)GetLastError());
        return false;
    }

#define XESS_LOAD(field, type, sym, req)                                                                              \
    X.field = (type)(void *)GetProcAddress(X.dll, sym);                                                              \
    if (req && !X.field) {                                                                                            \
        vk_fsr_log("[xess] %s lacks %s\n", path, sym);                                                               \
        FreeLibrary(X.dll);                                                                                           \
        X.dll = NULL;                                                                                                 \
        return false;                                                                                                 \
    }

    XESS_LOAD(create_ctx, pfn_xessVKCreateContext, "xessVKCreateContext", true)
    XESS_LOAD(init, pfn_xessVKInit, "xessVKInit", true)
    XESS_LOAD(execute, pfn_xessVKExecute, "xessVKExecute", true)
    XESS_LOAD(destroy_ctx, pfn_xessDestroyContext, "xessDestroyContext", true)
    XESS_LOAD(get_input_res, pfn_xessGetInputResolution, "xessGetInputResolution", false)

#undef XESS_LOAD

    X.ok = true;
    return true;
}

static xess_quality_settings_t xess_pick_quality(uint32_t in_w, uint32_t out_w) {
    if (out_w == 0 || in_w >= out_w) return XESS_QUALITY_SETTING_AA;
    float r = (float)out_w / (float)in_w;
    if (r >= 2.5f) return XESS_QUALITY_SETTING_ULTRA_PERFORMANCE;
    if (r >= 1.85f) return XESS_QUALITY_SETTING_PERFORMANCE;
    if (r >= 1.6f) return XESS_QUALITY_SETTING_BALANCED;
    if (r >= 1.4f) return XESS_QUALITY_SETTING_QUALITY;
    if (r >= 1.25f) return XESS_QUALITY_SETTING_ULTRA_QUALITY;
    return XESS_QUALITY_SETTING_ULTRA_QUALITY_PLUS;
}

static xess_vk_image_view_info xess_view_info(
    VkImageView view, VkImage image, VkImageAspectFlags aspect,
    VkFormat format, uint32_t w, uint32_t h) {
    xess_vk_image_view_info info;
    memset(&info, 0, sizeof(info));
    info.imageView = view;
    info.image = image;
    info.subresourceRange.aspectMask = aspect;
    info.subresourceRange.baseMipLevel = 0;
    info.subresourceRange.levelCount = 1;
    info.subresourceRange.baseArrayLayer = 0;
    info.subresourceRange.layerCount = 1;
    info.format = format;
    info.width = w;
    info.height = h;
    return info;
}

// XeSS reads its inputs in SHADER_READ_ONLY_OPTIMAL and writes its output in GENERAL (the backend keeps every image
// in GENERAL), and inserts no barriers of its own: the three inputs go there and back around the execute, ordered
// against everything before and after. The recorder doesn't see this buffer - as with FSR's own vkCmd* calls, the
// caller records sec on the translating thread in its own pool (exec.c fsr2_cmd), so the Vulkan calls go straight in.
static void xess_input_barrier(VkCommandBuffer cb, const VkFsr2Frame *f, VkImageLayout from, VkImageLayout to) {
    VkImageMemoryBarrier b[3];
    const VkImage img[3] = {f->color, f->mv, f->depth};
    const VkImageAspectFlags asp[3] = {VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_ASPECT_DEPTH_BIT};
    memset(b, 0, sizeof b);
    for (int i = 0; i < 3; i++) {
        b[i].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b[i].srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
        b[i].dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        b[i].oldLayout = from;
        b[i].newLayout = to;
        b[i].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b[i].image = img[i];
        b[i].subresourceRange.aspectMask = asp[i];
        b[i].subresourceRange.baseMipLevel = 0;
        b[i].subresourceRange.levelCount = 1;
        b[i].subresourceRange.baseArrayLayer = 0;
        b[i].subresourceRange.layerCount = 1;
    }
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 3, b);
}

// The context and its images, once the GPU finished with them: the queue still running a frame that used the old
// context (a size change, an error, F1 changing the upscaler) must not see them freed underneath it.
static void xess_destroy_context_only(VkDevice dev) {
    if (X.ctx && X.destroy_ctx) {
        if (dev) {
            rec_idle();
            vkDeviceWaitIdle(dev);
        }
        X.destroy_ctx(X.ctx);
    }
    X.ctx = NULL;
    X.ctx_fresh = false;
}

bool vk_xess_available(void) {
    return xess_load();
}

bool vk_xess_stopped(void) {
    return X.stopped;
}

void vk_xess_look_again(void) {
    X.stopped = false;
    if (X.ok) return;
    X.tried = false;
    xess_load();
}

void vk_xess_set_device(VkInstance instance, VkPhysicalDevice phys, VkDevice dev, VkQueue queue) {
    X.instance = instance;
    X.phys = phys;
    X.dev = dev;
    X.queue = queue;
}

bool vk_xess_record(VkCommandBuffer cmd, const VkFsr2Frame *f) {
    if (!cmd || !f || !xess_load()) return false;
    if (!X.instance || !X.phys || !X.dev) return false;

    xess_quality_settings_t q = xess_pick_quality(f->w, f->ow);
    bool resized = X.out_w != f->ow || X.out_h != f->oh || X.quality != q;
    if (resized) {
        X.out_w = f->ow;
        X.out_h = f->oh;
        X.quality = q;
        X.stopped = false;  // (another size or quality: another chance)
    }
    if (X.stopped) return false;

    if (!X.ctx || resized) {
        if (X.ctx) xess_destroy_context_only(X.dev);
        xess_result_t r = X.create_ctx(X.instance, X.phys, X.dev, &X.ctx);
        if (r != XESS_RESULT_SUCCESS || !X.ctx) {
            vk_fsr_log("[xess] xessVKCreateContext failed: %d (%s)\n", r, xess_result_name(r));
            X.ctx = NULL;
            X.stopped = true;
            return false;
        }
        xess_vk_init_params_t init;
        memset(&init, 0, sizeof(init));
        init.outputResolution.x = f->ow;
        init.outputResolution.y = f->oh;
        init.qualitySetting = q;
        // (the game's depth is reversed: 1 near, 0 far; XeSS's default is 0 near)
        init.initFlags = XESS_INIT_FLAG_INVERTED_DEPTH | XESS_INIT_FLAG_ENABLE_AUTOEXPOSURE;
        r = X.init(X.ctx, &init);
        if (r != XESS_RESULT_SUCCESS) {
            vk_fsr_log("[xess] xessVKInit failed: %d (%s)\n", r, xess_result_name(r));
            xess_destroy_context_only(X.dev);
            X.stopped = true;
            return false;
        }
        X.ctx_fresh = true;
        if (X.get_input_res) {
            xess_2d_t in = {0, 0};
            if (X.get_input_res(X.ctx, &init.outputResolution, q, &in) == XESS_RESULT_SUCCESS)
                vk_fsr_log("[xess] %ux%u -> %ux%u, quality %u: XeSS input %ux%u%s\n", f->w, f->h, f->ow, f->oh,
                           (unsigned)q, in.x, in.y,
                           in.x != f->w || in.y != f->h ? " (the frame's render size differs)" : "");
        }
    }

    xess_vk_execute_params_t p;
    memset(&p, 0, sizeof(p));
    p.colorTexture = xess_view_info(
        f->color_view, f->color, VK_IMAGE_ASPECT_COLOR_BIT, f->color_format, f->cw, f->ch);
    p.velocityTexture = xess_view_info(
        f->mv_view, f->mv, VK_IMAGE_ASPECT_COLOR_BIT, VK_FORMAT_R16G16_SFLOAT, f->w, f->h);
    p.depthTexture = xess_view_info(
        f->depth_view, f->depth, VK_IMAGE_ASPECT_DEPTH_BIT, f->depth_format, f->cw, f->ch);
    p.outputTexture = xess_view_info(
        f->out_view, f->out, VK_IMAGE_ASPECT_COLOR_BIT, f->out_format, f->ow, f->oh);
    p.jitterOffsetX = f->jx;
    p.jitterOffsetY = f->jy;
    p.exposureScale = 1.0f;
    p.resetHistory = (f->reset || X.ctx_fresh) ? 1u : 0u;
    p.inputWidth = f->w;
    p.inputHeight = f->h;

    xess_input_barrier(cmd, f, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    xess_result_t r = X.execute(X.ctx, cmd, &p);
    xess_input_barrier(cmd, f, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL);
    if (r != XESS_RESULT_SUCCESS) {
        vk_fsr_log("[xess] xessVKExecute failed: %d (%s)\n", r, xess_result_name(r));
        X.stopped = true;
        return false;
    }
    X.ctx_fresh = false;
    return true;
}

void vk_xess_destroy(VkDevice dev) {
    xess_destroy_context_only(dev);
}

#else

bool vk_xess_available(void) { return false; }
bool vk_xess_stopped(void) { return false; }
void vk_xess_look_again(void) {}
void vk_xess_set_device(VkInstance instance, VkPhysicalDevice phys, VkDevice dev, VkQueue queue) {
    (void)instance; (void)phys; (void)dev; (void)queue;
}
bool vk_xess_record(VkCommandBuffer cmd, const VkFsr2Frame *f) { (void)cmd; (void)f; return false; }
void vk_xess_destroy(VkDevice dev) { (void)dev; }

#endif
