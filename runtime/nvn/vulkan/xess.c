/*
 * Intel XeSS-SR (Xe Super Sampling) dynamic-loader for the Vulkan backend.
 * Loads libxess.dll on Windows via LoadLibraryA/GetProcAddress.
 * ABI matches Intel XeSS SDK v3.0.2 (inc/xess/xess.h + inc/xess/xess_vk.h).
 * On non-Windows all functions are safe no-ops.
 */

#include "vk_xess.h"
#include "vk_fsr2.h"

#include <stddef.h>
#include <string.h>

#if defined(_WIN32) || defined(__CYGWIN__)
#include <windows.h>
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
typedef xess_result_t (*pfn_xessVKGetRequiredInstanceExtensions)(
    uint32_t *instanceExtensionsCount, const char *const **instanceExtensions, uint32_t *minVkApiVersion);
typedef xess_result_t (*pfn_xessVKGetRequiredDeviceExtensions)(
    VkInstance instance, VkPhysicalDevice physicalDevice,
    uint32_t *deviceExtensionsCount, const char *const **deviceExtensions);
typedef xess_result_t (*pfn_xessVKGetRequiredDeviceFeatures)(
    VkInstance instance, VkPhysicalDevice physicalDevice, void **features);
typedef xess_result_t (*pfn_xessGetInputResolution)(
    xess_context_handle_t hContext, const xess_2d_t *pOutputResolution,
    xess_quality_settings_t qualitySettings, xess_2d_t *pInputResolution);

#if defined(_WIN32) || defined(__CYGWIN__)

static struct {
    HMODULE dll;
    bool tried;
    bool ok;
    pfn_xessVKCreateContext create_ctx;
    pfn_xessVKInit init;
    pfn_xessVKExecute execute;
    pfn_xessDestroyContext destroy_ctx;
    pfn_xessVKGetRequiredInstanceExtensions req_inst_ext;
    pfn_xessVKGetRequiredDeviceExtensions req_dev_ext;
    pfn_xessVKGetRequiredDeviceFeatures req_dev_feat;
    pfn_xessGetInputResolution get_input_res;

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
    X.dll = LoadLibraryA("libxess.dll");
    if (!X.dll) return false;

#define LOAD_REQ(field, sym) \
    X.field = (typeof(X.field))GetProcAddress(X.dll, sym); \
    if (!X.field) { FreeLibrary(X.dll); X.dll = NULL; return false; }

#define LOAD_OPT(field, sym) \
    X.field = (typeof(X.field))GetProcAddress(X.dll, sym);

    LOAD_REQ(create_ctx, "xessVKCreateContext")
    LOAD_REQ(init, "xessVKInit")
    LOAD_REQ(execute, "xessVKExecute")
    LOAD_REQ(destroy_ctx, "xessDestroyContext")
    LOAD_OPT(req_inst_ext, "xessVKGetRequiredInstanceExtensions")
    LOAD_OPT(req_dev_ext, "xessVKGetRequiredDeviceExtensions")
    LOAD_OPT(req_dev_feat, "xessVKGetRequiredDeviceFeatures")
    LOAD_OPT(get_input_res, "xessGetInputResolution")

#undef LOAD_REQ
#undef LOAD_OPT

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

static void xess_destroy_context_only(void) {
    if (X.ctx && X.destroy_ctx) {
        X.destroy_ctx(X.ctx);
    }
    X.ctx = NULL;
    X.out_w = 0;
    X.out_h = 0;
    X.quality = 0;
}

bool vk_xess_available(void) {
    return xess_load();
}

void vk_xess_look_again(void) {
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

int vk_xess_record(VkCommandBuffer cmd, const VkFsr2Frame *f) {
    if (!cmd || !f || !xess_load()) return -1;
    if (!X.instance || !X.phys || !X.dev) return -1;

    xess_quality_settings_t q = xess_pick_quality(f->w, f->ow);
    if (!X.ctx || X.out_w != f->ow || X.out_h != f->oh || X.quality != q) {
        xess_destroy_context_only();
        xess_result_t r = X.create_ctx(X.instance, X.phys, X.dev, &X.ctx);
        if (r != XESS_RESULT_SUCCESS || !X.ctx) {
            vk_fsr_log("[xess] xessVKCreateContext failed: %d", r);
            X.ctx = NULL;
            return -1;
        }
        xess_vk_init_params_t init;
        memset(&init, 0, sizeof(init));
        init.outputResolution.x = f->ow;
        init.outputResolution.y = f->oh;
        init.qualitySetting = q;
        init.initFlags = XESS_INIT_FLAG_ENABLE_AUTOEXPOSURE;
        r = X.init(X.ctx, &init);
        if (r != XESS_RESULT_SUCCESS) {
            vk_fsr_log("[xess] xessVKInit failed: %d", r);
            xess_destroy_context_only();
            return -1;
        }
        X.out_w = f->ow;
        X.out_h = f->oh;
        X.quality = q;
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
    p.resetHistory = f->reset ? 1u : 0u;
    p.inputWidth = f->w;
    p.inputHeight = f->h;

    xess_result_t r = X.execute(X.ctx, cmd, &p);
    if (r != XESS_RESULT_SUCCESS) {
        vk_fsr_log("[xess] xessVKExecute failed: %d", r);
        return -1;
    }
    return 1;
}

void vk_xess_destroy(void) {
    xess_destroy_context_only();
    if (X.dll) {
        FreeLibrary(X.dll);
        X.dll = NULL;
    }
    X.tried = false;
    X.ok = false;
    memset(&X, 0, sizeof(X));
}

#else

bool vk_xess_available(void) { return false; }
void vk_xess_look_again(void) {}
void vk_xess_set_device(VkInstance instance, VkPhysicalDevice phys, VkDevice dev, VkQueue queue) {
    (void)instance; (void)phys; (void)dev; (void)queue;
}
int vk_xess_record(VkCommandBuffer cmd, const VkFsr2Frame *f) { (void)cmd; (void)f; return -1; }
void vk_xess_destroy(void) {}

#endif
