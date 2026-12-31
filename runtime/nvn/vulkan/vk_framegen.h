// Frame generation (F1 > Video > Frame generation, the frame_generation setting): between two of the game's frames the
// window shows one or more made ones. fg_present.c: when each frame is shown; framegen.c: the made frames.
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <vulkan/vulkan.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { FG_MAX = 4 };  // (the most frames shown for each of the game's)

// ---- the setting (fg_present.c)
enum { FG_READY, FG_DX12, FG_GPU, FG_DISPLAY, FG_FIXED };
int vk_fg_state(void);        // whether it can work here, or why not (menu.mm)
int vk_fg_most(void);         // the most frames for each of the game's that the display has room for (1: it can't be on)
int vk_fg_want(void);         // frames to show for each of the game's: the setting, as far as the display goes. 1: off
int vk_fg_n(void);            // ... that the swapchain is made for
bool vk_fg_stale(void);       // the two differ: a new swapchain
uint32_t vk_fg_images(void);  // how many window images it wants
uint64_t vk_fg_period(void);  // the least time between two of the game's frames with it, ns (0: no limit; framepace.c)
void vk_fg_rates(double *game, double *shown);  // frames a second over the last half second, for the FPS counter (0: off)

// ---- the device, its swapchain (device.c)
void vk_fg_device(VkQueue second);  // the device is up; second: a queue of its family for the presents, or none
void vk_fg_made_swapchain(void);    // a swapchain is made, for vk_fg_want()
void vk_fg_flush(void);             // everything waiting to be shown is shown now (before the swapchain goes)
void vk_fg_quit(void);
bool vk_fg_lost(void);              // the presenter stopped, the device is lost: no window image comes free any more

// ---- showing them (record.c hands each frame over instead of presenting it)
typedef struct {
    VkSemaphore wait;
    VkSwapchainKHR swapchain;
    uint32_t image;
    VkFence done;               // signalled once the window system is through with this present (0: none, device.c)
    uint64_t id, frame_id;      // VkPresentIdKHR's; Reflex's id of the game's frame
    uint64_t seq;               // the submission that draws it
    uint64_t frame;             // the game's frame by its number (backend_present_now)
    int k, n;                   // the k-th of n shown for this frame of the game's (n - 1: the game's own); n 0: shown at once
} FgPresent;
void vk_fg_push(const FgPresent *p);
void vk_fg_shown(const FgPresent *p, uint64_t at);  // (rec_present_on) it was presented: the counts and LARECOMP_FG_REPORT
VkResult rec_present_on(VkQueue q, const FgPresent *p, bool shared);  // (record.c) the present itself
void vk_fg_queue_lock(void);        // around the submissions, when the presents have no queue of their own
void vk_fg_queue_unlock(void);

// ---- the made frames (framegen.c)
struct NvnTexture;
struct TexBackend;
// The frames between the game's last picture and this one (n - 1 of them, in order), drawn before the window image is
// begun. Returns how many: 0 when there is nothing to go by (the first frame, a cut, a movie)
int vk_fg_make(struct NvnTexture *t, uint64_t frame, int n, struct TexBackend *made[FG_MAX - 1]);
struct TexBackend *vk_fg_scene_of(const struct TexBackend *shown);  // a made frame before the HUD, for HDR (NULL: not one)
// What makes them. DLSS (dlaa.c) needs the scene's depth and motion besides the pictures, and the built-in engine is much
// better with them: exec.c fsr2_copy hands them over while vk_fg_wants_motion, also with the game's own anti-aliasing
bool vk_fg_dlss(int n);             // DLSS makes them when n frames are shown for each of the game's
int vk_fg_engine_now(void);         // what made the last ones, FG_ENGINE_DLSS or _BUILTIN; FG_ENGINE_AUTO: none yet
bool vk_fg_wants_motion(void);
typedef struct {
    uint64_t frame;
    VkImageView depth;              // the scene's, read at once: the top-left w x h
    struct TexBackend *mv, *mv_dlss;  // to the last frame, in pixels, RG16F of w x h: the built-in engine's, read at once, and
                                    // DLSS's, read when the picture is shown
    uint32_t w, h, ow, oh;          // the scene's size, and how much of the shown image it fills
    uint32_t iw, ih;                // the images of mv and mv_dlss, of which it is the top-left part: larger than w x h with
    bool dynamic;                   // Dynamic resolution, where w x h changes from frame to frame
    const float *vp;                // the camera (VkDlssgFrame)
    float to_prev[16], to_cur[16], jx, jy;
    bool reset;
} VkFgMotion;
void vk_fg_motion(const VkFgMotion *m);
// (exec.c) A pane of the HUD, drawn into the shown image in this frame: what it is (the same in every frame), where, in pixels, and
// whether the game shows only that part of it (its scissor)
void vk_fg_hud_pane(uint64_t frame, uint64_t what, const float at[4], bool cut);
VkCommandBuffer vk_fg_cmd(void);    // (exec.c) a secondary command buffer for the engine, begun
double vk_fg_gpu_ms(void);          // GPU time a frame of the game's takes with it, for all its made frames
bool vk_fg_gpu_ok(void);            // the GPU can write the formats it needs
void vk_fg_prepare(void);           // the device is up: its programs are built on a thread of their own (#592)
int vk_fg_programs(void);           // 1: built, 0: not yet (vk_fg_want: off until then), -1: they failed

#ifdef __cplusplus
}
#endif
