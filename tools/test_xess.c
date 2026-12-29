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
    // Intel's numbers of the modes, by how much smaller each draws (its guide's table)
    static const int number[][3] = {{100, 10, 106}, {77, 13, 105}, {67, 15, 104}, {59, 17, 103}, {50, 20, 102}, {43, 23, 101}, {33, 30, 100}};
    for (int i = 0; i < XESS_MODES; i++) {
        const int m = xess_mode_of(number[i][0]);
        CHECK(xess_modes[m].tenths == number[i][1] && xess_modes[m].q == number[i][2], "%d%%: %d tenths, number %d", number[i][0], xess_modes[m].tenths, xess_modes[m].q);
    }
    // another size than the chosen mode's: one that takes it, the chosen one where it can
    CHECK(xess_mode(50, 1920, 1080, 1920, 1080) == xess_mode_of(50), "a whole frame while upscaling keeps the mode");
    // Dynamic resolution: its mode takes the lowest size, and never keeps the picture above the chosen mode's own
    static const int chosen[] = {77, 67, 59, 50, 43, 33}, lines[] = {540, 720, 800, 1080, 1440, 1620, 2160};
    for (int c = 0; c < 6; c++)
        for (int l = 0; l < 7; l++)
            for (int low = 0; low <= 100; low = low ? low == 33 ? 35 : low + 5 : 33) {
                const uint32_t H = (uint32_t)lines[l], W = (H * 16 + 8) / 9;
                // (output_scale.c output_scale_lowest: 0 is Auto, half, but at least 540 lines)
                const double lowest = low == 33 ? 1.0 / 3 : low ? low / 100.0 : fmin(1, fmax(.5, 540.0 / H));
                const double top = xess_share(chosen[c], W, H, 0), end = fmin(top, lowest);
                const int pct = xess_dynamic_pct(chosen[c], top, lowest), m = xess_mode_of(pct);
                // (as exec.c taa_share_wanted has it: never under what the mode takes. That may be a line more than asked for)
                const double least = fmax(end, xess_share(pct, W, H, 0));
                CHECK(least <= end + 1.0 / H, "mode %d%%, lowest %.3f of %u lines: %.3f drawn, not %.3f", chosen[c], lowest, H, least, end);
                CHECK(xess_takes(m, (uint32_t)lround(W * least), (uint32_t)lround(H * least), W, H), "mode %d%%, lowest %.3f of %u lines: %.3f isn't taken", chosen[c], lowest, H, least);
                CHECK(lowest < top || pct == chosen[c], "no room, but another mode");
            }
    // F1 on the start screen: the size isn't known, or known before the game has started
    for (int c = 0; c < 6; c++) {
        CHECK(xess_share_pct(chosen[c], 0, 0) == chosen[c], "%d%% without a size: %d", chosen[c], xess_share_pct(chosen[c], 0, 0));
        const int k = xess_share_pct(chosen[c], 3840, 2160);
        CHECK(abs(k - chosen[c]) <= 1, "%d%% of 4K: %d", chosen[c], k);
    }
    CHECK(xess_share_pct(100, 0, 0) == 100 && xess_share_pct(100, 1920, 1080) == 100, "Native Anti-Aliasing");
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
// Windows as xess.c sees it: Microsoft's runtime in a version of our choice, Intel's file, Direct3D 12 (further down)
#define COBJMACROS
#include <windows.h>
static HMODULE WINAPI t_load(LPCWSTR name, HANDLE file, DWORD flags);
static FARPROC WINAPI t_proc(HMODULE m, LPCSTR name);
static HRSRC WINAPI t_find(HMODULE m, LPCWSTR name, LPCWSTR type);
static HGLOBAL WINAPI t_resource(HMODULE m, HRSRC r);
static LPVOID WINAPI t_lock(HGLOBAL g);
static DWORD WINAPI t_size(HMODULE m, HRSRC r);
static BOOL WINAPI t_free(HMODULE m);
#define LoadLibraryExW t_load
#define GetProcAddress t_proc
#define FindResourceW t_find
#define LoadResource t_resource
#define LockResource t_lock
#define SizeofResource t_size
#define FreeLibrary t_free
#include "../runtime/nvn/vulkan/xess.c"

// ---- what xess.c needs of the program
VkG g_vk;
Settings g_settings = {.taa = TAA_XESS, .xess_render = 59};
static unsigned key = 1, file_error;
static bool gpu_lacks, no_exts, fail_test, stencil = true, cut;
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
    *n = !no_exts;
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
    // (an image with a stencil changes its layout as a whole: both aspects named)
    CHECK(im[0].subresourceRange.aspectMask == VK_IMAGE_ASPECT_COLOR_BIT && im[1].subresourceRange.aspectMask == VK_IMAGE_ASPECT_COLOR_BIT &&
          im[2].subresourceRange.aspectMask == (VkImageAspectFlags)(stencil ? VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_DEPTH_BIT),
          "aspects %x %x %x", im[0].subresourceRange.aspectMask, im[1].subresourceRange.aspectMask, im[2].subresourceRange.aspectMask);
}

// ---- Intel's library as it behaves: what it says of a wrong order, and that a context broken by an error mustn't be used
static struct { int contexts, builds, inits, frames, destroys, polls, status, init_result, frame_result, broken; uint32_t flags; VkPipelineCache cache; XInit in; XExec e; } lib;
static const char *const lib_ext[] = {VK_EXT_MUTABLE_DESCRIPTOR_TYPE_EXTENSION_NAME};
static XResult l_version(XVer *v) { *v = (XVer){2, 0, 2, 0}; return 0; }
static XResult l_inst(uint32_t *n, const char *const **e, uint32_t *api) { *n = 0, *e = NULL, *api = VK_API_VERSION_1_1; return 0; }
static XResult l_exts(VkInstance i, VkPhysicalDevice p, uint32_t *n, const char *const **e) { (void)i, (void)p; *n = 1, *e = lib_ext; return 0; }
static VkPhysicalDeviceMutableDescriptorTypeFeaturesEXT want_m = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MUTABLE_DESCRIPTOR_TYPE_FEATURES_EXT, .mutableDescriptorType = 1};
static VkPhysicalDeviceShaderFloat16Int8Features want_i8 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES, .pNext = &want_m, .shaderInt8 = 1};
static VkPhysicalDeviceFeatures2 want_f2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &want_i8, .features.shaderStorageImageWriteWithoutFormat = 1};
// (a newer library's features, of a kind xess.c doesn't know. Its head ends where the memory does: reading on crashes)
enum { ODD = 1000999000 };
static VkBaseOutStructure *odd;
static void ask_odd(bool on) {
    if (!odd) {
        SYSTEM_INFO si;
        DWORD was;
        GetSystemInfo(&si);
        char *m = VirtualAlloc(NULL, 2 * (size_t)si.dwPageSize, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (!m || !VirtualProtect(m + si.dwPageSize, si.dwPageSize, PAGE_NOACCESS, &was)) { printf("no memory\n"); exit(1); }
        odd = (VkBaseOutStructure *)(m + si.dwPageSize) - 1;
        *odd = (VkBaseOutStructure){(VkStructureType)ODD, (void *)&want_i8};
    }
    want_f2.pNext = on ? (void *)odd : &want_i8;
}
static XResult l_feats(VkInstance i, VkPhysicalDevice p, void **f) {
    (void)i, (void)p;
    *f = &want_f2;
    return 0;
}
static XResult l_create(VkInstance i, VkPhysicalDevice p, VkDevice d, XContext **c) { (void)i, (void)p, (void)d; lib.contexts++, lib.builds = lib.inits = lib.broken = 0; *c = (XContext *)&lib; return 0; }
static XResult l_build(XContext *c, VkPipelineCache h, bool wait, uint32_t flags) {
    CHECK(c && !wait && !lib.inits && !lib.broken, "a build after an init, or one that blocks");
    CHECK(flags == (1 << 1 | 1 << 6), "flags %x: not depth reversed and colour of 8 bits", flags);  // (Intel's INVERTED_DEPTH, LDR_INPUT_COLOR)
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
    const X2 b = e->color_base;
    CHECK(e->mv_base.x == b.x && e->mv_base.y == b.y && e->depth_base.x == b.x && e->depth_base.y == b.y, "colour from %u %u, motion from %u %u, depth from %u %u", b.x, b.y,
          e->mv_base.x, e->mv_base.y, e->depth_base.x, e->depth_base.y);
    CHECK(e->exposure == 1, "exposure %f", e->exposure);
    CHECK(e->depth.range.aspectMask == VK_IMAGE_ASPECT_DEPTH_BIT && e->color.range.aspectMask == VK_IMAGE_ASPECT_COLOR_BIT, "views of aspects %x, %x", e->depth.range.aspectMask, e->color.range.aspectMask);
    for (int i = 0; i < 3; i++) CHECK(layouts[i] == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, "image %d in layout %d", i, layouts[i]);
    lib.frames++, lib.e = *e;
    return lib.frame_result;
}
static XResult l_props(XContext *c, const X2 *o, XProps *p) { (void)c, (void)o, (void)p; return 0; }
static XResult l_sizes(XContext *c, const X2 *o, int q, X2 *best, X2 *least, X2 *most) {
    (void)c;
    for (int i = 0; i < XESS_MODES; i++) if (xess_modes[i].q == q) *best = *least = (X2){xess_least(i, o->x), xess_least(i, o->y)};
    *most = *o;
    return 0;
}
static XResult l_log(XContext *c, int l, XLog f) { (void)c, (void)l, (void)f; return 0; }
static XResult l_driver(XContext *c) { (void)c; return 0; }
static XResult l_destroy(XContext *c) { CHECK(c && !lib.broken && idles && waits, "let go in use, or a broken one: the library crashes in it"); idles = waits = 0, lib.destroys++; return 0; }

// ---- Windows' files: msvcp140.dll with its version, libxess.dll, d3d12.dll
static unsigned runtime = 14u << 16 | 39;  // (0: not there)
static DWORD load_error;
static const char *lacks_function;
static HRESULT d3d12_put, d3d12_get;
static int loads, objects;
static char f_runtime, f_xess, f_d3d12, f_trust, f_crypt;  // (the handles)
// libxess.dll's Authenticode signature (xess.c intel_signed): Windows' answer, and the signer's name
static LONG sig_result;
static const wchar_t *sig_signer = L"Intel Corporation";
static int sig_checks;
static struct { char head[40]; VS_FIXEDFILEINFO info; } version = {.info.dwSignature = 0xFEEF04BD};
static HMODULE WINAPI t_load(LPCWSTR name, HANDLE file, DWORD flags) {
    (void)file;
    if (wcsstr(name, L"msvcp140.dll")) {
        CHECK(flags == LOAD_LIBRARY_AS_DATAFILE, "the runtime's code would run");
        return runtime ? (HMODULE)&f_runtime : NULL;
    }
    if (wcsstr(name, L"d3d12.dll")) return (HMODULE)&f_d3d12;
    if (wcsstr(name, L"wintrust.dll") || wcsstr(name, L"crypt32.dll")) {
        CHECK(flags == LOAD_LIBRARY_SEARCH_SYSTEM32, "Windows' own file from elsewhere than System32");
        return wcsstr(name, L"wintrust.dll") ? (HMODULE)&f_trust : (HMODULE)&f_crypt;
    }
    CHECK(wcsstr(name, L"libxess.dll") && runtime >= (14u << 16 | 40), "a file loaded that would crash");
    loads++;
    if (load_error) { SetLastError(load_error); return NULL; }
    return (HMODULE)&f_xess;
}
static HRSRC WINAPI t_find(HMODULE m, LPCWSTR name, LPCWSTR type) { (void)name, (void)type; return m == (HMODULE)&f_runtime ? (HRSRC)&version : NULL; }
static HGLOBAL WINAPI t_resource(HMODULE m, HRSRC r) { (void)m; return (HGLOBAL)r; }
static LPVOID WINAPI t_lock(HGLOBAL g) { version.info.dwFileVersionMS = runtime; return g; }
static DWORD WINAPI t_size(HMODULE m, HRSRC r) { (void)m, (void)r; return sizeof version; }
static BOOL WINAPI t_free(HMODULE m) { (void)m; return TRUE; }
static LPVOID STDMETHODCALLTYPE b_pointer(ID3D10Blob *b) { return b; }
static SIZE_T STDMETHODCALLTYPE b_size(ID3D10Blob *b) { (void)b; return 1; }
static ULONG STDMETHODCALLTYPE b_release(ID3D10Blob *b) { (void)b, objects--; return 0; }
static ULONG STDMETHODCALLTYPE d_release(ID3D12RootSignatureDeserializer *d) { (void)d, objects--; return 0; }
static HRESULT WINAPI t_serialize(const D3D12_ROOT_SIGNATURE_DESC *d, D3D_ROOT_SIGNATURE_VERSION v, ID3DBlob **b, ID3DBlob **e) {
    static ID3D10BlobVtbl vt = {.GetBufferPointer = b_pointer, .GetBufferSize = b_size, .Release = b_release};
    static ID3D10Blob blob = {&vt};
    (void)d, (void)v, (void)e;
    if (SUCCEEDED(d3d12_put)) *b = &blob, objects++;
    return d3d12_put;
}
static HRESULT WINAPI t_deserializer(LPCVOID p, SIZE_T n, REFIID iid, void **o) {
    static ID3D12RootSignatureDeserializerVtbl vt = {.Release = d_release};
    static ID3D12RootSignatureDeserializer d = {&vt};
    (void)p, (void)n, (void)iid;
    if (SUCCEEDED(d3d12_get)) *o = &d, objects++;
    return d3d12_get;
}
static CERT_CONTEXT sig_cert;
static CRYPT_PROVIDER_CERT sig_chain = {.pCert = &sig_cert};
static CRYPT_PROVIDER_SGNR sig_sgnr = {.csCertChain = 1, .pasCertChain = &sig_chain};
static CRYPT_PROVIDER_DATA sig_data;
static LONG WINAPI t_verify(HWND w, GUID *g, LPVOID d) {
    (void)w, (void)g;
    WINTRUST_DATA *wd = d;
    CHECK(wd->dwUIChoice == WTD_UI_NONE && wd->fdwRevocationChecks == WTD_REVOKE_NONE, "a window, or the network");
    if (wd->dwStateAction == WTD_STATEACTION_CLOSE) return 0;
    sig_checks++;
    CHECK(wcsstr(wd->pFile->pcwszFilePath, L"libxess.dll") != NULL, "another file checked");
    wd->hWVTStateData = (HANDLE)&sig_data;
    return sig_result;
}
static CRYPT_PROVIDER_DATA *WINAPI t_provdata(HANDLE h) { return (CRYPT_PROVIDER_DATA *)h; }
static CRYPT_PROVIDER_SGNR *WINAPI t_signer(CRYPT_PROVIDER_DATA *d, DWORD i, BOOL c, DWORD k) { (void)d, (void)i, (void)c, (void)k; return &sig_sgnr; }
static DWORD WINAPI t_certname(PCCERT_CONTEXT c, DWORD type, DWORD flags, void *p, LPWSTR out, DWORD n) {
    (void)c, (void)type, (void)flags, (void)p;
    wcsncpy(out, sig_signer, n - 1), out[n - 1] = 0;
    return (DWORD)wcslen(out) + 1;
}
static FARPROC WINAPI t_proc(HMODULE m, LPCSTR name) {
#define F(n, fn) if (m == (HMODULE)&f_xess && !strcmp(name, "xess" #n)) return lacks_function && !strcmp(name, lacks_function) ? NULL : (FARPROC)(void *)fn;
    F(GetVersion, l_version) F(VKGetRequiredInstanceExtensions, l_inst) F(VKGetRequiredDeviceExtensions, l_exts) F(VKGetRequiredDeviceFeatures, l_feats)
    F(VKCreateContext, l_create) F(VKBuildPipelines, l_build) F(GetPipelineBuildStatus, l_status) F(VKInit, l_init) F(VKExecute, l_run) F(GetProperties, l_props)
    F(GetOptimalInputResolution, l_sizes)
    F(SetLoggingCallback, l_log) F(IsOptimalDriver, l_driver) F(DestroyContext, l_destroy)
#undef F
    if (m == (HMODULE)&f_trust && !strcmp(name, "WinVerifyTrust")) return (FARPROC)(void *)t_verify;
    if (m == (HMODULE)&f_trust && !strcmp(name, "WTHelperProvDataFromStateData")) return (FARPROC)(void *)t_provdata;
    if (m == (HMODULE)&f_trust && !strcmp(name, "WTHelperGetProvSignerFromChain")) return (FARPROC)(void *)t_signer;
    if (m == (HMODULE)&f_crypt && !strcmp(name, "CertGetNameStringW")) return (FARPROC)(void *)t_certname;
    if (m == (HMODULE)&f_d3d12 && !strcmp(name, "D3D12SerializeRootSignature")) return (FARPROC)(void *)t_serialize;
    if (m == (HMODULE)&f_d3d12 && !strcmp(name, "D3D12CreateRootSignatureDeserializer")) return (FARPROC)(void *)t_deserializer;
    CHECK(0, "asked for %s", name);
    return NULL;
}
// F1 opened and a frame drawn: the reason XeSS doesn't run
static int why_now(int *code) {
    vk_xess_look_again();
    vk_xess_frame(true);
    CHECK(vk_xess_state() == XESS_FAILED && !lib.contexts, "started");
    return vk_xess_why(code);
}

static bool dynamic;  // (the motion image has the output's size then)
static bool frame(uint32_t w, uint32_t h, uint32_t ow, uint32_t oh, float jx, float jy, int pct) {
    const uint32_t more = w < ow && h < oh;
    const VkFsr2Frame f = {.w = w, .h = h, .ow = ow, .oh = oh, .cw = ow, .ch = oh, .mw = w + more, .mh = h + more, .iw = dynamic ? ow : w + more, .ih = dynamic ? oh : h + more, .dynamic = dynamic, .jx = jx, .jy = jy, .reset = cut,
                          .depth_format = stencil ? VK_FORMAT_D24_UNORM_S8_UINT : VK_FORMAT_D32_SFLOAT};
    const bool ok = vk_xess_record(VK_NULL_HANDLE, &f, pct);
    if (ok) CHECK(lib.e.velocity.w == f.iw && lib.e.velocity.h == f.ih, "the motion image is %ux%u, not %ux%u", f.iw, f.ih, lib.e.velocity.w, lib.e.velocity.h);
    for (int i = 0; i < 3; i++) CHECK(layouts[i] == VK_IMAGE_LAYOUT_GENERAL, "image %d isn't back in its layout", i);
    return ok;
}
static void until_ready(void) { for (int i = 0; i < 10 && vk_xess_state() != XESS_READY; i++) vk_xess_frame(true); }

// A feature asked for through one of Vulkan's small structures is turned on in the core one the device is made with, and one
// asked for through a core structure the device isn't made with, in the small one
static void small_structures(void) {
#define CORES(p) \
    VkPhysicalDeviceVulkan14Features p##14 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_4_FEATURES}; \
    VkPhysicalDeviceVulkan13Features p##13 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, .pNext = &p##14}; \
    VkPhysicalDeviceVulkan12Features p##12 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, .pNext = &p##13}; \
    VkPhysicalDeviceVulkan11Features p##11 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, .pNext = &p##12}
    CORES(all);
    int rows = 0;
#define SAME(small, v, a, b) CHECK(place(&all11, K_VkPhysicalDevice##small##Features, 0) == &all##v.a && \
                                   place(&all11, K_VkPhysicalDevice##small##Features, known[K_VkPhysicalDevice##small##Features].n - 1) == &all##v.b, "another place"), rows++
    SAME(16BitStorage, 11, storageBuffer16BitAccess, storageInputOutput16);
    SAME(VariablePointers, 11, variablePointersStorageBuffer, variablePointers);
    SAME(ShaderDrawParameters, 11, shaderDrawParameters, shaderDrawParameters);
    SAME(8BitStorage, 12, storageBuffer8BitAccess, storagePushConstant8);
    SAME(ShaderAtomicInt64, 12, shaderBufferInt64Atomics, shaderSharedInt64Atomics);
    SAME(ShaderFloat16Int8, 12, shaderFloat16, shaderInt8);
    SAME(DescriptorIndexing, 12, shaderInputAttachmentArrayDynamicIndexing, runtimeDescriptorArray);
    SAME(ScalarBlockLayout, 12, scalarBlockLayout, scalarBlockLayout);
    SAME(UniformBufferStandardLayout, 12, uniformBufferStandardLayout, uniformBufferStandardLayout);
    SAME(ShaderSubgroupExtendedTypes, 12, shaderSubgroupExtendedTypes, shaderSubgroupExtendedTypes);
    SAME(HostQueryReset, 12, hostQueryReset, hostQueryReset);
    SAME(TimelineSemaphore, 12, timelineSemaphore, timelineSemaphore);
    SAME(BufferDeviceAddress, 12, bufferDeviceAddress, bufferDeviceAddressMultiDevice);
    SAME(VulkanMemoryModel, 12, vulkanMemoryModel, vulkanMemoryModelAvailabilityVisibilityChains);
    SAME(ImageRobustness, 13, robustImageAccess, robustImageAccess);
    SAME(InlineUniformBlock, 13, inlineUniformBlock, descriptorBindingInlineUniformBlockUpdateAfterBind);
    SAME(PipelineCreationCacheControl, 13, pipelineCreationCacheControl, pipelineCreationCacheControl);
    SAME(PrivateData, 13, privateData, privateData);
    SAME(ShaderDemoteToHelperInvocation, 13, shaderDemoteToHelperInvocation, shaderDemoteToHelperInvocation);
    SAME(ShaderTerminateInvocation, 13, shaderTerminateInvocation, shaderTerminateInvocation);
    SAME(SubgroupSizeControl, 13, subgroupSizeControl, computeFullSubgroups);
    SAME(Synchronization2, 13, synchronization2, synchronization2);
    SAME(ZeroInitializeWorkgroupMemory, 13, shaderZeroInitializeWorkgroupMemory, shaderZeroInitializeWorkgroupMemory);
    SAME(DynamicRendering, 13, dynamicRendering, dynamicRendering);
    SAME(ShaderIntegerDotProduct, 13, shaderIntegerDotProduct, shaderIntegerDotProduct);
    SAME(Maintenance4, 13, maintenance4, maintenance4);
    SAME(GlobalPriorityQuery, 14, globalPriorityQuery, globalPriorityQuery);
    SAME(ShaderSubgroupRotate, 14, shaderSubgroupRotate, shaderSubgroupRotateClustered);
    SAME(ShaderFloatControls2, 14, shaderFloatControls2, shaderFloatControls2);
    SAME(ShaderExpectAssume, 14, shaderExpectAssume, shaderExpectAssume);
    SAME(Maintenance5, 14, maintenance5, maintenance5);
    SAME(Maintenance6, 14, maintenance6, maintenance6);
    SAME(PipelineProtectedAccess, 14, pipelineProtectedAccess, pipelineProtectedAccess);
    SAME(PipelineRobustness, 14, pipelineRobustness, pipelineRobustness);
    SAME(HostImageCopy, 14, hostImageCopy, hostImageCopy);
#undef SAME
    CHECK(rows == N_IN_CORE, "%d of the rows looked at", rows);
    for (int c = 0; c < N_IN_CORE; c++) {
        CORES(f);
        VkPhysicalDeviceFeatures2 f = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &f11};
        const int k = in_core[c].k, core = in_core[c].core;
        for (int i = 0; i < known[k].n; i++) turn_on(VK_NULL_HANDLE, &f, k, i);
        int on = 0;
        for (int i = 0; i < known[core].n; i++) on += bools(core, in_chain(&f, known[core].t))[i] != 0;
        CHECK(on == known[k].n && f.pNext == &f11 && !in_chain(&f, known[k].t), "%s: %d of %d on", known[k].name, on, known[k].n);
        // a device made without the core one, asked for its last feature of these
        f.pNext = NULL;
        const int last = (int)((in_core[c].first - known[core].first) / sizeof(VkBool32)) + known[k].n - 1;
        turn_on(VK_NULL_HANDLE, &f, core, last);
        CHECK(!in_chain(&f, known[core].t) && in_chain(&f, known[k].t) && *place(&f, k, known[k].n - 1) && place(&f, core, last) == place(&f, k, known[k].n - 1), "%s isn't there", known[k].name);
    }
    // one no small structure has: left out, nothing else turned on for it
    VkPhysicalDeviceFeatures2 f = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    turn_on(VK_NULL_HANDLE, &f, K_VkPhysicalDeviceVulkan14Features, known[K_VkPhysicalDeviceVulkan14Features].n - 1);
    CHECK(!f.pNext && !place(&f, K_VkPhysicalDeviceVulkan14Features, known[K_VkPhysicalDeviceVulkan14Features].n - 1), "pushDescriptor");
}

// ---- a newer library that asks for features of a kind not known here
static VkPhysicalDeviceVulkan12Features dev12;
// The program starts: the device made as device.c makes it. Nothing of a kind not known here may go to the driver: where the
// GPU lacks its feature the device would be refused, and an overlay's Vulkan layer crashes on that
static void start_program(void) {
    memset(&X, 0, sizeof X), memset(&lib, 0, sizeof lib), key++;
    VkExtensionProperties have = {.extensionName = VK_EXT_MUTABLE_DESCRIPTOR_TYPE_EXTENSION_NAME};
    dev12 = (VkPhysicalDeviceVulkan12Features){.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    VkPhysicalDeviceFeatures2 f = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &dev12};
    const char *ext[8];
    uint32_t n = 0;
    vk_xess_prepare();
    vk_xess_device_exts(VK_NULL_HANDLE, VK_NULL_HANDLE, &have, 1, ext, &n, 8);
    vk_xess_features(VK_NULL_HANDLE, &f, NULL);
    for (VkBaseOutStructure *a = (void *)&f; a; a = a->pNext) {
        CHECK(known_at(a->sType) >= 0 && a != odd, "structure %d goes to the driver", (int)a->sType);
        CHECK(!in_chain(a->pNext, a->sType), "structure %d twice", (int)a->sType);
    }
    CHECK(in_chain(&f, dev12.sType) == &dev12, "the device's own structure is gone");
    VkDeviceCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &f, .enabledExtensionCount = n, .ppEnabledExtensionNames = ext};
    vk_xess_device(VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, &ci);
    CHECK(!odd || (odd->sType == (VkStructureType)ODD && odd->pNext == (void *)&want_i8 && want_i8.pNext == &want_m && !want_m.pNext), "the library's chain isn't as it was");
}
static void newer_library(void) {
    int code;
    // chosen at the start: what is known of it is on, XeSS stays off (FSR runs), and the card isn't blamed
    ask_odd(true);
    start_program();
    CHECK(dev12.shaderInt8, "what comes after it isn't on");
    CHECK(why_now(&code) == XESS_WHY_UNKNOWN && !frame(960, 540, 1920, 1080, 0, 0, 50), "chosen at the start: %d", vk_xess_why(&code));
    // the card lacks something known as well: that first
    gpu_lacks = true;
    start_program();
    CHECK(why_now(&code) == XESS_WHY_CARD, "lacking too: %d", vk_xess_why(&code));
    gpu_lacks = false;
    // the file comes after the start, or XeSS is chosen after it: a restart wouldn't help
    file_error = DLL_MISSING;
    start_program();
    CHECK(!dev12.shaderInt8, "asked without the file");
    file_error = 0;
    CHECK(why_now(&code) == XESS_WHY_UNKNOWN && !frame(960, 540, 1920, 1080, 0, 0, 50), "the file came later: %d", vk_xess_why(&code));
    g_settings.taa = TAA_GAME;
    start_program();
    CHECK(!dev12.shaderInt8, "asked though not chosen");
    g_settings.taa = TAA_XESS, key++;
    CHECK(why_now(&code) == XESS_WHY_UNKNOWN, "chosen later: %d", vk_xess_why(&code));
    // the same with the library as it is today: a restart helps, and then it runs
    ask_odd(false), key++;
    CHECK(why_now(&code) == XESS_WHY_RESTART, "today's, chosen later: %d", vk_xess_why(&code));
    start_program();
    until_ready();
    CHECK(vk_xess_state() == XESS_READY && frame(960, 540, 1920, 1080, 0, 0, 50), "today's: %d", vk_xess_why(&code));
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

    // the file is put there while the game runs: looked at again when F1 opens, not in between
    file_error = 0;
    vk_xess_frame(true);
    CHECK(vk_xess_state() == XESS_FAILED && !loads && vk_xess_why(&code) == XESS_WHY_FILE, "tried again without a reason");
    CHECK(why_now(&code) == XESS_WHY_RUNTIME && !loads, "Microsoft's runtime 14.39: %d", vk_xess_why(&code));
    runtime = 0;
    CHECK(why_now(&code) == XESS_WHY_RUNTIME && !loads, "without Microsoft's runtime: %d", vk_xess_why(&code));
    runtime = 14u << 16 | 40, load_error = ERROR_MOD_NOT_FOUND;
    CHECK(why_now(&code) == XESS_WHY_RUNTIME && loads == 1 && code == ERROR_MOD_NOT_FOUND, "another file of the runtime missing: %d", vk_xess_why(&code));
    load_error = ERROR_BAD_EXE_FORMAT;
    CHECK(why_now(&code) == XESS_WHY_LOAD && code == ERROR_BAD_EXE_FORMAT, "a damaged file: %d", vk_xess_why(&code));
    // a file without Intel's signature, or with someone else's: checked before it is loaded, and not loaded
    load_error = 0;
    const int loaded = loads, checked = sig_checks;
    sig_result = (LONG)TRUST_E_NOSIGNATURE;
    CHECK(why_now(&code) == XESS_WHY_UNSIGNED && code == (int)TRUST_E_NOSIGNATURE && loads == loaded && sig_checks == checked + 1,
          "an unsigned file: %d %x", vk_xess_why(&code), code);
    sig_result = 0, sig_signer = L"Someone Else Ltd";
    CHECK(why_now(&code) == XESS_WHY_UNSIGNED && code == -1 && loads == loaded, "another signer: %d %d", vk_xess_why(&code), code);
    sig_signer = L"Intel Corporation";
    lacks_function = "xessVKBuildPipelines";
    CHECK(why_now(&code) == XESS_WHY_OLD, "an old file: %d", vk_xess_why(&code));
    lacks_function = NULL;
    // the right one: but the device wasn't made for it. What the GPU lacks, no restart brings
    CHECK(why_now(&code) == XESS_WHY_RESTART, "a restart is needed: %d", vk_xess_why(&code));
    gpu_lacks = true, key++;
    CHECK(why_now(&code) == XESS_WHY_CARD, "a feature the GPU lacks, on a device not made for it: %d", vk_xess_why(&code));
    gpu_lacks = false, no_exts = true, key++;
    CHECK(why_now(&code) == XESS_WHY_CARD, "an extension the GPU lacks: %d", vk_xess_why(&code));
    no_exts = false, key++;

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
    // (the GPU has it, the library was asked before the device was made, and still it isn't on: not the card's fault)
    X.on[K_VkPhysicalDeviceMutableDescriptorTypeFeaturesEXT].u_VkPhysicalDeviceMutableDescriptorTypeFeaturesEXT.mutableDescriptorType = 0, key++;
    CHECK(why_now(&code) == XESS_WHY_UNKNOWN, "a feature this program didn't turn on: %d", vk_xess_why(&code));
    gpu_lacks = true, X.on[K_VkPhysicalDeviceMutableDescriptorTypeFeaturesEXT].u_VkPhysicalDeviceMutableDescriptorTypeFeaturesEXT.mutableDescriptorType = 0, key++;
    vk_xess_frame(true);
    CHECK(vk_xess_why(&code) == XESS_WHY_CARD && !lib.contexts, "a GPU without it: %d", vk_xess_why(&code));
    gpu_lacks = false, X.on[K_VkPhysicalDeviceMutableDescriptorTypeFeaturesEXT].u_VkPhysicalDeviceMutableDescriptorTypeFeaturesEXT.mutableDescriptorType = 1, key++;
    // Direct3D 12's part doesn't work (D3D12Core.dll missing or damaged): no context, the library would crash
    d3d12_put = (HRESULT)0x887e0003;
    CHECK(why_now(&code) == XESS_WHY_D3D12 && code == (int)0x887e0003, "without D3D12Core.dll: %d", vk_xess_why(&code));
    d3d12_put = 0, d3d12_get = E_FAIL;
    CHECK(why_now(&code) == XESS_WHY_D3D12 && code == (int)E_FAIL, "a part of it: %d", vk_xess_why(&code));
    d3d12_get = 0;
    vk_xess_look_again();
    vk_xess_frame(true);
    CHECK(!objects, "%d of Direct3D 12's objects not let go", objects);
    CHECK(vk_xess_state() == XESS_BUILDING && lib.contexts == 1 && lib.builds == 1, "building in the background");
    CHECK(!frame(1130, 636, 1920, 1080, 0, 0, 59) && !lib.inits, "a frame while it builds");
    vk_xess_destroy(VK_NULL_HANDLE);
    CHECK(!lib.destroys, "let go while it builds");
    until_ready();
    CHECK(vk_xess_state() == XESS_READY && lib.contexts == 1, "ready");

    // frames: one init for each size and mode, the history started again after it and only then
    CHECK(frame(1130, 636, 1920, 1080, 0.7f, 0.2f, 59) && lib.inits == 1 && lib.in.quality == 103 && lib.e.reset, "the first frame");
    CHECK(lib.e.color_base.x == 1 && lib.e.color_base.y == 0 && fabsf(lib.e.jx + 0.3f) < 1e-6f && lib.e.jy == 0.2f, "a jitter past half a pixel");
    CHECK(lib.e.mv_base.x == 1 && lib.e.mv_base.y == 0 && lib.e.depth_base.x == 1 && lib.e.depth_base.y == 0, "its motion and depth");
    CHECK(frame(1130, 636, 1920, 1080, 0.2f, 0.9f, 59) && lib.inits == 1 && !lib.e.reset, "the second");
    cut = true;
    CHECK(frame(1130, 636, 1920, 1080, 0.2f, 0.9f, 59) && lib.inits == 1 && lib.e.reset, "a cut to another place");
    cut = false, stencil = false;
    CHECK(frame(1130, 636, 1920, 1080, 0.2f, 0.9f, 59) && !lib.e.reset, "the frame after it, a depth without stencil");
    stencil = true;
    CHECK(frame(1920, 1080, 1920, 1080, 0, 0, 59) && lib.inits == 1, "a whole frame in the same mode");
    CHECK(frame(1920, 1080, 1920, 1080, 0, 0, 100) && lib.inits == 2 && lib.in.quality == 106 && lib.e.reset, "Native Anti-Aliasing");
    CHECK(frame(1280, 720, 2560, 1440, 0.5f, 0.5f, 50) && lib.inits == 3 && lib.in.out.x == 2560 && lib.e.reset, "another size");
    // Dynamic resolution: several sizes in the lowest one's mode, without another start, in motion images of the output's size
    dynamic = true;
    const int before = lib.inits;
    CHECK(frame(854, 480, 2560, 1440, 0.7f, 0.2f, 33) && lib.inits == before + 1 && lib.in.quality == 100, "Dynamic, down to a third");
    CHECK(frame(1280, 720, 2560, 1440, 0.7f, 0.7f, 33) && frame(1696, 954, 2560, 1440, 0.2f, 0.7f, 33) && lib.inits == before + 1, "Dynamic, larger sizes");
    dynamic = false;
    CHECK(frame(1280, 720, 2560, 1440, 0.5f, 0.5f, 50) && lib.inits == before + 2, "Dynamic off again");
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
    newer_library();
#endif
    printf("%d checks, %d failed\n", checks, bad);
    return bad != 0;
}
