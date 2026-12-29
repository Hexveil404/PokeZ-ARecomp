// NVIDIA DLAA (DLSS at the scene's own size) for exec.c's temporal anti-aliasing (dlaa.c). Windows with an NVIDIA RTX
// GPU, and nvngx_dlss.dll next to lasrecomp.exe; anywhere else it is simply unavailable.
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <vulkan/vulkan.h>
#include "vk_fsr2.h"  // (VkFsr2Frame: the same inputs)

// NGX is to be brought up: DLSS or DLAA was chosen when the game started, or NVIDIA's file was there (NGX needs its extensions
// at device creation, so F1 can turn DLSS on while playing only then); LARECOMP_DLAA=0 / 1 overrides it
bool vk_dlaa_wanted(void);
// The instance / device extensions NGX asks for, added to ext (n of them so far, room for max)
void vk_dlaa_instance_exts(const char **ext, uint32_t *n, uint32_t max);
void vk_dlaa_device_exts(VkInstance inst, VkPhysicalDevice phys, const VkExtensionProperties *have, uint32_t nhave, const char **ext,
                         uint32_t *n, uint32_t max);
// The driver made no device with them: NGX stays off
void vk_dlaa_no_device(void);
// After the device is made: NGX brought up on it (logged)
void vk_dlaa_init(VkInstance inst, VkPhysicalDevice phys, VkDevice dev);
// NGX is up and DLSS can run on this GPU
bool vk_dlaa_available(void);
// NVIDIA's file for it is there now (nvngx_dlss.dll next to lasrecomp.exe; Linux: DLSS_SO)
bool vk_dlss_there(void);
// Dynamic resolution: the least share of the output's width and height DLSS takes when the size changes from frame to frame
double vk_dlaa_least_share(void);
// Off after three errors in a row, until the upscaling settings change (F1's note says so)
bool vk_dlaa_stopped(void);
// Why it isn't running (F1 says so under the option). *code: DLAA_WHY_DRIVER_DLL, Windows' error loading the driver's
// _nvngx.dll; DLAA_WHY_REFUSED, NGX's result (0: it only says DLSS isn't available). *driver_old: NGX asks for an update
enum {
    DLAA_WHY_NOT_STARTED,  // not asked for at the start: from the next one
    DLAA_WHY_DX12, DLAA_WHY_CARD /* not NVIDIA's */, DLAA_WHY_NO_DRIVER /* no NGX core */, DLAA_WHY_DRIVER_DLL,
    DLAA_WHY_MODEL /* nvngx_dlss.dll (Linux: its .so) was missing or damaged at the start */, DLAA_WHY_REFUSED
};
int vk_dlaa_why(unsigned *code, bool *driver_old);
#ifdef __linux__
// Linux: is NVIDIA's library (either, <name>.<version>) in one of the folders they are looked for in, now?
#define DLSS_SO "libnvidia-ngx-dlss.so"
#define DLSSG_SO "libnvidia-ngx-dlssg.so"
bool vk_dlaa_file_there(const char *name);
#endif
// The caller threw away the command buffer slot's last vk_dlaa_record went into: its feature is made again when needed
void vk_dlaa_drop(int slot);
// Once a frame; scene: DLSS is what resolves the scene now. Lets go of features not in use
void vk_dlaa_idle(bool scene);  // (and of frame generation's, not used for ten seconds)
// Records DLAA into cmd (a command buffer the caller records itself): f->color resolved with its history into f->out
// (f->reactive unused); false: not done (logged)
bool vk_dlaa_record(VkDevice dev, VkCommandBuffer cmd, const VkFsr2Frame *f);

// ---- DLSS Frame Generation, the engine "dlss" of framegen.c: an NVIDIA card that has it (RTX 40 and newer), and
// nvngx_dlssg.dll next to lasrecomp.exe (NVIDIA's file, not ours to ship; Linux: DLSSG_SO, where the model's library is
// looked for. Written without such a card: tried on an RTX 3060, where NGX answers that it isn't supported). It needs NGX up
// at the start as DLAA does, so NGX is brought up for it whenever the file is there: then F1 can turn it on while playing.
// LARECOMP_DLSSG=0: never.
bool vk_dlssg_wanted(void);
int vk_dlssg_most(void);      // how many frames it can make between two of the game's (RTX 40: 1); 0: it doesn't run
int vk_dlssg_card(void);      // the same, also after it stopped
bool vk_dlssg_stopped(void);  // off after three errors in a row, until the game restarts
enum {
    DLSSG_WHY_NOT_STARTED = DLAA_WHY_REFUSED + 1,  // the file wasn't there at the start
    DLSSG_WHY_CARD_OLD                             // NGX runs, but has no frame generation for this card
};
int vk_dlssg_why(unsigned *code, bool *driver_old);  // DLAA_WHY_* (_MODEL: nvngx_dlssg.dll) or one of those
typedef struct { VkImage image; VkImageView view; } VkNgxPic;
typedef struct {
    uint64_t frame;           // the game's frame by its number: a gap starts its history again
    VkNgxPic shown, hudless;  // the new picture, RGBA8; hudless: the same before the HUD, when shown has it (else no image)
    VkNgxPic depth, mv;       // of that frame's scene: R32F as the game has it (1 near, 0 far); RG16F, pixels, to the last frame
    VkNgxPic out[3];          // the frames between the last call's picture and this one, in order, RGBA8 storage images
    int count;
    uint32_t w, h, rw, rh;    // the pictures' size, the depth's and motion's
    uint32_t iw, ih;          // ... the images' those two are the top-left part of
    bool dynamic;             // rw, rh change from frame to frame
    const float *vp;          // the camera, view x projection: [i * 4 + c] is what the position's i adds to clip c
    const float *to_prev, *to_cur;  // this frame's clip space to the last one's and back, laid out the same
    float jx, jy;             // the jitter the scene was drawn with, its pixels
    bool reset;               // nothing before this frame belongs to it
} VkDlssgFrame;
// Records it into cmd (as vk_dlaa_record). 1: out is made. 0: the picture was only taken in, there is none before it that
// belongs to it; cmd must run. Below 0: an error (logged), cmd must not run
int vk_dlssg_record(VkCommandBuffer cmd, const VkDlssgFrame *f);
