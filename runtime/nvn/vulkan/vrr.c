// Whether the display runs with a variable refresh rate now: see vrr.h.
//
// NVIDIA on Windows: NVAPI, the driver's own nvapi64.dll (the functions' numbers and the structure as in NVIDIA's public
// nvapi.h, MIT licence). It says whether G-SYNC follows the frames on a display at this moment - not whether the display could:
// with G-SYNC for fullscreen only, a window has a fixed rate, and so has one in the background. A question takes 4 ms, up to
// 50 when the driver is busy: on a thread of its own, once a second and only with frame generation on.
//
// AMD on Windows: ADL, the driver's own atiadlxx.dll (functions, structures and flags as in AMD's public ADL SDK, MIT licence).
// It says whether FreeSync is supported and switched on for a display, not whether it works at this moment: "variable" only
// while the game covers the whole display (vrr.h vrr_freesync). Not tried on an AMD card.
//
// Everything else: not known, and it all stays as it was. Vulkan's own answer (VK_EXT_present_timing,
// VkSwapchainTimingPropertiesEXT) can't be used: NVIDIA's driver 621.47 calls the rate fixed with mailbox and fifo while G-SYNC
// follows the frames.
//
//   LARECOMP_VRR=1 / 0 / -1       the answer by hand: variable, fixed, not known; =1,30:0,45:1: another one from that second on
#include <SDL3/SDL.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#endif

#include "../../hle.h"
#include "../../platform.h"
#include "vk.h"
#include "vk_framegen.h"
#include "vrr.h"

SDL_Window *ui_window(void);   // (device.c)
bool ui_window_focused(void);

static _Atomic int state = VRR_UNKNOWN;
int vrr_state(void) { return atomic_load_explicit(&state, memory_order_relaxed); }

static const char *const names[] = {"not known", "fixed", "variable"};
static void set(int s, const char *who) {
    if (atomic_exchange(&state, s) != s) LOG("[vrr] taken as: %s (%s)\n", names[s], who);
}

// ================================================================== Fast run as On, and the display takes too few frames
enum { SLOW_S = 1800 };  // (for half an hour: long enough not to go back and forth)
static _Atomic bool slow, as_on;
static _Atomic uint64_t slow_from, no_image;
static _Atomic int ours;  // (images not given to the display yet)
static _Atomic int swapchains;  // (how many there were)
bool vrr_slow(void) { return atomic_load_explicit(&slow, memory_order_relaxed); }
void vrr_swapchain(bool on) { atomic_store(&as_on, on), atomic_store(&ours, 0), atomic_fetch_add(&swapchains, 1); }
void vrr_image(void) { atomic_fetch_add(&ours, 1); }
// (the display's doing only when it has three or more: it shows one and has the next. A graphics card at its limit keeps them too)
void vrr_no_image(uint64_t ns, int images) { if (images - atomic_load(&ours) >= 3) atomic_fetch_add(&no_image, ns); }
void vrr_give_up(const char *why) {
    atomic_store(&slow_from, plat_now_ns());
    if (!atomic_exchange(&slow, true)) LOG("[vrr] %s: V-Sync Fast doesn't run as On for %d minutes\n", why, SLOW_S / 60);
}
void vrr_shown(uint64_t now, uint64_t held) {
    extern volatile uint32_t g_display_any_mhz;  // (device.c)
    static VrrHeld h;
    atomic_fetch_sub(&ours, 1);
    held += atomic_exchange_explicit(&no_image, 0, memory_order_relaxed);
    if (!atomic_load_explicit(&as_on, memory_order_relaxed) || vrr_slow()) { h = (VrrHeld){0}; return; }
    if (vrr_held_up(&h, now, held, g_display_any_mhz / 1000.0)) vrr_give_up("the display takes too few frames");
}

// ================================================================== the driver
static bool by_hand(uint64_t now) {
    const char *e = ENV("LARECOMP_VRR");
    if (!e) return false;
    static uint64_t from;
    if (!from) from = now;
    int v = atoi(e);
    while ((e = strchr(e, ','))) {
        const char *c = strchr(++e, ':');
        if (c && (now - from) / 1000000000ull >= strtoull(e, NULL, 10)) v = atoi(c + 1);
    }
    set(v > 0 ? VRR_ON : v == 0 ? VRR_FIXED : VRR_UNKNOWN, "LARECOMP_VRR");
    return true;
}

#ifdef _WIN32
// Each driver: is it there with all that is needed; what does it say for the display with that name (is: its monitor too)
typedef struct { uint32_t version, bits, more[4]; } NvVrrInfo;  // (NV_GET_VRR_INFO_V1; bit 0: bIsVRREnabled)
static int (*nv_display_id)(const char *, uint32_t *);
static int (*nv_vrr_info)(uint32_t, NvVrrInfo *);
static bool nv_open(void) {
    HMODULE m = LoadLibraryExW(L"nvapi64.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    void *(*get)(uint32_t) = m ? (void *(*)(uint32_t))(void *)GetProcAddress(m, "nvapi_QueryInterface") : NULL;
    if (!get) return false;
    int (*init)(void) = (int (*)(void))get(0x0150e828);                 // NvAPI_Initialize
    nv_display_id = (int (*)(const char *, uint32_t *))get(0xae457190);  // NvAPI_DISP_GetDisplayIdByDisplayName
    nv_vrr_info = (int (*)(uint32_t, NvVrrInfo *))get(0xdf8fda57);       // NvAPI_Disp_GetVRRInfo (driver 525)
    return init && nv_display_id && nv_vrr_info && !init();
}
static int nv_ask(const char *name, const char *is, bool whole) {
    (void)is, (void)whole;
    NvVrrInfo v = {.version = sizeof v | 1 << 16};
    uint32_t id = 0;
    return nv_display_id(name, &id) || nv_vrr_info(id, &v) ? VRR_UNKNOWN : v.bits & 1 ? VRR_ON : VRR_FIXED;
}

// (AdapterInfo, ADLDisplayInfo with its ADLDisplayID, ADLFreeSyncCap: room for more than its 32 bytes, as its size isn't asked)
typedef struct {
    int size, index;
    char udid[256];
    int bus, device, function, vendor;
    char name[256], display[256];
    int present, exist;
    char path[256], path_ext[256], pnp[256];
    int os_display;
} AdlAdapter;
typedef struct {
    int index, physical_index, adapter, physical_adapter, controller;
    char name[256], maker[256];
    int type, output, connector, mask, value;
} AdlDisplay;
typedef struct { int caps, more[63]; } AdlFreeSync;
_Static_assert(sizeof(AdlAdapter) == 1572 && sizeof(AdlDisplay) == 552, "ADL's structures");
static struct {
    int (*create)(void *(__stdcall *)(int), int, void **);  // ADL2_Main_Control_Create
    int (*destroy)(void *);                                 // ADL2_Main_Control_Destroy
    int (*count)(void *, int *);                            // ADL2_Adapter_NumberOfAdapters_Get
    int (*adapters)(void *, AdlAdapter *, int);             // ADL2_Adapter_AdapterInfo_Get
    int (*displays)(void *, int, int *, AdlDisplay **, int);  // ADL2_Display_DisplayInfo_Get
    int (*caps)(void *, int, int, AdlFreeSync *);           // ADL2_Display_FreeSync_Cap
    int (*state)(void *, int, int, int *, int *, int *, int *);  // ADL2_Display_FreeSyncState_Get
} adl;
static bool amd_open(void) {
    static const char *const names[] = {"ADL2_Main_Control_Create", "ADL2_Main_Control_Destroy", "ADL2_Adapter_NumberOfAdapters_Get",
                                        "ADL2_Adapter_AdapterInfo_Get", "ADL2_Display_DisplayInfo_Get", "ADL2_Display_FreeSync_Cap",
                                        "ADL2_Display_FreeSyncState_Get"};
    HMODULE m = LoadLibraryExW(L"atiadlxx.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!m) return false;
    for (int i = 0; i < (int)(sizeof names / sizeof *names); i++) {
        FARPROC f = GetProcAddress(m, names[i]);
        if (!f) return false;
        memcpy((char *)&adl + (size_t)i * sizeof f, &f, sizeof f);
    }
    return true;
}
static void *__stdcall amd_alloc(int n) { return n > 0 ? calloc(1, (size_t)n) : NULL; }
// ADL's numbers for the display Windows calls name: the adapter with that name (a card has one for each output), and the
// displays connected and showing the desktop through it. Two are clones of each other. False: not one of an AMD card's
enum { CLONES = 4 };
static struct { int adapter, display; } amd_at[CLONES];
static int amd_n;
static void *adl_ctx;
static bool amd_find(const char *name) {
    static void *ctx;
    if (ctx) adl.destroy(ctx), ctx = NULL;
    amd_n = 0;
    int n = 0;
    if (adl.create(amd_alloc, 1, &ctx) || !ctx) { ctx = NULL; return false; }
    adl_ctx = ctx;
    if (adl.count(ctx, &n) || n < 1 || n > 1000) return false;
    AdlAdapter *a = calloc((size_t)n, sizeof *a);
    if (!a || adl.adapters(ctx, a, n * (int)sizeof *a)) n = 0;
    for (int i = 0; i < n; i++) {
        AdlDisplay *d = NULL;
        int nd = 0;
        if (!a[i].present || strncmp(a[i].display, name, sizeof a[i].display)) continue;
        if (!adl.displays(ctx, a[i].index, &nd, &d, 0) && d && nd > 0 && _msize(d) / sizeof *d >= (size_t)nd)
            for (int k = 0; k < nd; k++)
                if ((d[k].value & 3) == 3 && d[k].adapter == a[i].index && amd_n < CLONES)  // (1: connected, 2: mapped)
                    amd_at[amd_n].adapter = a[i].index, amd_at[amd_n++].display = d[k].index;
        free(d);
    }
    free(a);
    return amd_n > 0;
}
static int amd_ask(const char *name, const char *is, bool whole) {
    static char found[192];   // (the display amd_at is for)
    static int with = -1;     // (... and the swapchain it was looked for with)
    static bool worked;       // (it has answered since)
    static int told_caps = -2, told_on, said;
    const int sc = atomic_load(&swapchains);
    if (strcmp(found, is) || !amd_n) {
        // (not one of an AMD card's, or only errors: looked for again when the display or the swapchain is another one)
        if (!strcmp(found, is) && sc == with && !worked) return VRR_UNKNOWN;
        strcpy(found, is), with = sc, worked = false;
        if (!amd_find(name)) return VRR_UNKNOWN;
    }
    int all = -1;
    for (int i = 0; i < amd_n; i++) {
        AdlFreeSync c = {.caps = -1};
        int on = -1, def = 0, lo = 0, hi = 0;
        if (adl.caps(adl_ctx, amd_at[i].adapter, amd_at[i].display, &c) ||
            adl.state(adl_ctx, amd_at[i].adapter, amd_at[i].display, &on, &def, &lo, &hi)) { amd_n = 0; return VRR_UNKNOWN; }
        if ((c.caps != told_caps || on != told_on) && said++ < 20) LOG("[vrr] FreeSync: flags %#x, switched on for %#x\n", c.caps, on);
        told_caps = c.caps, told_on = on;
        worked = true;
        int s = vrr_freesync(c.caps, on, whole);
        all = all < 0 || all == s ? s : VRR_UNKNOWN;
    }
    return all;
}

static _Atomic int told = VRR_UNKNOWN;  // the answer, and above its two bits how often the window's display changed
static _Atomic uint64_t wanted_at;
static HWND hwnd;
// The game covers all of the display (mon) and has the focus
static bool covers(const RECT *mon) {
    RECT r;
    POINT at = {0, 0};
    return GetForegroundWindow() == hwnd && GetClientRect(hwnd, &r) && ClientToScreen(hwnd, &at) && at.x <= mon->left && at.y <= mon->top &&
           at.x + r.right >= mon->right && at.y + r.bottom >= mon->bottom;
}
static int ask_thread(void *arg) {
    const bool amd = arg != NULL;
    // (Proton's nvapi64.dll may know the function and leave every bit 0: that can't be told from a display without G-SYNC)
    if (GetProcAddress(GetModuleHandleA("ntdll.dll"), "wine_get_version")) return 0;
    if (!(amd ? amd_open() : nv_open())) {
        LOG("[vrr] the driver has no answer\n");
        return 0;
    }
    char was[192] = "";
    for (int moves = 0;; SDL_Delay(1000)) {
        if (plat_now_ns() - atomic_load(&wanted_at) > 3000000000ull) continue;  // (frame generation is off)
        MONITORINFOEXA mi = {.cbSize = sizeof mi};
        DISPLAY_DEVICEA dd = {.cb = sizeof dd};
        bool ok = GetMonitorInfoA(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), (MONITORINFO *)&mi);
        char is[192];  // (Windows' name for the output and the monitor on it: either can change alone)
        if (ok) EnumDisplayDevicesA(mi.szDevice, 0, &dd, 1);  // (1: EDD_GET_DEVICE_INTERFACE_NAME)
        snprintf(is, sizeof is, "%s %s", ok ? mi.szDevice : "", dd.DeviceID);
        if (strcmp(is, was)) strcpy(was, is), moves++;
        atomic_store(&told, (!ok ? VRR_UNKNOWN : (amd ? amd_ask : nv_ask)(mi.szDevice, is, covers(&mi.rcMonitor))) | moves << 2);
    }
}
static int ask(uint64_t now) {
    static bool started;
    const bool amd = g_vk.props.vendorID == 0x1002;  // (the card that draws: a laptop's other one isn't asked)
    if (!amd && g_vk.props.vendorID != 0x10de) return VRR_UNKNOWN;
    atomic_store(&wanted_at, now);
    if (!started) {
        started = true;
        hwnd = (HWND)SDL_GetPointerProperty(SDL_GetWindowProperties(ui_window()), SDL_PROP_WINDOW_WIN32_HWND_POINTER, NULL);
        SDL_DetachThread(SDL_CreateThread(ask_thread, "vrr", amd ? (void *)1 : NULL));
    }
    return atomic_load(&told);
}
#else
static int ask(uint64_t now) { (void)now; return VRR_UNKNOWN; }
#endif

void vrr_look(uint64_t now) {
    static uint64_t last;
    static VrrHeard heard;
    static int said = -1, n, moves;
    if (now - last < 1000000000ull) return;
    last = now;
    if (vrr_slow() && now - atomic_load(&slow_from) > SLOW_S * 1000000000ull) atomic_store(&slow, false);
    if (by_hand(now)) return;
    bool focused = ui_window_focused();
    int s = ask(now), m = s >> 2;
    s &= 3;
    if (s != said && n++ < 50) LOG("[vrr] the driver says the display's refresh rate is %s%s\n", names[s], focused ? "" : " (the window is in the background)");
    said = s;
    set(vrr_hear(&heard, s, focused, m != moves), "the driver");
    moves = m;
}
