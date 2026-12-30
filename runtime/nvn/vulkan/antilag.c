// AMD Anti-Lag 2 through VK_AMD_anti_lag: see vk_antilag.h.
//
// What it does. As Reflex (reflex.c): the driver waits before the game reads the controller, so that the frame doesn't
// wait behind others for the GPU. The call with stage INPUT is where it may sleep; the call with stage PRESENT and the
// same frame index ties the present to it. The frame rate cap stays ours (maxFPS 0): its wait follows our own schedule.
// The extension has no mark for made frames: inactive while frame generation makes them.
//
//   LARECOMP_ANTI_LAG=0  VK_AMD_anti_lag isn't enabled at all; =1: on whatever the setting says
#include "vk_antilag.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <vulkan/vulkan.h>

#include "../../platform.h"
#include "../../settings.h"
#include "../rqueue.h"
#include "vk.h"
#include "vk_framegen.h"

extern __thread uint64_t g_blocked_ns;  // (kernel.c: this thread's idle time)

static bool ready;
static _Atomic bool quit;

#ifdef VK_AMD_anti_lag
static PFN_vkAntiLagUpdateAMD update;
static _Atomic bool told;          // (the driver was last told: on)
static _Atomic bool logged;        // (the log's last word on it: on)
static _Atomic uint64_t given[16]; // the ids given an INPUT call, by id % 16 (others get no PRESENT)
static _Atomic int due;            // INPUT calls since the last present: with the window minimised or hidden none comes, then no
                                   // more of them (as for Reflex's sleep_due: up to two frames are on their way at any time)
static _Atomic int bare;           // presents since the last INPUT call: see vk_alag_present
#endif

void vk_alag_device(bool enabled) {
    ready = false;
#ifdef VK_AMD_anti_lag
    atomic_store(&told, false);
    if (enabled) update = (PFN_vkAntiLagUpdateAMD)vkGetDeviceProcAddr(g_vk.dev, "vkAntiLagUpdateAMD");
    ready = enabled && update;
#else
    (void)enabled;
#endif
    if (ready) LOG("[antilag] available: VK_AMD_anti_lag\n");
    else LOG("[antilag] not available: %s\n", vk_alag_state() == ALAG_DX12 ? "running on DirectX 12" :
             vk_alag_state() == ALAG_NOT_AMD ? "not an AMD GPU" :
             ENV("LARECOMP_ANTI_LAG") && !atoi(ENV("LARECOMP_ANTI_LAG")) ? "LARECOMP_ANTI_LAG=0" :
#ifdef VK_AMD_anti_lag
             "no VK_AMD_anti_lag in this driver");
#else
             "not in this build's headers");
#endif
}

int vk_alag_state(void) {
    return ready ? ALAG_READY : g_vk.dozen ? ALAG_DX12 : g_vk.props.vendorID != 0x1002 ? ALAG_NOT_AMD : ALAG_OLD_DRIVER;
}

bool vk_alag_on(void) {
    const char *e = ENV("LARECOMP_ANTI_LAG");
    return ready && !atomic_load(&quit) && (e ? atoi(e) != 0 : g_settings.anti_lag != 0) && vk_fg_n() <= 1;
}

#ifdef VK_AMD_anti_lag
static void alag_call(VkAntiLagModeAMD mode, VkAntiLagStageAMD stage, uint64_t id) {  // (id 0: only the mode)
    VkAntiLagPresentationInfoAMD pi = {.sType = VK_STRUCTURE_TYPE_ANTI_LAG_PRESENTATION_INFO_AMD, .stage = stage, .frameIndex = id};
    VkAntiLagDataAMD d = {.sType = VK_STRUCTURE_TYPE_ANTI_LAG_DATA_AMD, .mode = mode, .maxFPS = 0,
                          .pPresentationInfo = id ? &pi : NULL};
    update(g_vk.dev, &d);
}
#endif

void vk_alag_frame_start(uint64_t id) {
#ifdef VK_AMD_anti_lag
    if (!vk_alag_on()) {
        if (!atomic_load(&quit) && atomic_exchange(&told, false)) alag_call(VK_ANTI_LAG_MODE_OFF_AMD, VK_ANTI_LAG_STAGE_INPUT_AMD, 0);
        if (atomic_exchange(&logged, false)) LOG("[antilag] off\n");
        return;
    }
    if (!id || atomic_load(&due) >= 3) return;
    atomic_fetch_add(&due, 1);
    atomic_store(&bare, 0);
    atomic_store(&told, true);
    if (!atomic_exchange(&logged, true)) LOG("[antilag] on: the driver's wait and the frame rate cap come before the game reads the controller\n");
    uint64_t t0 = plat_now_ns();
    rq_watch("Anti-Lag's wait", id);
    alag_call(VK_ANTI_LAG_MODE_ON_AMD, VK_ANTI_LAG_STAGE_INPUT_AMD, id);
    atomic_store(&told, true);  // (again: a present may have switched it off since the line above, before this call)
    rq_watch(NULL, 0);
    g_blocked_ns += plat_now_ns() - t0;
    atomic_store(&given[id % 16], id);
#else
    (void)id;
#endif
}

// Every present, id 0: none of a frame of the game's. An id is marked once: a repeated present (backend_represent), or one of
// a frame that began before it was on, gets none.
// Presents without an INPUT call in between (the start screen after a game, a movie): off at the fourth, until the next INPUT
// call. Mesa 26.2's layer takes one of 8 frames for each present while it is on, whoever it is from, gives them back in the
// INPUT call or when it is switched off, and writes through NULL when none is left (25.3 to 26.1: one for each INPUT call).
void vk_alag_present(uint64_t id) {
#ifdef VK_AMD_anti_lag
    static uint64_t last;
    atomic_store(&due, 0);
    if (!atomic_load(&told) || atomic_load(&quit)) return;
    if (atomic_fetch_add(&bare, 1) >= 3) {
        if (atomic_exchange(&told, false)) alag_call(VK_ANTI_LAG_MODE_OFF_AMD, VK_ANTI_LAG_STAGE_INPUT_AMD, 0);
        return;
    }
    if (!vk_alag_on() || id <= last || atomic_load(&given[id % 16]) != id) return;
    last = id;
    alag_call(VK_ANTI_LAG_MODE_ON_AMD, VK_ANTI_LAG_STAGE_PRESENT_AMD, id);
    atomic_store(&told, true);  // (switched off meanwhile, on the game's thread: the next tick tells it once more)
#else
    (void)id;
#endif
}

void vk_alag_quit(void) { atomic_store(&quit, true); }
