// AMD FSR 2 for the Vulkan backend (fsr2.cpp; used by exec.c's temporal anti-aliasing).
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <vulkan/vulkan.h>

#ifdef __cplusplus
extern "C" {
#endif

// One frame: the game's jittered picture (color), its depth, our motion vectors (RG16F, pixels, current -> previous)
// and reactive mask (R8) at the render size w x h, and the output image (a storage image) at ow x oh. The picture and
// depth are images of cw x ch (ow x oh, or more in handheld mode) drawn in their top-left w x h. Images in
// VK_IMAGE_LAYOUT_GENERAL. jx, jy: the jitter the frame was drawn with, in render pixels. (The inputs any temporal
// upscaler takes - FSR 3.1's upscaler, DLSS: the same set; only vk_fsr2_record / vk_fsr2_jitter are FSR 2's own.)
typedef struct {
    VkImage color, depth, mv, reactive, out;
    VkImageView color_view, depth_view, mv_view, reactive_view, out_view;
    VkFormat color_format, depth_format, out_format;
    uint32_t w, h, ow, oh, cw, ch;
    float jx, jy, dt_ms, near_z, fov_y, sharpness;
    bool reset;
    uint32_t mw, mh;  // (XeSS) the motion image's size: w x h, or a column and a row more (exec.c fsr2_copy)
    uint32_t iw, ih;  // the motion and mask images' own size (Dynamic: larger than what they hold)
    bool dynamic;     // the render size follows the load: no feature for each one
    int slot;  // (DLAA) which DLSS feature - history: 0 the scene's, 1 / 2 the clothing screen's character (exec.c pv_resolve)
} VkFsr2Frame;

// Records FSR 2 into cmd (a command buffer the caller records itself, not the recorder's); false: not done (logged)
bool vk_fsr2_record(VkPhysicalDevice phys, VkDevice dev, VkCommandBuffer cmd, const VkFsr2Frame *f);
// The jitter of frame `index` for this render / output width: FSR 2's own Halton sequence, in render pixels
void vk_fsr2_jitter(uint32_t index, uint32_t render_w, uint32_t out_w, float *jx, float *jy);
bool vk_fsr2_stopped(void);  // (off after errors, until the settings change)
void vk_fsr2_destroy(VkDevice dev);  // (its context and images; the next vk_fsr2_record makes them again - so FSR 3.1's and 4's)
// AMD FSR 3.1's upscaler (fsr3.cpp), the same frame. available: its DLL loaded (Windows; built in on Linux) and its
// context hasn't failed (logged; FSR 2 from then on)
bool vk_fsr3_available(void);
// (F1: opened - DLLs that didn't load are tried again, on the thread that uses them)
void vk_fsr3_look_again(void);
// 0: not tried yet, 1: its DLLs are loaded, -1: they didn't load. *error: -1, Windows' error loading the loader (0: a file
// was missing or damaged); else the error its context was refused with (0: none). *stopped: off after failed frames
int vk_fsr3_state(unsigned *error, bool *stopped);
void vk_fsr3_destroy(VkDevice dev);
bool vk_fsr3_record(VkPhysicalDevice phys, VkDevice dev, VkCommandBuffer cmd, const VkFsr2Frame *f);
// AMD FSR 4.1.2 on Linux, through a user-supplied libamd_fidelityfx_upscaler_vk.so (fsr4.cpp, FidelityFX SDK 2.4 ABI);
// the device must expose cooperative matrix and shader float8 (device.c g_vk.fsr4). False: FSR 2/3 stays.
bool vk_fsr4_wanted(void);
bool vk_fsr4_provider(void);
bool vk_fsr4_available(void);
void vk_fsr4_destroy(VkDevice dev);
bool vk_fsr4_record(VkPhysicalDevice phys, VkDevice dev, VkCommandBuffer cmd, const VkFsr2Frame *f);
// (fsr2.cpp, for both) a log line as runtime/rt.h rt_log; an SDK's message as "[tag] error / warning: ..." (the first 50)
void vk_fsr_log(const char *fmt, ...);
// FSR 2's and 3.1's 16-bit shaders (AMD's FFX_HALF permutations): on GPUs of AMD's that have them (device.c, LARECOMP_FSR_FP16)
bool vk_fsr_fp16(void);
void vk_fsr_message(const char *tag, bool error, const wchar_t *m);

#ifdef __cplusplus
}
#endif
