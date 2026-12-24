// NVIDIA DLAA for the temporal anti-aliasing (exec.c fsr2_copy, F1 > Video > Temporal anti-aliasing): DLSS at the scene's
// own size, fed what FSR 2 is fed - the jittered picture, the scene depth (reversed), the camera's motion vectors.
//
// No NVIDIA SDK code or header is compiled in. NGX is loaded at run time from the driver's NGX core: on Windows
// _nvngx.dll, found through HKLM\SOFTWARE\NVIDIA Corporation\Global\NGXCore, which loads the DLSS model (nvngx_dlss.dll)
// from the folder of lasrecomp.exe; on Linux libnvidia-ngx.so.1 (NVIDIA's proprietary driver), which loads the model
// (libnvidia-ngx-dlss.so.<version>, from NVIDIA's DLSS SDK) from the folders handed to it: LARECOMP_DLSS_PATH, the data
// folder, lasrecomp's folder. The few NGX types used are declared here from the SDK's documented ABI. This follows
// totk-pc-recomp's runtime/vk_dlaa.c (valentderah, MIT licence), adapted to this backend.
//
// The core's parameter object is a C++ class whose virtual functions are called through its vtable: the Set
// overloads in slots 0-7 and the Get overloads in 8-15 - with MSVC each group in reverse declaration order, with the
// Itanium ABI (GCC / Clang on Linux) in declaration order. vtable_ok checks that layout with a set-then-get round trip
// before anything relies on it.
#include "vk_dlaa.h"
#include "vk.h"
#include "../../rt.h"
#include "../../settings.h"
#include "../../dll_check.h"

#if defined(_WIN32) || defined(__linux__)
#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#include <limits.h>
#include "../../paths.h"
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

typedef int NgxResult;  // NVSDK_NGX_Result: 1 success, 0xBAD00000 | n failures
#define NGX_OK(r) (((unsigned)(r) & 0xFFF00000u) != 0xBAD00000u)
#define NGX_VERSION_API 0x15
#define NGX_FEATURE_SUPERSAMPLING 1
#define NGX_PERFQ_MAXPERF 0
#define NGX_PERFQ_BALANCED 1
#define NGX_PERFQ_MAXQUALITY 2
#define NGX_PERFQ_ULTRAPERF 3
#define NGX_PERFQ_DLAA 5
// NVSDK_NGX_DLSS_Feature_Flags: motion vectors at the render size, reversed depth (the game's picture is tone-mapped
// already: no IsHDR, no auto exposure)
#define NGX_FLAG_MV_LOWRES (1 << 1)
#define NGX_FLAG_DEPTH_INVERTED (1 << 3)

typedef struct NgxParam NgxParam;
typedef struct NgxHandle NgxHandle;
typedef struct { void *slot[17]; } NgxParamVtbl;
struct NgxParam { const NgxParamVtbl *vt; };
typedef struct {  // NVSDK_NGX_ImageViewInfo_VK
    VkImageView view;
    VkImage image;
    VkImageSubresourceRange range;
    VkFormat format;
    unsigned width, height;
} NgxImageView;
typedef struct {  // NVSDK_NGX_Resource_VK
    union { NgxImageView img; struct { VkBuffer buffer; unsigned bytes; } buf; } r;
    int type;  // 0 image view, 1 buffer
    _Bool rw;
} NgxResourceVK;

// (the driver's Init_Ext2: the version, then NVSDK_NGX_FeatureCommonInfo - as the SDK's static library calls it)
typedef NgxResult (*PFN_Init)(unsigned long long app, const wchar_t *path, VkInstance, VkPhysicalDevice, VkDevice,
                              PFN_vkGetInstanceProcAddr, PFN_vkGetDeviceProcAddr, int version, const void *info);
#ifndef _WIN32
// NVSDK_NGX_FeatureCommonInfo: the folders the DLSS model is looked for in, and NGX's log
typedef struct {
    struct { const wchar_t *const *path; unsigned n; } paths;  // NVSDK_NGX_PathListInfo
    void *internal;
    struct { void (*callback)(const char *msg, int level, int feature); int min_level; _Bool other_sinks_off; } log;
} NgxCommonInfo;
#endif
typedef NgxResult (*PFN_ReqExt)(unsigned *ni, const char ***ie, unsigned *nd, const char ***de);
typedef NgxResult (*PFN_Params)(NgxParam **);
typedef NgxResult (*PFN_DestroyParams)(NgxParam *);
typedef NgxResult (*PFN_Create)(VkCommandBuffer, int feature, NgxParam *, NgxHandle **);
typedef NgxResult (*PFN_Evaluate)(VkCommandBuffer, const NgxHandle *, const NgxParam *, void *callback);
typedef NgxResult (*PFN_Release)(NgxHandle *);

static struct {
#ifdef _WIN32
    HMODULE core;
#else
    void *core;
#endif
    PFN_Init init;
    PFN_ReqExt req_ext;
    PFN_Params caps, alloc_params;
    PFN_DestroyParams destroy_params;
    PFN_Create create;
    PFN_Evaluate evaluate;
    PFN_Release release;
    bool tried, loaded, available, failed;
    NgxParam *params;
    // DLSS features, each with its own history and size: [0] the scene's, [1] / [2] the clothing screen's character -
    // its colour and its alpha (exec.c pv_resolve)
    NgxHandle *feat[3];
    uint32_t fw[3], fh[3], fow[3], foh[3];  // (drawn, shown)
    uint64_t at[3];    // (the frame of the last evaluation)
    unsigned model[3]; // (the preset it was made with)
    int bad[3];        // (failures in a row)
    unsigned key;      // (the settings they came with: vk_taa_settings_key)
    uint64_t used[3];  // (the submission number the feature's last evaluation went into)
    // Features left behind by a size change, released once the GPU is done with the submission that last used them
    // (#400 #408: released at once, after a vkDeviceWaitIdle, the previous frames' evaluations - recorded, but still in
    // the recorder's queue, not submitted - ran on freed NGX memory: a page fault and a lost device right after
    // "DLSS feature created", when the render scale changed on opening the map or the Pokédex app)
    struct { NgxHandle *h; uint64_t seq; } dead[8];
    int ndead;
    int why;         // (vk_dlaa_why)
    unsigned why_code;
    bool driver_old;
} N;

static void reap(void) {
    if (!N.ndead) return;
    uint64_t done = vk_completed_seq();
    int k = 0;
    for (int i = 0; i < N.ndead; i++) {
        if (N.dead[i].seq <= done) N.release(N.dead[i].h);
        else N.dead[k++] = N.dead[i];
    }
    N.ndead = k;
}

static void retire(int sl) {
    if (N.ndead == (int)(sizeof N.dead / sizeof N.dead[0])) {  // (never expected: 8 size changes inside a few frames)
        vk_wait_seq(N.dead[0].seq);
        reap();
        if (N.ndead == (int)(sizeof N.dead / sizeof N.dead[0])) {  // (still in use: its memory is lost, not freed early)
            LOG("[dlaa] too many DLSS features waiting for release\n");
            N.feat[sl] = NULL;
            return;
        }
    }
    N.dead[N.ndead].h = N.feat[sl];
    N.dead[N.ndead++].seq = N.used[sl] + VK_DEAD_MARGIN;
    N.feat[sl] = NULL;
}

typedef void (*SetI)(NgxParam *, const char *, int);
typedef void (*SetU)(NgxParam *, const char *, unsigned);
typedef void (*SetF)(NgxParam *, const char *, float);
typedef void (*SetP)(NgxParam *, const char *, void *);
typedef NgxResult (*GetI)(const NgxParam *, const char *, int *);
typedef NgxResult (*GetU)(const NgxParam *, const char *, unsigned *);
typedef NgxResult (*GetF)(const NgxParam *, const char *, float *);
typedef NgxResult (*GetP)(const NgxParam *, const char *, void **);
#ifdef _WIN32
enum { S_P = 0, S_D12, S_D11, S_I, S_U32, S_D, S_F, S_U64, G_P, G_D12, G_D11, G_I, G_U32, G_D, G_F, G_U64 };
#else
enum { S_U64 = 0, S_F, S_D, S_U32, S_I, S_D11, S_D12, S_P, G_U64, G_F, G_D, G_U32, G_I, G_D11, G_D12, G_P };
#endif
static void p_seti(NgxParam *p, const char *n, int v) { ((SetI)p->vt->slot[S_I])(p, n, v); }
static void p_setu(NgxParam *p, const char *n, unsigned v) { ((SetU)p->vt->slot[S_U32])(p, n, v); }
static void p_setf(NgxParam *p, const char *n, float v) { ((SetF)p->vt->slot[S_F])(p, n, v); }
static void p_setp(NgxParam *p, const char *n, void *v) { ((SetP)p->vt->slot[S_P])(p, n, v); }
static bool p_geti(const NgxParam *p, const char *n, int *v) { return NGX_OK(((GetI)p->vt->slot[G_I])(p, n, v)); }
static bool p_getu(const NgxParam *p, const char *n, unsigned *v) { return NGX_OK(((GetU)p->vt->slot[G_U32])(p, n, v)); }
static bool p_getf(const NgxParam *p, const char *n, float *v) { return NGX_OK(((GetF)p->vt->slot[G_F])(p, n, v)); }
static bool p_getp(const NgxParam *p, const char *n, void **v) { return NGX_OK(((GetP)p->vt->slot[G_P])(p, n, v)); }

bool vk_dlaa_wanted(void) {
    static int wanted = -1;
    if (wanted < 0) {
        const char *e = getenv("LARECOMP_DLAA");
        wanted = e && *e ? atoi(e) != 0 : g_settings.taa == TAA_DLAA || g_settings.upscaler == UPSCALE_DLSS;
    }
    return wanted;
}

static bool core_load(void) {
    if (N.tried) return N.loaded;
    N.tried = true;
#ifdef _WIN32
    char dir[MAX_PATH] = {0}, path[MAX_PATH + 32];
    DWORD n = sizeof dir;
    if (RegGetValueA(HKEY_LOCAL_MACHINE, "SOFTWARE\\NVIDIA Corporation\\Global\\NGXCore", "FullPath", RRF_RT_REG_SZ, NULL,
                     dir, &n) != ERROR_SUCCESS) {
        LOG("[dlaa] the driver has no NGX core (no NVIDIA RTX driver): DLAA off\n");
        N.why = DLAA_WHY_NO_DRIVER;
        return false;
    }
    snprintf(path, sizeof path, "%s\\_nvngx.dll", dir);
    N.core = LoadLibraryA(path);
    if (!N.core) {
        DWORD err = GetLastError();
        LOG("[dlaa] cannot load %s (error %lu): DLAA off\n", path, err);
        N.why = DLAA_WHY_DRIVER_DLL, N.why_code = err;
        return false;
    }
#define FN(f, name) N.f = (void *)GetProcAddress(N.core, name)
#else
    const char *path = "libnvidia-ngx.so.1";  // (NVIDIA's proprietary driver; not in the AppImage)
    N.core = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!N.core) {
        LOG("[dlaa] the driver has no NGX core (%s: %s; NVIDIA's proprietary driver needed): DLAA off\n", path, dlerror());
        return false;
    }
#define FN(f, name) N.f = (void *)dlsym(N.core, name)
#endif
    FN(init, "NVSDK_NGX_VULKAN_Init_Ext2");
    FN(req_ext, "NVSDK_NGX_VULKAN_RequiredExtensions");
    FN(caps, "NVSDK_NGX_VULKAN_GetCapabilityParameters");
    FN(alloc_params, "NVSDK_NGX_VULKAN_AllocateParameters");
    FN(destroy_params, "NVSDK_NGX_VULKAN_DestroyParameters");
    FN(create, "NVSDK_NGX_VULKAN_CreateFeature");
    FN(evaluate, "NVSDK_NGX_VULKAN_EvaluateFeature");
    FN(release, "NVSDK_NGX_VULKAN_ReleaseFeature");
#undef FN
    if (!N.init || !N.req_ext || !N.caps || !N.alloc_params || !N.create || !N.evaluate || !N.release) {
        LOG("[dlaa] the NGX core %s lacks Vulkan entry points: DLAA off\n", path);
        N.why = DLAA_WHY_REFUSED;
        return false;
    }
    N.loaded = true;
    LOG("[dlaa] NGX core %s\n", path);
    return true;
}

static bool listed(const char *const *list, uint32_t n, const char *s) {
    for (uint32_t i = 0; i < n; i++)
        if (!strcmp(list[i], s)) return true;
    return false;
}

void vk_dlaa_instance_exts(const char **ext, uint32_t *n, uint32_t max) {
    unsigned ni = 0, nd = 0;
    const char **ie = NULL, **de = NULL;
    if (!vk_dlaa_wanted() || !core_load() || !NGX_OK(N.req_ext(&ni, &ie, &nd, &de))) return;
    for (unsigned i = 0; i < ni; i++)
        if (!listed(ext, *n, ie[i]) && *n < max) ext[(*n)++] = ie[i];
}

void vk_dlaa_device_exts(const VkExtensionProperties *have, uint32_t nhave, const char **ext, uint32_t *n, uint32_t max) {
    unsigned ni = 0, nd = 0;
    const char **ie = NULL, **de = NULL;
    if (!vk_dlaa_wanted() || !core_load() || !NGX_OK(N.req_ext(&ni, &ie, &nd, &de))) return;
    for (unsigned i = 0; i < nd; i++) {
        bool ok = false;
        for (uint32_t k = 0; k < nhave && !ok; k++) ok = !strcmp(have[k].extensionName, de[i]);
        if (!ok) LOG("[dlaa] the device lacks %s, which NGX asks for\n", de[i]);
        else if (!listed(ext, *n, de[i]) && *n < max) ext[(*n)++] = de[i];
    }
}

#ifndef _WIN32
// UTF-8 -> wchar_t (UTF-32 here), as NGX takes its paths; false: too long or not UTF-8
static bool widen(const char *s, wchar_t *out, size_t n) {
    size_t k = 0;
    const unsigned char *p = (const unsigned char *)s;
    while (*p) {
        unsigned c = *p++, more = c < 0x80 ? 0 : c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC0 ? 1 : 9;
        if (more == 9) return false;
        if (more) c &= 0x3Fu >> more;
        for (unsigned i = 0; i < more; i++) {
            if ((*p & 0xC0) != 0x80) return false;
            c = c << 6 | (*p++ & 0x3Fu);
        }
        if (k + 1 >= n) return false;
        out[k++] = (wchar_t)c;
    }
    out[k] = 0;
    return true;
}

// NGX's own log lines (LARECOMP_NGX_LOG=1)
static void ngx_log(const char *msg, int level, int feature) {
    (void)level, (void)feature;
    size_t l = msg ? strlen(msg) : 0;
    while (l && (msg[l - 1] == '\n' || msg[l - 1] == '\r')) l--;
    if (l) LOG("[dlaa] ngx: %.*s\n", (int)l, msg);
}
#endif

static bool vtable_ok(void) {
    NgxParam *p = NULL;
    if (!NGX_OK(N.alloc_params(&p)) || !p) return false;
    int i = 0;
    unsigned u = 0;
    float f = 0;
    void *v = NULL;
    p_seti(p, "ZA.Test.I", -12345);
    p_setu(p, "ZA.Test.U", 4000000000u);
    p_setf(p, "ZA.Test.F", 1.25f);
    p_setp(p, "ZA.Test.P", (void *)p);
    bool ok = p_geti(p, "ZA.Test.I", &i) && i == -12345 && p_getu(p, "ZA.Test.U", &u) && u == 4000000000u &&
              p_getf(p, "ZA.Test.F", &f) && f == 1.25f && p_getp(p, "ZA.Test.P", &v) && v == (void *)p;
    if (N.destroy_params) N.destroy_params(p);
    if (!ok) LOG("[dlaa] NGX parameter layout check failed (i=%d u=%u f=%g p=%p): DLAA off\n", i, u, f, v);
    return ok;
}

void vk_dlaa_init(VkInstance inst, VkPhysicalDevice phys, VkDevice dev) {
    // (DirectX 12: Dozen's device isn't NVIDIA's Vulkan one, NGX can't run on it - #169; the F1 row says so. Looked at
    // even when not asked for: F1 says at once that choosing it won't do, not "from the next start")
    VkPhysicalDeviceProperties pp;
    vkGetPhysicalDeviceProperties(phys, &pp);
    if (!strncmp(pp.deviceName, "Microsoft Direct3D12", 20)) {
        N.why = DLAA_WHY_DX12;
        if (vk_dlaa_wanted()) LOG("[dlaa] Graphics API DirectX 12 (%s): DLAA needs Vulkan, off\n", pp.deviceName);
        return;
    }
    if (pp.vendorID != 0x10de) {
        N.why = DLAA_WHY_CARD;
        if (vk_dlaa_wanted()) LOG("[dlaa] %s is not an NVIDIA GPU: DLSS / DLAA off\n", pp.deviceName);
        return;
    }
    if (!vk_dlaa_wanted()) return;
    if (!core_load()) return;
#ifdef _WIN32
    wchar_t wdir[MAX_PATH];
    DWORD len = GetModuleFileNameW(NULL, wdir, MAX_PATH);
    while (len && wdir[len - 1] != L'\\') len--;
    wdir[len] = 0;
    // 231313132: the application id NVIDIA's DLSS samples use for builds without an NVIDIA-issued id
    NgxResult r = N.init(231313132ull, wdir, inst, phys, dev, vkGetInstanceProcAddr, vkGetDeviceProcAddr, NGX_VERSION_API, NULL);
#else
    // NGX writes into the data folder; the model is looked for in LARECOMP_DLSS_PATH (its folder, if a .so file), the
    // data folder, then lasrecomp's (read-only inside the AppImage)
    static wchar_t wdata[PATH_MAX], wenv[PATH_MAX], wexe[PATH_MAX];
    const wchar_t *dirs[3];
    unsigned nd = 0;
    const char *e = getenv("LARECOMP_DLSS_PATH");
    if (e && *e) {
        char env[PATH_MAX];
        snprintf(env, sizeof env, "%s", e);
        char *sl = strrchr(env, '/');
        if (sl && strstr(sl, ".so")) *sl = 0;  // (a file: its folder)
        if (widen(env, wenv, PATH_MAX)) dirs[nd++] = wenv;
    }
    if (widen(rt_data_root(), wdata, PATH_MAX)) dirs[nd++] = wdata;
    if (rt_exe_dir() && widen(rt_exe_dir(), wexe, PATH_MAX)) dirs[nd++] = wexe;
    const char *lg = getenv("LARECOMP_NGX_LOG");
    bool verbose = lg && atoi(lg) != 0;
    NgxCommonInfo info;
    memset(&info, 0, sizeof info);
    info.paths.path = dirs;
    info.paths.n = nd;
    info.log.callback = ngx_log;
    info.log.min_level = verbose ? 1 : 0;  // (NVSDK_NGX_LOGGING_LEVEL_ON / _OFF)
    info.log.other_sinks_off = !verbose;    // (otherwise NGX writes log files of its own)
    NgxResult r = N.init(231313132ull, wdata, inst, phys, dev, vkGetInstanceProcAddr, vkGetDeviceProcAddr, NGX_VERSION_API, &info);
#endif
    if (!NGX_OK(r)) {
        LOG("[dlaa] NGX init failed (%08x): DLAA off\n", (unsigned)r);
        N.why = DLAA_WHY_REFUSED, N.why_code = (unsigned)r;
        return;
    }
    if (!vtable_ok()) {
        N.why = DLAA_WHY_REFUSED;
        return;
    }
    NgxParam *caps = NULL;
    int avail = 0, driver = 0;
    if (NGX_OK(N.caps(&caps)) && caps) {
        p_geti(caps, "SuperSampling.Available", &avail);
        p_geti(caps, "SuperSampling.NeedsUpdatedDriver", &driver);
    }
    N.available = avail != 0;
    N.why = DLAA_WHY_REFUSED, N.driver_old = driver != 0;
#ifdef _WIN32
    unsigned missing = N.available ? 0 : dll_check("nvngx_dlss.dll");
    if (missing) {
        N.why = DLAA_WHY_MODEL;
        if (missing == DLL_MISSING) LOG("[dlaa] nvngx_dlss.dll is missing from %s\n", dll_folder());
        else LOG("[dlaa] nvngx_dlss.dll in %s can't be loaded (error %u)\n", dll_folder(), missing);
    }
#define DLSS_MODEL_HINT "NGX didn't accept nvngx_dlss.dll, or this GPU has no DLSS"
#else
#define DLSS_MODEL_HINT "is libnvidia-ngx-dlss.so.* in the data folder, or LARECOMP_DLSS_PATH set?"
#endif
#ifdef _WIN32
    if (!missing)  // (said above)
#endif
    LOG("[dlaa] NGX up; DLSS %s%s\n", avail ? "available" : "NOT available (" DLSS_MODEL_HINT ")",
        driver ? "; the driver needs an update" : "");
}

extern unsigned vk_taa_settings_key(void);
extern bool vk_upscale_fail_test(void);
extern uint64_t vk_frame_counter(void);

bool vk_dlaa_available(void) {
    if (N.key != vk_taa_settings_key()) {  // (off after errors: another mode or size gets its own chance)
        if (N.failed) LOG("[dlaa] the upscaling settings changed: DLSS on again\n");
        N.key = vk_taa_settings_key(), N.failed = false;
        memset(N.bad, 0, sizeof N.bad);
    }
    return vk_dlaa_wanted() && N.available && !N.failed;
}
bool vk_dlaa_stopped(void) { return N.available && N.failed; }
int vk_dlaa_why(unsigned *code, bool *driver_old) {
    *code = N.why_code, *driver_old = N.driver_old;
    return N.why;
}

void vk_dlaa_drop(int sl) {
    if (N.feat[sl]) retire(sl);
}

// Once a frame: the features not in use are let go - the scene's when DLSS isn't what resolves it any more, the
// clothing screen's ten seconds or so after it was left
void vk_dlaa_idle(bool scene) {
    for (int i = 0; i < 3; i++)
        if (N.feat[i] && (!scene || (i && N.at[i] + 600 < vk_frame_counter()))) retire(i);
    reap();
}

static NgxResourceVK res_image(VkImageView v, VkImage img, VkFormat f, uint32_t w, uint32_t h, VkImageAspectFlags a, bool rw) {
    NgxResourceVK r;
    memset(&r, 0, sizeof r);
    r.r.img = (NgxImageView){v, img, {a, 0, 1, 0, 1}, f, w, h};
    r.type = 0;
    r.rw = rw;
    return r;
}

// An error: this frame isn't resolved, and the feature is made again for the next. Its creation may be in the command
// buffer the caller now throws away: used later, it was a feature the GPU never set up. Three in a row: off, until the
// settings change (the clothing screen's character alone goes without: slots 1 and 2).
static bool fail(int sl, const char *what, NgxResult r) {
    vk_dlaa_drop(sl);
    bool off = ++N.bad[sl] >= 3;
    LOG("[dlaa] %s failed (%08x)%s%s\n", what, (unsigned)r, sl ? ", clothing screen" : "", off ? ": off" : "");
    if (off && !sl) N.failed = true;
    return false;
}

bool vk_dlaa_record(VkDevice dev, VkCommandBuffer cmd, const VkFsr2Frame *f) {
    if (!vk_dlaa_available()) return false;
    int sl = f->slot > 0 && f->slot < 3 ? f->slot : 0;
    if (sl && (N.bad[1] >= 3 || N.bad[2] >= 3)) return false;
    if (!N.params && !NGX_OK(N.alloc_params(&N.params))) return fail(sl, "parameter allocation", 0);
    NgxParam *p = N.params;
    bool reset = f->reset;
    (void)dev;
    reap();
    // the model (F1 > DLSS model; LARECOMP_DLAA_PRESET=<n> overrides it), as a hint for every quality value:
    // NVSDK_NGX_DLSS_Hint_Render_Preset, 0 the DLL's own choice for the mode, 6 F, 10 J, 11 K, 12 L, 13 M (an older DLSS
    // ignores what it doesn't know)
    const char *pe = getenv("LARECOMP_DLAA_PRESET");
    unsigned pr = pe ? (unsigned)atoi(pe) : (unsigned)g_settings.dlss_model;
    if (N.feat[sl] && N.model[sl] != pr) retire(sl);
    if (N.feat[sl] && (N.fw[sl] != f->w || N.fh[sl] != f->h || N.fow[sl] != f->ow || N.foh[sl] != f->oh)) retire(sl);  // (another size: a new feature)
    if (!N.feat[sl]) {
        p_setu(p, "CreationNodeMask", 1);
        p_setu(p, "VisibilityNodeMask", 1);
        p_setu(p, "Width", f->w);
        p_setu(p, "Height", f->h);
        p_setu(p, "OutWidth", f->ow);
        p_setu(p, "OutHeight", f->oh);
        p_seti(p, "DLSS.Feature.Create.Flags", NGX_FLAG_MV_LOWRES | NGX_FLAG_DEPTH_INVERTED);
        p_seti(p, "DLSS.Enable.Output.Subrects", 0);
        {
            static const char *const q[] = {"DLAA", "Quality", "Balanced", "Performance", "UltraPerformance", "UltraQuality"};
            char k[64];
            for (int i = 0; i < 6; i++) snprintf(k, sizeof k, "DLSS.Hint.Render.Preset.%s", q[i]), p_setu(p, k, pr);
        }
        // DLAA's quality value at the scene's own size; an older DLSS (before it had one) gets Max Quality at the same
        // size. Below it (F1 > Upscaler NVIDIA DLSS: exec.c vk_taa_render_share) DLSS upscales, in the mode whose share
        // of the output is nearest: Quality 67%, Balanced 58%, Performance 50%, Ultra Performance 33%
        float share = f->ow ? (float)f->w / f->ow : 1;
        int mode = f->w >= f->ow ? NGX_PERFQ_DLAA : share > 0.625f ? NGX_PERFQ_MAXQUALITY
                                                  : share > 0.54f  ? NGX_PERFQ_BALANCED
                                                  : share > 0.42f  ? NGX_PERFQ_MAXPERF : NGX_PERFQ_ULTRAPERF;
        p_seti(p, "PerfQualityValue", mode);
        NgxResult r = N.create(cmd, NGX_FEATURE_SUPERSAMPLING, p, &N.feat[sl]);
        if (!NGX_OK(r) || !N.feat[sl]) {
            N.feat[sl] = NULL;
            if (mode != NGX_PERFQ_DLAA) return fail(sl, "DLSS feature creation", r);  // (upscaling: no fallback)
            p_seti(p, "PerfQualityValue", NGX_PERFQ_MAXQUALITY);
            r = N.create(cmd, NGX_FEATURE_SUPERSAMPLING, p, &N.feat[sl]);
            if (!NGX_OK(r) || !N.feat[sl]) {
                N.feat[sl] = NULL;
                return fail(sl, "DLSS feature creation", r);
            }
            LOG("[dlaa] this DLSS has no DLAA quality value: Max Quality at the scene's size\n");
        }
        N.model[sl] = pr, N.fw[sl] = f->w, N.fh[sl] = f->h, N.fow[sl] = f->ow, N.foh[sl] = f->oh;
        reset = true;
        if (sl) LOG("[dlaa] DLSS feature %d (clothing screen's character) created at %ux%u\n", sl, f->w, f->h);
        else LOG("[dlaa] DLSS feature created at %ux%u -> %ux%u (preset %c, %s)\n", f->w, f->h, f->ow, f->oh, pr ? 'A' + (int)pr - 1 : '0',
                 mode == NGX_PERFQ_DLAA ? "DLAA" : mode == NGX_PERFQ_MAXQUALITY ? "DLSS Quality"
                 : mode == NGX_PERFQ_BALANCED ? "DLSS Balanced" : mode == NGX_PERFQ_MAXPERF ? "DLSS Performance"
                 : "DLSS Ultra Performance");
    }
    // (the picture and its depth: images of the shown size, drawn in their top-left w x h - the subrect below)
    NgxResourceVK rc = res_image(f->color_view, f->color, f->color_format, f->cw, f->ch, VK_IMAGE_ASPECT_COLOR_BIT, false);
    NgxResourceVK ro = res_image(f->out_view, f->out, f->out_format, f->ow, f->oh, VK_IMAGE_ASPECT_COLOR_BIT, true);
    NgxResourceVK rz = res_image(f->depth_view, f->depth, f->depth_format, f->cw, f->ch, VK_IMAGE_ASPECT_DEPTH_BIT, false);
    NgxResourceVK rm = res_image(f->mv_view, f->mv, VK_FORMAT_R16G16_SFLOAT, f->w, f->h, VK_IMAGE_ASPECT_COLOR_BIT, false);
    // LARECOMP_DLAA_JX / _JY = -1: the jitter handed over the other way on that axis (test)
    static float sx = 0, sy = 0;
    if (!sx) {
        const char *e = getenv("LARECOMP_DLAA_JX"), *g = getenv("LARECOMP_DLAA_JY");
        sx = e ? (float)atof(e) : 1, sy = g ? (float)atof(g) : 1;
    }
    p_setp(p, "Color", &rc);
    p_setp(p, "Output", &ro);
    p_setp(p, "Depth", &rz);
    p_setp(p, "MotionVectors", &rm);
    p_setf(p, "Jitter.Offset.X", f->jx * sx);
    p_setf(p, "Jitter.Offset.Y", f->jy * sy);
    p_setf(p, "Sharpness", 0.0f);
    p_seti(p, "Reset", reset);
    p_setf(p, "MV.Scale.X", 1.0f);  // (pixels, current -> previous, as FSR 2's)
    p_setf(p, "MV.Scale.Y", 1.0f);
    p_setu(p, "DLSS.Render.Subrect.Dimensions.Width", f->w);
    p_setu(p, "DLSS.Render.Subrect.Dimensions.Height", f->h);
    p_setf(p, "DLSS.Pre.Exposure", 1.0f);
    p_setf(p, "DLSS.Exposure.Scale", 1.0f);
    p_setf(p, "FrameTimeDeltaInMsec", f->dt_ms);
    N.used[sl] = vk_pending_seq();  // (cmd is executed inside the pending submission's command buffer)
    N.at[sl] = vk_frame_counter();
    NgxResult r = vk_upscale_fail_test() ? (NgxResult)0xBAD00001u : N.evaluate(cmd, N.feat[sl], p, NULL);
    if (!NGX_OK(r)) return fail(sl, "DLSS evaluation", r);
    N.bad[sl] = 0;
    return true;
}

#else  // (NGX: Windows and Linux only)
bool vk_dlaa_wanted(void) { return false; }
void vk_dlaa_instance_exts(const char **ext, uint32_t *n, uint32_t max) { (void)ext, (void)n, (void)max; }
void vk_dlaa_device_exts(const VkExtensionProperties *have, uint32_t nhave, const char **ext, uint32_t *n, uint32_t max) {
    (void)have, (void)nhave, (void)ext, (void)n, (void)max;
}
void vk_dlaa_init(VkInstance inst, VkPhysicalDevice phys, VkDevice dev) { (void)inst, (void)phys, (void)dev; }
bool vk_dlaa_available(void) { return false; }
bool vk_dlaa_stopped(void) { return false; }
int vk_dlaa_why(unsigned *code, bool *driver_old) { *code = 0, *driver_old = false; return DLAA_WHY_NOT_STARTED; }
void vk_dlaa_drop(int sl) { (void)sl; }
void vk_dlaa_idle(bool scene) { (void)scene; }
bool vk_dlaa_record(VkDevice dev, VkCommandBuffer cmd, const VkFsr2Frame *f) { (void)dev, (void)cmd, (void)f; return false; }
#endif
