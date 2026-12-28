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
#include "../output_scale.h"

#if defined(_WIN32) || defined(__linux__)
#ifdef _WIN32
#include <windows.h>
#else
#include <dirent.h>
#include <dlfcn.h>
#include <limits.h>
#include "../../paths.h"
#endif
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

typedef int NgxResult;  // NVSDK_NGX_Result: 1 success, 0xBAD00000 | n failures
#define NGX_OK(r) (((unsigned)(r) & 0xFFF00000u) != 0xBAD00000u)
#define NGX_VERSION_API 0x15
#ifdef _WIN32
#define DLSS_THERE (!dll_check("nvngx_dlss.dll"))
#define DLSSG_THERE (!dll_check("nvngx_dlssg.dll"))
#else
#define DLSS_THERE vk_dlaa_file_there(DLSS_SO)
#define DLSSG_THERE vk_dlaa_file_there(DLSSG_SO)
#endif
#define NGX_APP 231313132ull  // (the application id NVIDIA's DLSS samples use for builds without an NVIDIA-issued id)
#define NGX_FEATURE_SUPERSAMPLING 1
#define NGX_FEATURE_FRAME_GENERATION 11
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
// NVSDK_NGX_FeatureCommonInfo: the folders the DLSS model is looked for in, and NGX's log
typedef struct {
    struct { const wchar_t *const *path; unsigned n; } paths;  // NVSDK_NGX_PathListInfo
    void *internal;
    struct { void (*callback)(const char *msg, int level, int feature); int min_level; _Bool other_sinks_off; } log;
} NgxCommonInfo;
// NVSDK_NGX_FeatureDiscoveryInfo with an application id, and the two calls that take it: what one feature needs
typedef struct {
    int sdk, feature;
    struct { int type; union { struct { const char *id; int engine; const char *version; } project; unsigned long long app; } v; } id;
    const wchar_t *path;
    const void *info;
} NgxDiscovery;
typedef NgxResult (*PFN_FeatInstExt)(const NgxDiscovery *, uint32_t *, VkExtensionProperties **);
typedef NgxResult (*PFN_FeatDevExt)(VkInstance, VkPhysicalDevice, const NgxDiscovery *, uint32_t *, VkExtensionProperties **);
typedef NgxResult (*PFN_ReqExt)(unsigned *ni, const char ***ie, unsigned *nd, const char ***de);
typedef NgxResult (*PFN_Params)(NgxParam **);
typedef NgxResult (*PFN_DestroyParams)(NgxParam *);
typedef NgxResult (*PFN_Create)(VkCommandBuffer, int feature, NgxParam *, NgxHandle **);
typedef NgxResult (*PFN_Evaluate)(VkCommandBuffer, const NgxHandle *, const NgxParam *, void *callback);
typedef NgxResult (*PFN_Release)(NgxHandle *);
typedef NgxResult (*PFN_Sizes)(NgxParam *);  // ("DLSSOptimalSettingsCallback" in the capability parameters)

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
    PFN_FeatInstExt inst_ext;  // (NULL: a driver without them)
    PFN_FeatDevExt dev_ext;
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
    bool moving[3];    // (made for Dynamic)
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
    PFN_Sizes sizes;
    struct { uint32_t ow, oh, w, h, mw, mh; int mode; } dyn;  // Dynamic at that output: its mode, the least and the largest size
} N;

static struct {  // DLSS Frame Generation (vk_dlssg_record)
    int most, why;
    unsigned why_code;
    bool driver_old, stopped;
    int bad;             // (failures in a row)
    NgxParam *params;
    NgxHandle *feat;
    uint32_t w, h, rw, rh;
    bool moving;         // made for Dynamic
    uint64_t at, used;   // the frame of its last evaluation, the submission that went into
} G;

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

static void retire_handle(NgxHandle *h, uint64_t used) {
    if (N.ndead == (int)(sizeof N.dead / sizeof N.dead[0])) {  // (never expected: 8 size changes inside a few frames)
        vk_wait_seq(N.dead[0].seq);
        reap();
        if (N.ndead == (int)(sizeof N.dead / sizeof N.dead[0])) {  // (still in use: its memory is lost, not freed early)
            LOG("[dlaa] too many DLSS features waiting for release\n");
            return;
        }
    }
    N.dead[N.ndead].h = h;
    N.dead[N.ndead++].seq = used + VK_DEAD_MARGIN;
}
static void retire(int sl) {
    retire_handle(N.feat[sl], N.used[sl]);
    N.feat[sl] = NULL;
}

typedef void (*SetI)(NgxParam *, const char *, int);
typedef void (*SetU)(NgxParam *, const char *, unsigned);
typedef void (*SetF)(NgxParam *, const char *, float);
typedef void (*SetU64)(NgxParam *, const char *, unsigned long long);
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
static void p_setull(NgxParam *p, const char *n, unsigned long long v) { ((SetU64)p->vt->slot[S_U64])(p, n, v); }
static void p_setp(NgxParam *p, const char *n, void *v) { ((SetP)p->vt->slot[S_P])(p, n, v); }
static bool p_geti(const NgxParam *p, const char *n, int *v) { return NGX_OK(((GetI)p->vt->slot[G_I])(p, n, v)); }
static bool p_getu(const NgxParam *p, const char *n, unsigned *v) { return NGX_OK(((GetU)p->vt->slot[G_U32])(p, n, v)); }
static bool p_getf(const NgxParam *p, const char *n, float *v) { return NGX_OK(((GetF)p->vt->slot[G_F])(p, n, v)); }
static bool p_getp(const NgxParam *p, const char *n, void **v) { return NGX_OK(((GetP)p->vt->slot[G_P])(p, n, v)); }

bool vk_dlaa_wanted(void) {
    static int wanted = -1;
    if (wanted < 0) {
        const char *e = getenv("LARECOMP_DLAA");
        // (the recommended video settings are about to be applied, at the first start, or asked about, on the start screen:
        // with the file there NGX says whether DLSS runs, and it runs at once then - device.c recommend_video. Not for
        // --play, which only has F1's row and a note: NGX takes over a second of the start)
        extern int g_start_screen;  // (hle/warp.c)
        wanted = e && *e ? atoi(e) != 0 : g_settings.taa == TAA_DLAA || g_settings.upscaler == UPSCALE_DLSS ||
                                          ((g_settings.video_rec == VREC_AUTO || (g_settings.video_rec == VREC_ASK && g_start_screen)) &&
                                           DLSS_THERE);
    }
    return wanted;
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

// Where NVIDIA's libraries are looked for: LARECOMP_DLSS_PATH (its folder, if a .so file), the data folder, then
// lasrecomp's (read-only inside the AppImage)
static unsigned model_dirs(const char *dirs[3]) {
    static char env[PATH_MAX];
    unsigned n = 0;
    const char *e = getenv("LARECOMP_DLSS_PATH");
    if (e && *e) {
        snprintf(env, sizeof env, "%s", e);
        char *sl = strrchr(env, '/');
        if (sl && strstr(sl, ".so")) *sl = 0;
        dirs[n++] = env;
    }
    dirs[n++] = rt_data_root();
    if (rt_exe_dir()) dirs[n++] = rt_exe_dir();
    return n;
}
static NgxCommonInfo model_info(void) {  // (the same, as NGX takes them)
    static wchar_t w[3][PATH_MAX];
    static const wchar_t *out[3];
    const char *dirs[3];
    NgxCommonInfo info;
    memset(&info, 0, sizeof info);
    for (unsigned i = 0, n = model_dirs(dirs); i < n; i++)
        if (widen(dirs[i], w[i], PATH_MAX)) out[info.paths.n++] = w[i];
    info.paths.path = out;
    return info;
}
bool vk_dlaa_file_there(const char *name) {
    const char *dirs[3];
    bool there = false;
    for (unsigned i = 0, n = model_dirs(dirs); i < n && !there; i++) {
        DIR *d = opendir(dirs[i]);
        if (!d) continue;
        for (struct dirent *f; !there && (f = readdir(d));) there = !strncmp(f->d_name, name, strlen(name));
        closedir(d);
    }
    return there;
}
#endif

bool vk_dlssg_wanted(void) {
    static int wanted = -1;
    if (wanted < 0) {
        const char *e = getenv("LARECOMP_DLSSG");
        wanted = !(e && !atoi(e)) && g_settings.frame_generation >= 2 && g_settings.fg_engine != FG_ENGINE_BUILTIN && DLSSG_THERE;
        // (frame generation off: NGX and DLSS-G's device extensions stay out of the start; turning it on asks for a restart)
    }
    return wanted;
}
static bool ngx_wanted(void) { return vk_dlaa_wanted() || vk_dlssg_wanted(); }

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
        N.why = DLAA_WHY_NO_DRIVER;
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
    FN(inst_ext, "NVSDK_NGX_VULKAN_GetFeatureInstanceExtensionRequirements");
    FN(dev_ext, "NVSDK_NGX_VULKAN_GetFeatureDeviceExtensionRequirements");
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

// What frame generation needs besides (without its list, no more than DLSS's own): the instance's extensions, or with phys
// the device's. (After mkw-recomp's vk_temporal.c, see the section on it below.) Returns how many are in out
static unsigned dlssg_exts(VkInstance inst, VkPhysicalDevice phys, VkExtensionProperties out[16]) {
    if (!vk_dlssg_wanted() || !(phys ? (void *)N.dev_ext : (void *)N.inst_ext)) return 0;
    static wchar_t dir[1024];
#ifdef _WIN32
    DWORD len = GetModuleFileNameW(NULL, dir, 1024);
    while (len && dir[len - 1] != L'\\') len--;
    dir[len] = 0;
#else
    widen(rt_data_root(), dir, 1024);
#endif
    NgxDiscovery d;
    memset(&d, 0, sizeof d);
#ifndef _WIN32
    NgxCommonInfo info = model_info();  // (or NGX looks for the library beside the program alone)
    d.info = &info;
#endif
    d.sdk = NGX_VERSION_API, d.feature = NGX_FEATURE_FRAME_GENERATION, d.id.v.app = NGX_APP, d.path = dir;
    uint32_t n = 0;
    VkExtensionProperties *p = NULL;
    NgxResult r = phys ? N.dev_ext(inst, phys, &d, &n, &p) : N.inst_ext(&d, &n, &p);
    if (!NGX_OK(r) || !p) {
        if (!NGX_OK(r)) LOG("[dlssg] NGX doesn't say which %s extensions it needs (%08x)\n", phys ? "device" : "instance", (unsigned)r);
        return 0;
    }
    if (n > 16) n = 16;
    memcpy(out, p, n * sizeof *out);
    return n;
}

static bool dlssg_lacks;  // an extension frame generation asks for isn't there: it stays off (dlssg_init)

// (one the loader doesn't have would fail vkCreateInstance, so the game wouldn't start, with frame generation off as well)
void vk_dlaa_instance_exts(const char **ext, uint32_t *n, uint32_t max) {
    unsigned ni = 0, nd = 0;
    const char **ie = NULL, **de = NULL;
    if (!ngx_wanted() || !core_load() || !NGX_OK(N.req_ext(&ni, &ie, &nd, &de))) return;
    static VkExtensionProperties kept[16];  // (NGX's list may not outlive the call)
    unsigned k = dlssg_exts(VK_NULL_HANDLE, VK_NULL_HANDLE, kept);
    uint32_t nhave = 0;
    vkEnumerateInstanceExtensionProperties(NULL, &nhave, NULL);
    VkExtensionProperties *have = calloc(nhave ? nhave : 1, sizeof *have);
    if (!have || vkEnumerateInstanceExtensionProperties(NULL, &nhave, have) < 0) nhave = 0;
    for (unsigned i = 0; i < ni + k; i++) {
        const char *e = i < ni ? ie[i] : kept[i - ni].extensionName;
        if (listed(ext, *n, e)) continue;
        bool ok = false;
        for (uint32_t h = 0; h < nhave && !ok; h++) ok = !strcmp(have[h].extensionName, e);
        if (ok && *n < max) { ext[(*n)++] = e; continue; }
        LOG("[%s] the Vulkan loader lacks %s, which NGX asks for\n", i < ni ? "dlaa" : "dlssg", e);
        if (i >= ni) dlssg_lacks = true;
    }
    free(have);
}

void vk_dlaa_device_exts(VkInstance inst, VkPhysicalDevice phys, const VkExtensionProperties *have, uint32_t nhave, const char **ext,
                         uint32_t *n, uint32_t max) {
    unsigned ni = 0, nd = 0;
    const char **ie = NULL, **de = NULL;
    if (!ngx_wanted() || !core_load() || !NGX_OK(N.req_ext(&ni, &ie, &nd, &de))) return;
    static VkExtensionProperties kept[16];
    unsigned nk = dlssg_exts(inst, phys, kept);
    for (unsigned i = 0; i < nd + nk; i++) {
        const char *e = i < nd ? de[i] : kept[i - nd].extensionName;
        bool ok = false;
        for (uint32_t k = 0; k < nhave && !ok; k++) ok = !strcmp(have[k].extensionName, e);
        if (i >= nd) LOG("[dlssg] device extension %s\n", e);
        if (!ok) LOG("[dlaa] the device lacks %s, which NGX asks for\n", e);
        else if (!listed(ext, *n, e) && *n < max) ext[(*n)++] = e;
        if (i >= nd && !listed(ext, *n, e)) dlssg_lacks = true;
    }
}

// NGX's own log lines (LARECOMP_NGX_LOG=1)
static void ngx_log(const char *msg, int level, int feature) {
    (void)level, (void)feature;
    size_t l = msg ? strlen(msg) : 0;
    while (l && (msg[l - 1] == '\n' || msg[l - 1] == '\r')) l--;
    if (l) LOG("[dlaa] ngx: %.*s\n", (int)l, msg);
}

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

static void dlssg_init(NgxParam *caps);  // (below)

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
    if (!ngx_wanted()) return;
    if (!core_load()) return;
#ifdef _WIN32
    wchar_t wdir[MAX_PATH];
    DWORD len = GetModuleFileNameW(NULL, wdir, MAX_PATH);
    while (len && wdir[len - 1] != L'\\') len--;
    wdir[len] = 0;
    NgxCommonInfo info;  // (NULL as always without LARECOMP_NGX_LOG=1)
    memset(&info, 0, sizeof info);
    info.log.callback = ngx_log, info.log.min_level = 1, info.log.other_sinks_off = 1;
    const char *lg = getenv("LARECOMP_NGX_LOG");
    NgxResult r = N.init(NGX_APP, wdir, inst, phys, dev, vkGetInstanceProcAddr, vkGetDeviceProcAddr, NGX_VERSION_API, lg && atoi(lg) ? &info : NULL);
#else
    static wchar_t wdata[PATH_MAX];  // (NGX writes there)
    widen(rt_data_root(), wdata, PATH_MAX);
    const char *lg = getenv("LARECOMP_NGX_LOG");
    bool verbose = lg && atoi(lg) != 0;
    NgxCommonInfo info = model_info();
    info.log.callback = ngx_log;
    info.log.min_level = verbose ? 1 : 0;  // (NVSDK_NGX_LOGGING_LEVEL_ON / _OFF)
    info.log.other_sinks_off = !verbose;    // (otherwise NGX writes log files of its own)
    NgxResult r = N.init(NGX_APP, wdata, inst, phys, dev, vkGetInstanceProcAddr, vkGetDeviceProcAddr, NGX_VERSION_API, &info);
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
        void *v = NULL;
        if (p_getp(caps, "DLSSOptimalSettingsCallback", &v)) N.sizes = (PFN_Sizes)v;
    }
    if (vk_dlssg_wanted()) dlssg_init(caps);
    if (!vk_dlaa_wanted()) return;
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
    if (!N.available && !vk_dlaa_file_there(DLSS_SO)) N.why = DLAA_WHY_MODEL;
#define DLSS_MODEL_HINT "is libnvidia-ngx-dlss.so.* in the data folder, or LARECOMP_DLSS_PATH set?"
#endif
#ifdef _WIN32
    if (!missing)  // (said above)
#endif
    LOG("[dlaa] NGX up; DLSS %s%s\n", avail ? "available" : "NOT available (" DLSS_MODEL_HINT ")",
        driver ? "; the driver needs an update" : "");
}

extern unsigned vk_taa_settings_key(void);
extern double vk_taa_top_share(void);  // (exec.c)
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
bool vk_dlss_there(void) { return DLSS_THERE; }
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
    if (G.feat && G.at + 600 < vk_frame_counter()) retire_handle(G.feat, G.used), G.feat = NULL;
    reap();
}

// Dynamic resolution: the mode that takes the widest range of sizes at this output, asked of DLSS once for each output
// size, and that range. Without an answer: half the output to all of it
static void dynamic_range(uint32_t ow, uint32_t oh) {
    if (N.dyn.ow == ow && N.dyn.oh == oh) return;
    N.dyn.ow = ow, N.dyn.oh = oh, N.dyn.mode = NGX_PERFQ_MAXQUALITY;
    N.dyn.w = (ow + 1) / 2, N.dyn.h = (oh + 1) / 2, N.dyn.mw = ow, N.dyn.mh = oh;
    if (!N.params && !NGX_OK(N.alloc_params(&N.params))) { N.params = NULL; return; }
    static const struct { int q; const char *name; } modes[] = {{NGX_PERFQ_MAXQUALITY, "Quality"}, {NGX_PERFQ_BALANCED, "Balanced"}, {NGX_PERFQ_MAXPERF, "Performance"},
                                                                {NGX_PERFQ_ULTRAPERF, "Ultra Performance"}, {NGX_PERFQ_DLAA, "DLAA"}};
    NgxParam *p = N.params;
    bool have = false;
    for (int i = 0; N.sizes && i < 5; i++) {
        unsigned v[6] = {0};
        static const char *const name[6] = {"OutWidth", "OutHeight", "DLSS.Get.Dynamic.Min.Render.Width", "DLSS.Get.Dynamic.Min.Render.Height",
                                            "DLSS.Get.Dynamic.Max.Render.Width", "DLSS.Get.Dynamic.Max.Render.Height"};
        for (int k = 0; k < 6; k++) p_setu(p, name[k], 0);
        p_setu(p, "Width", ow), p_setu(p, "Height", oh), p_seti(p, "PerfQualityValue", modes[i].q), p_seti(p, "RTXValue", 0);
        const NgxResult r = N.sizes(p);
        for (int k = 0; k < 6; k++) p_getu(p, name[k], &v[k]);
        LOG("[dlaa] DLSS %s at %ux%u: %ux%u, from %ux%u to %ux%u (%08x)\n", modes[i].name, ow, oh, v[0], v[1], v[2], v[3], v[4], v[5], (unsigned)r);
        if (!NGX_OK(r) || !v[2] || !v[3] || v[4] <= v[2] || v[5] <= v[3] || v[4] > ow || v[5] > oh) continue;
        if (have && (float)(v[4] - v[2]) <= (float)(N.dyn.mw - N.dyn.w) * 1.01f) continue;  // (the first of those as wide)
        have = true, N.dyn.mode = modes[i].q, N.dyn.w = v[2], N.dyn.h = v[3], N.dyn.mw = v[4], N.dyn.mh = v[5];
    }
}
double vk_dlaa_least_share(void) {
    double w, h;
    output_scale_size(&w, &h);
    if (!N.available || w < 100 || h < 100) return 0.5;
    if (fabs(w - N.dyn.ow) > 4 || fabs(h - N.dyn.oh) > 4) dynamic_range((uint32_t)lround(w), (uint32_t)lround(h));  // (a pixel off in handheld mode)
    return fmax((double)N.dyn.w / N.dyn.ow, (double)N.dyn.h / N.dyn.oh);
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
    // (Dynamic: one feature for the largest size, each frame's own handed over below. NVIDIA's guide asks for it so: a size
    // over the one it was made for makes it take new memory in the middle of a frame)
    const bool dynamic = f->dynamic && !sl;
    if (dynamic) dynamic_range(f->ow, f->oh);
    const uint32_t cw = dynamic ? N.dyn.mw : f->w, ch = dynamic ? N.dyn.mh : f->h;
    if (N.feat[sl] && N.moving[sl] != dynamic) retire(sl);
    if (N.feat[sl] && (N.fw[sl] != cw || N.fh[sl] != ch || N.fow[sl] != f->ow || N.foh[sl] != f->oh)) retire(sl);  // (another size: a new feature)
    if (!N.feat[sl]) {
        p_setu(p, "CreationNodeMask", 1);
        p_setu(p, "VisibilityNodeMask", 1);
        p_setu(p, "Width", cw);
        p_setu(p, "Height", ch);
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
        int mode = dynamic ? N.dyn.mode : f->w >= f->ow ? NGX_PERFQ_DLAA : share > 0.625f ? NGX_PERFQ_MAXQUALITY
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
        N.model[sl] = pr, N.moving[sl] = dynamic, N.fw[sl] = cw, N.fh[sl] = ch, N.fow[sl] = f->ow, N.foh[sl] = f->oh;
        reset = true;
        if (sl) LOG("[dlaa] DLSS feature %d (clothing screen's character) created at %ux%u\n", sl, f->w, f->h);
        else LOG("[dlaa] DLSS feature created at %ux%u -> %ux%u%s (preset %c, %s)\n", cw, ch, f->ow, f->oh, dynamic ? ", Dynamic" : "", pr ? 'A' + (int)pr - 1 : '0',
                 mode == NGX_PERFQ_DLAA ? "DLAA" : mode == NGX_PERFQ_MAXQUALITY ? "DLSS Quality"
                 : mode == NGX_PERFQ_BALANCED ? "DLSS Balanced" : mode == NGX_PERFQ_MAXPERF ? "DLSS Performance"
                 : "DLSS Ultra Performance");
    }
    // (the picture and its depth: images of the shown size, drawn in their top-left w x h - the subrect below)
    NgxResourceVK rc = res_image(f->color_view, f->color, f->color_format, f->cw, f->ch, VK_IMAGE_ASPECT_COLOR_BIT, false);
    NgxResourceVK ro = res_image(f->out_view, f->out, f->out_format, f->ow, f->oh, VK_IMAGE_ASPECT_COLOR_BIT, true);
    NgxResourceVK rz = res_image(f->depth_view, f->depth, f->depth_format, f->cw, f->ch, VK_IMAGE_ASPECT_DEPTH_BIT, false);
    NgxResourceVK rm = res_image(f->mv_view, f->mv, VK_FORMAT_R16G16_SFLOAT, f->iw, f->ih, VK_IMAGE_ASPECT_COLOR_BIT, false);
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

// ================================================================== DLSS Frame Generation
// NGX's feature 11 takes the new picture, that frame's depth, motion and camera, keeps the last ones itself, and makes the
// frames between the two. The parameters' names, the matrices for row vectors and the clip space are as mkw-recomp's
// vk_temporal.c found them to work through NGX alone (adriadam10 and its contributors, MIT licence, the notice in
// framegen_glsl.h); their meaning is documented in the DLSS SDK's nvsdk_ngx_defs_dlssg.h. NVIDIA supports it through its
// Streamline library only, with that library's Reflex and presents; here fg_present.c shows the frames and reflex.c keeps
// Reflex on.
static void dlssg_init(NgxParam *caps) {
    int avail = 0, old = 0, init = 0;
    unsigned most = 0, major = 0, minor = 0;
    if (caps) {
        p_geti(caps, "FrameGeneration.Available", &avail);
        p_geti(caps, "FrameGeneration.NeedsUpdatedDriver", &old);
        p_geti(caps, "FrameGeneration.FeatureInitResult", &init);
        p_getu(caps, "FrameGeneration.MinDriverVersionMajor", &major);
        p_getu(caps, "FrameGeneration.MinDriverVersionMinor", &minor);
        p_getu(caps, "DLSSG.MultiFrameCountMax", &most);
    }
    G.driver_old = old || dlssg_lacks;
    if (avail && !dlssg_lacks) {
        G.most = most < 1 ? 1 : most > 3 ? 3 : (int)most;
        LOG("[dlssg] available: %d frame%s between two of the game's at most\n", G.most, G.most > 1 ? "s" : "");
        return;
    }
    G.why = G.driver_old ? DLAA_WHY_REFUSED : DLSSG_WHY_CARD_OLD, G.why_code = NGX_OK(init) ? 0 : (unsigned)init;
    LOG("[dlssg] not available (NGX's result %08x%s, needs driver %u.%u)\n", (unsigned)init, old ? ", the driver needs an update" : dlssg_lacks ? ", an extension is missing" : "", major, minor);
}

int vk_dlssg_most(void) { return G.stopped ? 0 : G.most; }
int vk_dlssg_card(void) { return G.most; }
bool vk_dlssg_stopped(void) { return G.stopped; }
int vk_dlssg_why(unsigned *code, bool *driver_old) {
    *code = G.why_code, *driver_old = G.driver_old;
    if (G.why) return G.why;
    if (!vk_dlssg_wanted()) return N.why == DLAA_WHY_DX12 || N.why == DLAA_WHY_CARD ? N.why : DLSSG_WHY_NOT_STARTED;
    *code = N.why_code;
    return N.why;  // (NGX itself didn't start)
}

static int dlssg_fail(const char *what, NgxResult r) {
    if (G.feat) retire_handle(G.feat, G.used), G.feat = NULL;
    G.stopped = ++G.bad >= 3;
    LOG("[dlssg] %s failed (%08x)%s\n", what, (unsigned)r, G.stopped ? ": off until the next start" : "");
    return -1;
}

int vk_dlssg_record(VkCommandBuffer cmd, const VkDlssgFrame *f) {
    if (f->count < 1 || f->count > vk_dlssg_most()) return -1;
    if (!G.params && !NGX_OK(N.alloc_params(&G.params))) return dlssg_fail("parameter allocation", 0);
    NgxParam *p = G.params;
    reap();
    // (Dynamic: the depth's and motion's size changes from frame to frame, within images that stay. NVIDIA's guide: a fixed
    // internal size, about the middle of what is drawn, that changes with F1's settings only)
    const double mid = f->dynamic ? (vk_taa_top_share() + output_scale_lowest(f->h, true, g_settings.dyn_lowest)) / 2 : 1;
    const uint32_t rw = f->dynamic ? (uint32_t)(f->w * mid) & ~1u : f->rw, rh = f->dynamic ? (uint32_t)(f->h * mid) & ~1u : f->rh;
    if (G.feat && (G.w != f->w || G.h != f->h || G.rw != rw || G.rh != rh || G.moving != f->dynamic)) retire_handle(G.feat, G.used), G.feat = NULL;
    bool first = !G.feat || f->reset || G.at + 1 != f->frame;
    if (!G.feat) {
        p_setu(p, "CreationNodeMask", 1);
        p_setu(p, "VisibilityNodeMask", 1);
        p_setu(p, "Width", f->w);
        p_setu(p, "Height", f->h);
        p_setu(p, "DLSSG.Width", f->w);
        p_setu(p, "DLSSG.Height", f->h);
        p_setu(p, "DLSSG.BackbufferFormat", (unsigned)VK_FORMAT_R8G8B8A8_UNORM);
        p_setu(p, "DLSSG.InternalWidth", rw);  // (the depth's and the motion's)
        p_setu(p, "DLSSG.InternalHeight", rh);
        p_setu(p, "DLSSG.DynamicResolution", f->dynamic);
        NgxResult r = N.create(cmd, NGX_FEATURE_FRAME_GENERATION, p, &G.feat);
        if (!NGX_OK(r) || !G.feat) {
            G.feat = NULL;
            return dlssg_fail("creation", r);
        }
        G.w = f->w, G.h = f->h, G.rw = rw, G.rh = rh, G.moving = f->dynamic;
        LOG("[dlssg] DLSS Frame Generation at %ux%u, depth and motion %ux%u%s\n", f->w, f->h, rw, rh, f->dynamic ? " (Dynamic)" : "");
    }
    // the camera out of its view x projection, whose clip x, y and w are the view's axes (x and y times the projection's
    // scales) and whose z is a + b / w: the view looks along +z
    const float *m = f->vp;
    float ax[3][3], len[3], t[3], a = 0, pos[3];
    static const int clip[3] = {0, 1, 3};
    for (int k = 0; k < 3; k++) {
        const float *c = m + clip[k];
        len[k] = sqrtf(c[0] * c[0] + c[4] * c[4] + c[8] * c[8]);
        if (!(len[k] > 0)) return dlssg_fail("camera", 0);
        for (int i = 0; i < 3; i++) ax[k][i] = c[i * 4] / len[k];
        t[k] = c[12] / len[k];
    }
    for (int i = 0; i < 3; i++) {
        a += m[i * 4 + 2] * ax[2][i];
        pos[i] = -(t[0] * ax[0][i] + t[1] * ax[1][i] + t[2] * ax[2][i]);
    }
    float sx = len[0] / len[2], sy = len[1] / len[2], b;
    a /= len[2], b = m[14] / len[2] - a * t[2];
    float near_z = a < 1 && b > 0 ? b / (1 - a) : 0.1f, far_z = a < -1e-7f ? -b / a : 100000;
    // (static: NGX is handed their addresses)
    static float v2c[16], c2v[16], c2p[16], p2c[16];
    static const float same[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    memset(v2c, 0, sizeof v2c), memset(c2v, 0, sizeof c2v);
    v2c[0] = sx, v2c[5] = sy, v2c[10] = a, v2c[11] = 1, v2c[14] = b;
    c2v[0] = 1 / sx, c2v[5] = 1 / sy, c2v[11] = 1 / b, c2v[14] = 1, c2v[15] = -a / b;
    memcpy(c2p, f->to_prev, sizeof c2p), memcpy(p2c, f->to_cur, sizeof p2c);
    NgxResourceVK shown = res_image(f->shown.view, f->shown.image, VK_FORMAT_R8G8B8A8_UNORM, f->w, f->h, VK_IMAGE_ASPECT_COLOR_BIT, false);
    NgxResourceVK hudless = res_image(f->hudless.view, f->hudless.image, VK_FORMAT_R8G8B8A8_UNORM, f->w, f->h, VK_IMAGE_ASPECT_COLOR_BIT, false);
    NgxResourceVK depth = res_image(f->depth.view, f->depth.image, VK_FORMAT_R32_SFLOAT, f->iw, f->ih, VK_IMAGE_ASPECT_COLOR_BIT, false);
    NgxResourceVK mv = res_image(f->mv.view, f->mv.image, VK_FORMAT_R16G16_SFLOAT, f->iw, f->ih, VK_IMAGE_ASPECT_COLOR_BIT, false);
    p_setp(p, "DLSSG.Backbuffer", &shown);
    p_setp(p, "DLSSG.HUDLess", f->hudless.image ? &hudless : NULL);
    p_setp(p, "DLSSG.Depth", &depth);
    p_setp(p, "DLSSG.MVecs", &mv);
    static const char *const none[] = {"DLSSG.UI", "DLSSG.UIAlpha", "DLSSG.BidirectionalDistortionField", "DLSSG.OutputReal", "DLSSG.OutputDisableInterpolation"};
    for (int i = 0; i < 5; i++) p_setp(p, none[i], NULL);
    p_setp(p, "DLSSG.CameraViewToClip", v2c);
    p_setp(p, "DLSSG.ClipToCameraView", c2v);
    p_setp(p, "DLSSG.ClipToLensClip", (void *)same);
    p_setp(p, "DLSSG.ClipToPrevClip", c2p);
    p_setp(p, "DLSSG.PrevClipToClip", p2c);
    p_setf(p, "DLSSG.JitterOffsetX", f->jx);
    p_setf(p, "DLSSG.JitterOffsetY", f->jy);
    // (the vectors are in the depth's pixels, and NGX wants pixels. Streamline's guide asks for 1 / width, which Streamline
    // turns into this: handed to NGX as it is, DLSS saw a motion of nothing and bent the picture by guesswork. Against the
    // game's real frame in between, a camera turn at 1080p: an average error of 11.6 with it, 5 to 7 with this)
    p_setf(p, "DLSSG.MvecScaleX", 1);
    p_setf(p, "DLSSG.MvecScaleY", 1);
    p_setf(p, "DLSSG.CameraPinholeOffsetX", 0);
    p_setf(p, "DLSSG.CameraPinholeOffsetY", 0);
    for (int i = 0; i < 3; i++) {
        char k[40];
        snprintf(k, sizeof k, "DLSSG.CameraPos%c", 'X' + i), p_setf(p, k, pos[i]);
        snprintf(k, sizeof k, "DLSSG.CameraRight%c", 'X' + i), p_setf(p, k, ax[0][i]);
        snprintf(k, sizeof k, "DLSSG.CameraUp%c", 'X' + i), p_setf(p, k, ax[1][i]);
        snprintf(k, sizeof k, "DLSSG.CameraFwd%c", 'X' + i), p_setf(p, k, ax[2][i]);
    }
    p_setf(p, "DLSSG.CameraNear", near_z);
    p_setf(p, "DLSSG.CameraFar", far_z);
    p_setf(p, "DLSSG.CameraFOV", 2 * atanf(1 / sy));
    p_setf(p, "DLSSG.CameraAspectRatio", sy / sx);
    p_setu(p, "DLSSG.ColorBuffersHDR", 0);  // (the game's picture is made for a normal display; HDR comes when it is shown)
    p_setu(p, "DLSSG.DepthInverted", 1);
    p_setu(p, "DLSSG.CameraMotionIncluded", 1);
    p_setu(p, "DLSSG.Reset", first);
    static const char *const off[] = {"DLSSG.AutomodeOverrideReset", "DLSSG.NotRenderingGameFrames", "DLSSG.OrthoProjection", "DLSSG.MvecDilated",
                                      "DLSSG.MvecJittered", "DLSSG.MenuDetectionEnabled"};
    for (int i = 0; i < 6; i++) p_setu(p, off[i], 0);
    p_setf(p, "DLSSG.MvecInvalidValue", 65504.0f);  // (the largest a half float holds: never one of ours)
    static const char *const part[] = {"MVecs", "Depth", "Backbuffer", "InputBackbuffer", "HUDLess", "OutputInterpolated", "OutputReal"};
    for (int i = 0; i < 7; i++) {
        char k[64];
        snprintf(k, sizeof k, "DLSSG.%sSubrectBaseX", part[i]), p_setu(p, k, 0);
        snprintf(k, sizeof k, "DLSSG.%sSubrectBaseY", part[i]), p_setu(p, k, 0);
        snprintf(k, sizeof k, "DLSSG.%sSubrectWidth", part[i]), p_setu(p, k, i < 2 ? f->rw : f->w);
        snprintf(k, sizeof k, "DLSSG.%sSubrectHeight", part[i]), p_setu(p, k, i < 2 ? f->rh : f->h);
    }
    p_setull(p, "DLSSG.BackbufferFrameID", f->frame);
    p_setu(p, "DLSSG.MultiFrameCount", (unsigned)f->count);
    G.used = vk_pending_seq(), G.at = f->frame;
    for (int i = 0; i < f->count; i++) {
        NgxResourceVK out = res_image(f->out[i].view, f->out[i].image, VK_FORMAT_R8G8B8A8_UNORM, f->w, f->h, VK_IMAGE_ASPECT_COLOR_BIT, true);
        p_setp(p, "DLSSG.OutputInterpolated", &out);
        p_setu(p, "DLSSG.MultiFrameIndex", (unsigned)i + 1);
        NgxResult r = vk_upscale_fail_test() ? (NgxResult)0xBAD00001u : N.evaluate(cmd, G.feat, p, NULL);
        if (!NGX_OK(r)) return dlssg_fail("evaluation", r);
    }
    static int said;
    if (said < 1) {
        said++;
        LOG("[dlssg] frame %llu: camera at %.2f %.2f %.2f, near %.4f, far %.0f, view %.1f degrees, %.3f wide to high%s\n", (unsigned long long)f->frame,
            pos[0], pos[1], pos[2], near_z, far_z, 2 * atanf(1 / sy) * 57.29578f, sy / sx, first ? ", first" : "");
    }
    G.bad = 0;
    return first ? 0 : 1;
}

#else  // (NGX: Windows and Linux only)
bool vk_dlaa_wanted(void) { return false; }
void vk_dlaa_instance_exts(const char **ext, uint32_t *n, uint32_t max) { (void)ext, (void)n, (void)max; }
void vk_dlaa_device_exts(VkInstance inst, VkPhysicalDevice phys, const VkExtensionProperties *have, uint32_t nhave, const char **ext,
                         uint32_t *n, uint32_t max) {
    (void)inst, (void)phys, (void)have, (void)nhave, (void)ext, (void)n, (void)max;
}
void vk_dlaa_init(VkInstance inst, VkPhysicalDevice phys, VkDevice dev) { (void)inst, (void)phys, (void)dev; }
bool vk_dlaa_available(void) { return false; }
bool vk_dlaa_stopped(void) { return false; }
bool vk_dlss_there(void) { return false; }
int vk_dlaa_why(unsigned *code, bool *driver_old) { *code = 0, *driver_old = false; return DLAA_WHY_NOT_STARTED; }
void vk_dlaa_drop(int sl) { (void)sl; }
void vk_dlaa_idle(bool scene) { (void)scene; }
bool vk_dlaa_record(VkDevice dev, VkCommandBuffer cmd, const VkFsr2Frame *f) { (void)dev, (void)cmd, (void)f; return false; }
double vk_dlaa_least_share(void) { return 0.5; }
bool vk_dlssg_wanted(void) { return false; }
int vk_dlssg_most(void) { return 0; }
int vk_dlssg_card(void) { return 0; }
bool vk_dlssg_stopped(void) { return false; }
int vk_dlssg_why(unsigned *code, bool *driver_old) { *code = 0, *driver_old = false; return DLAA_WHY_CARD; }
int vk_dlssg_record(VkCommandBuffer cmd, const VkDlssgFrame *f) { (void)cmd, (void)f; return -1; }
#endif
