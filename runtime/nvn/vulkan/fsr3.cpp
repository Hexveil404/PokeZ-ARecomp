// AMD FSR 3.1's upscaler for exec.c's temporal anti-aliasing (F1 > Rendering > Temporal anti-aliasing > AMD FSR 3.1):
// the same frame as FSR 2's (vk_fsr2.h VkFsr2Frame), through AMD's signed DLLs (third_party/ffx_api/README.ZARecomp.md)
// loaded from next to the exe the first time it is used, on Windows; on Linux AMD's source, built in (the second half).
// Without the DLLs, or once its context failed, vk_fsr3_available is false and exec.c uses FSR 2. The jitter is FSR 2's
// (the same Halton sequence and phase count).
// The DLL picks the newest upscaler the GPU runs (FSR 4 on the Radeons that have it, FSR 3.1 elsewhere): logged.
#include <float.h>
#include <string.h>
#include <map>
#include "vk_fsr2.h"
#ifdef _WIN32
#include <windows.h>
#include "../../dll_check.h"
#include "../../../third_party/ffx_api/ffx_api.h"
#include "../../../third_party/ffx_api/ffx_api_vk.h"
#include "../../../third_party/ffx_api/ffx_upscale.h"

#define LOG vk_fsr_log

static PfnFfxCreateContext p_create;
static PfnFfxDestroyContext p_destroy;
static PfnFfxQuery p_query;
static PfnFfxDispatch p_dispatch;
static int loaded;  // (0 not tried, 1 loaded, -1 didn't load: tried again when F1 opens or the settings change)
static unsigned refused;  // (the context's error)
static unsigned load_error;  // (Windows', when the files looked fine but the loader didn't load)
static bool stopped;      // (off after failed frames)
static volatile LONG look_again;
static ffxContext ctx;
static bool have, failed;  // (failed: its context couldn't be made - FSR 2 for the rest of the session)
static uint32_t cur_ow, cur_oh;

static bool load(void) {
    if (loaded) return loaded > 0;
    loaded = -1, load_error = 0;
    // (both looked at before the loader is loaded: it loads the upscaler itself, at its context, and says nothing about
    // the file - and once loaded it can't be asked to look again)
    static const char *const files[] = {"amd_fidelityfx_loader_vk.dll", "amd_fidelityfx_upscaler_vk.dll"};
    for (const char *f : files) {
        unsigned err = dll_check(f);
        static std::map<const char *, unsigned> said;  // (once: F1 asks for another try each time it opens)
        if (err && said[f] == err) return false;
        said[f] = err;
        if (err == DLL_MISSING) LOG("[fsr3] %s is missing from %s: FSR 2 instead\n", f, dll_folder());
        else if (err) LOG("[fsr3] %s in %s can't be loaded (error %u): FSR 2 instead\n", f, dll_folder(), err);
        if (err) return false;
    }
    HMODULE m = LoadLibraryW(L"amd_fidelityfx_loader_vk.dll");
    if (!m) {
        load_error = GetLastError();
        LOG("[fsr3] amd_fidelityfx_loader_vk.dll can't be loaded (error %u): FSR 2 instead\n", load_error);
        return false;
    }
    p_create = (PfnFfxCreateContext)(void *)GetProcAddress(m, "ffxCreateContext");
    p_destroy = (PfnFfxDestroyContext)(void *)GetProcAddress(m, "ffxDestroyContext");
    p_query = (PfnFfxQuery)(void *)GetProcAddress(m, "ffxQuery");
    p_dispatch = (PfnFfxDispatch)(void *)GetProcAddress(m, "ffxDispatch");
    if (!p_create || !p_destroy || !p_query || !p_dispatch) { load_error = ERROR_PROC_NOT_FOUND; LOG("[fsr3] the loader DLL lacks its functions (too old?): FSR 2 instead\n"); return false; }
    loaded = 1;
    return true;
}

static void message(uint32_t type, const wchar_t *m) { vk_fsr_message("fsr3", type == FFX_API_MESSAGE_TYPE_ERROR, m); }

static int bad;  // (failed dispatches in a row)
extern "C" unsigned vk_taa_settings_key(void);  // (exec.c)
extern "C" bool vk_upscale_fail_test(void);
bool vk_fsr3_available(void) {
    static unsigned key;
    bool look = InterlockedExchange(&look_again, 0) != 0;
    if (key != vk_taa_settings_key())  // (another size: another chance)
        key = vk_taa_settings_key(), failed = false, bad = 0, refused = 0, stopped = false, look = true;
    if (look && loaded < 0) loaded = 0;
    return !failed && load();
}
void vk_fsr3_look_again(void) { InterlockedExchange(&look_again, 1); }
int vk_fsr3_state(unsigned *error, bool *off) {
    *error = loaded < 0 ? load_error : refused, *off = stopped;
    return loaded;
}

extern "C" void rec_idle(void);  // (record.c)

static void destroy(VkDevice dev) {
    if (!have) return;
    rec_idle();  // (the recorder idle first: it submits on its own thread, and the queue must be still for the wait)
    vkDeviceWaitIdle(dev);
    p_destroy(&ctx, NULL);
    have = false;
}

// (the images stay in VK_IMAGE_LAYOUT_GENERAL: GENERIC_READ / UNORDERED_ACCESS are the states the SDK's Vulkan backend
// maps to it, and it puts every resource back in the state it was given)
static FfxApiResource res(VkImage img, VkFormat fmt, uint32_t w, uint32_t h, uint32_t state, uint32_t usage) {
    FfxApiResourceDescription d = {};
    d.type = FFX_API_RESOURCE_TYPE_TEXTURE2D;
    d.format = ffxApiGetSurfaceFormatVK(fmt);
    d.width = w, d.height = h, d.depth = 1, d.mipCount = 1;
    d.usage = usage | (ffxApiIsDepthFormat(fmt) ? FFX_API_RESOURCE_USAGE_DEPTHTARGET : 0);
    return ffxApiGetResourceVK((void *)img, d, state);
}

void vk_fsr3_destroy(VkDevice dev) { destroy(dev); }

bool vk_fsr3_record(VkPhysicalDevice phys, VkDevice dev, VkCommandBuffer cmd, const VkFsr2Frame *f) {
    if (!vk_fsr3_available()) return false;
    if (!have || f->ow != cur_ow || f->oh != cur_oh) {
        destroy(dev);
        cur_ow = f->ow, cur_oh = f->oh;
        failed = true;
        ffxCreateBackendVKDesc be = {};
        be.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK;
        be.deviceContext = {dev, phys, vkGetDeviceProcAddr};
        ffxCreateContextDescUpscale d = {};
        d.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
        d.header.pNext = &be.header;
        d.flags = FFX_UPSCALE_ENABLE_DEPTH_INVERTED | FFX_UPSCALE_ENABLE_DEPTH_INFINITE | FFX_UPSCALE_ENABLE_DYNAMIC_RESOLUTION;
        d.maxRenderSize = {f->ow, f->oh};
        d.maxUpscaleSize = {f->ow, f->oh};
        d.fpMessage = message;
        ffxReturnCode_t e = p_create(&ctx, &d.header, NULL);
        if (e != FFX_API_RETURN_OK) { refused = e; LOG("[fsr3] context failed: %u\n", e); return false; }
        have = true, failed = false;
        ffxQueryGetProviderVersion v = {};
        v.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
        p_query(&ctx, &v.header);
        LOG("[fsr3] context %ux%u: %s\n", f->ow, f->oh, v.versionName ? v.versionName : "?");
    }
    ffxDispatchDescUpscale d = {};
    d.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
    d.commandList = (void *)cmd;
    const uint32_t rd = FFX_API_RESOURCE_STATE_GENERIC_READ;
    d.color = res(f->color, f->color_format, f->cw, f->ch, rd, FFX_API_RESOURCE_USAGE_RENDERTARGET);
    d.depth = res(f->depth, f->depth_format, f->cw, f->ch, rd, 0);
    d.motionVectors = res(f->mv, VK_FORMAT_R16G16_SFLOAT, f->iw, f->ih, rd, FFX_API_RESOURCE_USAGE_RENDERTARGET);
    d.reactive = res(f->reactive, VK_FORMAT_R8_UNORM, f->iw, f->ih, rd, FFX_API_RESOURCE_USAGE_RENDERTARGET);
    d.output = res(f->out, f->out_format, f->ow, f->oh, FFX_API_RESOURCE_STATE_UNORDERED_ACCESS, FFX_API_RESOURCE_USAGE_UAV);
    d.jitterOffset = {f->jx, f->jy};
    d.motionVectorScale = {1, 1};  // (pixels)
    d.renderSize = {f->w, f->h};
    d.upscaleSize = {f->ow, f->oh};
    d.enableSharpening = f->sharpness > 0;
    d.sharpness = f->sharpness;
    d.frameTimeDelta = f->dt_ms;
    d.preExposure = 1;
    d.reset = f->reset;
    d.cameraNear = f->near_z;
    d.cameraFar = FLT_MAX;
    d.cameraFovAngleVertical = f->fov_y;
    d.viewSpaceToMetersFactor = 1;
    ffxReturnCode_t e = vk_upscale_fail_test() ? (ffxReturnCode_t)FFX_API_RETURN_ERROR : p_dispatch(&ctx, &d.header);
    if (e != FFX_API_RETURN_OK) {
        static int n;
        if (n++ < 10) LOG("[fsr3] dispatch failed: %u\n", e);
        // (the caller drops the context: the next frame makes a new one. Three in a row: off)
        if (++bad >= 3) failed = true, stopped = true, LOG("[fsr3] off after %d failed frames\n", bad);
        return false;
    }
    bad = 0;
    return true;
}
#elif defined(__linux__)
// On Linux FSR 3.1.4's own source, built in (third_party/fsr3: FidelityFX SDK v1.1.4, the last with GLSL shaders and
// AMD's Vulkan backend; its shaders: fsr3_shaders.cpp). No file to add, no DLL.
#include <stdlib.h>
#include "../../../third_party/fsr3/FidelityFX/host/ffx_fsr3upscaler.h"
#include "../../../third_party/fsr3/FidelityFX/host/backends/vk/ffx_vk.h"

#define LOG vk_fsr_log

extern "C" void rec_drain(void);                   // (record.c)
extern "C" unsigned vk_taa_settings_key(void);     // (exec.c)
extern "C" bool vk_upscale_fail_test(void);

static FfxFsr3UpscalerContext ctx;
static FfxInterface be;
static void *scratch;
static bool have, have_ctx, have_shared;
static bool failed;  // (no context could be made, or errors in a row: FSR 2 until the settings change)
static int bad;      // (failed dispatches in a row)
static unsigned refused;
static uint32_t cur_ow, cur_oh;
// The three images FSR 3.1 leaves to its caller (frame generation reads them too): made by the same backend, under an
// effect context of their own, as AMD's ffx_fsr3.cpp does.
static FfxUInt32 shared_id;
static FfxResourceInternal shared[3];

static void message(FfxMsgType type, const wchar_t *m) { vk_fsr_message("fsr3", type == FFX_MESSAGE_TYPE_ERROR, m); }

bool vk_fsr3_available(void) {
    static unsigned key;
    if (key != vk_taa_settings_key()) key = vk_taa_settings_key(), failed = false, bad = 0, refused = 0;  // (another choice: another chance)
    return !failed;
}
void vk_fsr3_look_again(void) {}
int vk_fsr3_state(unsigned *error, bool *off) { *error = refused, *off = failed && bad >= 3; return 1; }

void vk_fsr3_destroy(VkDevice dev) {
    if (!have) return;
    rec_drain();  // (the recorder idle first: it submits on its own thread, and the queue must be still for the wait)
    vkDeviceWaitIdle(dev);
    if (have_ctx) ffxFsr3UpscalerContextDestroy(&ctx);
    if (have_shared) {
        for (FfxResourceInternal &r : shared)
            if (r.internalIndex) be.fpDestroyResource(&be, r, shared_id);
        be.fpDestroyBackendContext(&be, shared_id);
    }
    memset(shared, 0, sizeof shared);
    have = have_ctx = have_shared = false;
}

// (the backend asks for vkGetBufferMemoryRequirements2KHR and calls what it gets: null unless that extension is enabled,
// though the function is in Vulkan 1.1 itself. The KHR names are looked up without their suffix too.)
// The labels it puts on its passes become rows of the GPU profile (LARECOMP_GPUPROF_AT).
extern "C" void vk_gpuprof_mark_direct(VkCommandBuffer cb, const char *what);  // (exec.c)
static void VKAPI_CALL label_begin(VkCommandBuffer cb, const VkDebugUtilsLabelEXT *l) { vk_gpuprof_mark_direct(cb, l->pLabelName); }
static void VKAPI_CALL label_end(VkCommandBuffer) {}
static PFN_vkVoidFunction VKAPI_CALL proc(VkDevice dev, const char *name) {
    if (!strcmp(name, "vkCmdBeginDebugUtilsLabelEXT")) return (PFN_vkVoidFunction)label_begin;
    if (!strcmp(name, "vkCmdEndDebugUtilsLabelEXT")) return (PFN_vkVoidFunction)label_end;
    PFN_vkVoidFunction p = vkGetDeviceProcAddr(dev, name);
    size_t n = strlen(name);
    char core[96];
    if (!p && n > 3 && n < sizeof core && !strcmp(name + n - 3, "KHR")) {
        memcpy(core, name, n - 3), core[n - 3] = 0;
        p = vkGetDeviceProcAddr(dev, core);
    }
    return p;
}

static bool make(VkPhysicalDevice phys, VkDevice dev, uint32_t ow, uint32_t oh) {
    size_t sz = ffxGetScratchMemorySizeVK(phys, 2);  // (the upscaler's context and the shared images')
    free(scratch);
    sz = (sz + 63) & ~(size_t)63;
    scratch = aligned_alloc(64, sz);
    if (scratch) memset(scratch, 0, sz);
    VkDeviceContext dc = {dev, phys, proc};
    be = {};
    FfxErrorCode e = scratch ? ffxGetInterfaceVK(&be, ffxGetDeviceVK(&dc), scratch, sz, 2) : FFX_ERROR_OUT_OF_MEMORY;
    if (e != FFX_OK) { refused = (unsigned)e; LOG("[fsr3] no backend interface: %#x\n", refused); return false; }
    have = true;
    FfxFsr3UpscalerContextDescription d = {};
    // (as fsr4.cpp: the motion vectors are unjittered already, and a render size up to ow x oh needs no new context)
    d.flags = FFX_FSR3UPSCALER_ENABLE_DEPTH_INVERTED | FFX_FSR3UPSCALER_ENABLE_DEPTH_INFINITE | FFX_FSR3UPSCALER_ENABLE_DYNAMIC_RESOLUTION;
    d.maxRenderSize = {ow, oh};
    d.maxUpscaleSize = {ow, oh};
    d.fpMessage = message;
    d.backendInterface = be;
    e = ffxFsr3UpscalerContextCreate(&ctx, &d);
    if (e != FFX_OK) { refused = (unsigned)e; LOG("[fsr3] context %ux%u failed: %#x\n", ow, oh, refused); return false; }
    have_ctx = true;
    FfxFsr3UpscalerSharedResourceDescriptions sd = {};
    e = ffxFsr3UpscalerGetSharedResourceDescriptions(&ctx, &sd);
    if (e == FFX_OK) e = be.fpCreateBackendContext(&be, FFX_EFFECT_FSR3UPSCALER, NULL, &shared_id);
    if (e == FFX_OK) {
        have_shared = true;
        const FfxCreateResourceDescription *ds[3] = {&sd.dilatedDepth, &sd.dilatedMotionVectors, &sd.reconstructedPrevNearestDepth};
        for (int i = 0; i < 3 && e == FFX_OK; i++) e = be.fpCreateResource(&be, ds[i], shared_id, &shared[i]);
    }
    if (e != FFX_OK) { refused = (unsigned)e; LOG("[fsr3] shared images failed: %#x\n", refused); return false; }
    LOG("[fsr3] context %ux%u: FSR %d.%d.%d, built in\n", ow, oh, FFX_FSR3UPSCALER_VERSION_MAJOR, FFX_FSR3UPSCALER_VERSION_MINOR,
        FFX_FSR3UPSCALER_VERSION_PATCH);
    return true;
}

// (images stay in VK_IMAGE_LAYOUT_GENERAL: GENERIC_READ / UNORDERED_ACCESS are the states the backend maps to it, and it
// puts them back in the state it was given)
static FfxResource res(VkImage img, VkFormat fmt, uint32_t w, uint32_t h, const wchar_t *name, bool out = false) {
    VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = fmt, .extent = {w, h, 1},
                            .mipLevels = 1, .arrayLayers = 1, .usage = out ? VK_IMAGE_USAGE_STORAGE_BIT : VK_IMAGE_USAGE_SAMPLED_BIT};
    return ffxGetResourceVK((void *)img, ffxGetImageResourceDescriptionVK(img, ci), name,
                            out ? FFX_RESOURCE_STATE_UNORDERED_ACCESS : FFX_RESOURCE_STATE_GENERIC_READ);
}

bool vk_fsr3_record(VkPhysicalDevice phys, VkDevice dev, VkCommandBuffer cmd, const VkFsr2Frame *f) {
    if (!vk_fsr3_available()) return false;
    if (!have || f->ow != cur_ow || f->oh != cur_oh) {
        vk_fsr3_destroy(dev);
        cur_ow = f->ow, cur_oh = f->oh;
        if (!make(phys, dev, f->ow, f->oh)) { vk_fsr3_destroy(dev); failed = true; return false; }
    }
    FfxFsr3UpscalerDispatchDescription d = {};
    d.commandList = ffxGetCommandListVK(cmd);
    d.color = res(f->color, f->color_format, f->cw, f->ch, L"FSR3_InputColor");
    d.depth = res(f->depth, f->depth_format, f->cw, f->ch, L"FSR3_InputDepth");
    d.motionVectors = res(f->mv, VK_FORMAT_R16G16_SFLOAT, f->iw, f->ih, L"FSR3_InputMotionVectors");
    d.reactive = res(f->reactive, VK_FORMAT_R8_UNORM, f->iw, f->ih, L"FSR3_InputReactiveMap");
    d.output = res(f->out, f->out_format, f->ow, f->oh, L"FSR3_Output", true);
    d.dilatedDepth = be.fpGetResource(&be, shared[0]);
    d.dilatedMotionVectors = be.fpGetResource(&be, shared[1]);
    d.reconstructedPrevNearestDepth = be.fpGetResource(&be, shared[2]);
    d.jitterOffset = {f->jx, f->jy};
    d.motionVectorScale = {1, 1};  // (pixels: divided by the render size there)
    d.renderSize = {f->w, f->h};
    d.upscaleSize = {f->ow, f->oh};
    d.enableSharpening = f->sharpness > 0;
    d.sharpness = f->sharpness;
    d.frameTimeDelta = f->dt_ms;
    d.preExposure = 1;
    d.reset = f->reset;
    d.cameraNear = f->near_z;
    d.cameraFar = FLT_MAX;
    d.cameraFovAngleVertical = f->fov_y;
    d.viewSpaceToMetersFactor = 1;
    FfxErrorCode e = vk_upscale_fail_test() ? FFX_ERROR_BACKEND_API_ERROR : ffxFsr3UpscalerContextDispatch(&ctx, &d);
    if (e != FFX_OK) {
        static int n;
        if (n++ < 10) LOG("[fsr3] dispatch failed: %#x\n", (unsigned)e);
        // (the caller drops the context: the next frame makes a new one. Three in a row: off)
        if (++bad >= 3) failed = true, LOG("[fsr3] off after %d failed frames: FSR 2 instead\n", bad);
        return false;
    }
    bad = 0;
    return true;
}
#else  // (macOS: no FSR 3.1)
bool vk_fsr3_available(void) { return false; }
void vk_fsr3_look_again(void) {}
int vk_fsr3_state(unsigned *error, bool *off) { *error = 0, *off = false; return 0; }
void vk_fsr3_destroy(VkDevice) {}
bool vk_fsr3_record(VkPhysicalDevice, VkDevice, VkCommandBuffer, const VkFsr2Frame *) { return false; }
#endif
