// AMD FSR 3.1's upscaler for exec.c's temporal anti-aliasing (F1 > Rendering > Temporal anti-aliasing > AMD FSR 3.1):
// the same frame as FSR 2's (vk_fsr2.h VkFsr2Frame), through AMD's signed DLLs (third_party/ffx_api/README.ZARecomp.md)
// loaded from next to the exe the first time it is used. Windows only; without the DLLs, or once its context failed,
// vk_fsr3_available is false and exec.c uses FSR 2. The jitter is FSR 2's (the same Halton sequence and phase count).
// The DLL picks the newest upscaler the GPU runs (FSR 4 on the Radeons that have it, FSR 3.1 elsewhere): logged.
#include <float.h>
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

extern "C" void rec_drain(void);  // (record.c)

static void destroy(VkDevice dev) {
    if (!have) return;
    rec_drain();  // (the recorder idle first: it submits on its own thread, and the queue must be still for the wait)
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
    d.motionVectors = res(f->mv, VK_FORMAT_R16G16_SFLOAT, f->w, f->h, rd, FFX_API_RESOURCE_USAGE_RENDERTARGET);
    d.reactive = res(f->reactive, VK_FORMAT_R8_UNORM, f->w, f->h, rd, FFX_API_RESOURCE_USAGE_RENDERTARGET);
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
#else
bool vk_fsr3_available(void) { return false; }
void vk_fsr3_look_again(void) {}
int vk_fsr3_state(unsigned *error, bool *off) { *error = 0, *off = false; return 0; }
void vk_fsr3_destroy(VkDevice) {}
bool vk_fsr3_record(VkPhysicalDevice, VkDevice, VkCommandBuffer, const VkFsr2Frame *) { return false; }
#endif
