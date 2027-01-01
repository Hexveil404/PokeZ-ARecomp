// Vulkan textures: NVN formats, images, change-detected uploads from guest memory, views and samplers
// (counterpart of the texture half of metal.m and the view helpers of renderer.m).
#include <SDL3/SDL_cpuinfo.h>
#include <SDL3/SDL_filesystem.h>
#include <SDL3/SDL_surface.h>
#include <SDL3/SDL_timer.h>
#include <dirent.h>
#include <float.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "../rqueue.h"
#include "vk.h"
#include "record.h"
#include "../astc.h"
#include "../tex_hash.h"
#include "../renderer.h"
#include "../texpatch.h"
#include "../../settings.h"

// ================================================================== formats
typedef struct { VkFormat vf; uint8_t expand_rgb, alpha_one; } VkFmt;

// DEPTH24_STENCIL8 as itself where the GPU has it for everything the game does with depth (NVIDIA, Intel): half the
// bytes of D32_SFLOAT_S8_UINT (4 instead of 8 per pixel) for every depth test, clear and copy - the game copies its
// full-size depth twice a frame. AMD has no D24S8 attachments: D32S8 there (and on Metal). LARECOMP_VK_D24=0: D32S8.
static VkFormat depth24_stencil8(void) {
    static VkFormat f;
    if (!f) {
        const char *e = ENV("LARECOMP_VK_D24");
        VkFormatProperties p;
        vkGetPhysicalDeviceFormatProperties(g_vk.phys, VK_FORMAT_D24_UNORM_S8_UINT, &p);
        VkFormatFeatureFlags want = VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
                                    VK_FORMAT_FEATURE_TRANSFER_SRC_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT |
                                    VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT;
        bool ok = (p.optimalTilingFeatures & want) == want && !(e && !atoi(e));
        f = ok ? VK_FORMAT_D24_UNORM_S8_UINT : VK_FORMAT_D32_SFLOAT_S8_UINT;
        LOG("[vk] depth24 stencil8: %s\n", ok ? "D24_UNORM_S8_UINT" : "D32_SFLOAT_S8_UINT");
    }
    return f;
}

static VkFmt fmt_of(uint32_t f) {
    switch (f) {
    case 0x01: return (VkFmt){VK_FORMAT_R8_UNORM};
    case 0x02: return (VkFmt){VK_FORMAT_R8_SNORM};
    case 0x03: return (VkFmt){VK_FORMAT_R8_UINT};
    case 0x04: return (VkFmt){VK_FORMAT_R8_SINT};
    case 0x05: return (VkFmt){VK_FORMAT_R16_SFLOAT};
    case 0x06: return (VkFmt){VK_FORMAT_R16_UNORM};
    case 0x07: return (VkFmt){VK_FORMAT_R16_SNORM};
    case 0x08: return (VkFmt){VK_FORMAT_R16_UINT};
    case 0x09: return (VkFmt){VK_FORMAT_R16_SINT};
    case 0x0A: return (VkFmt){VK_FORMAT_R32_SFLOAT};
    case 0x0B: return (VkFmt){VK_FORMAT_R32_UINT};
    case 0x0C: return (VkFmt){VK_FORMAT_R32_SINT};
    case 0x0D: return (VkFmt){VK_FORMAT_R8G8_UNORM};
    case 0x0E: return (VkFmt){VK_FORMAT_R8G8_SNORM};
    case 0x0F: return (VkFmt){VK_FORMAT_R8G8_UINT};
    case 0x10: return (VkFmt){VK_FORMAT_R8G8_SINT};
    case 0x11: return (VkFmt){VK_FORMAT_R16G16_SFLOAT};
    case 0x12: return (VkFmt){VK_FORMAT_R16G16_UNORM};
    case 0x13: return (VkFmt){VK_FORMAT_R16G16_SNORM};
    case 0x14: return (VkFmt){VK_FORMAT_R16G16_UINT};
    case 0x15: return (VkFmt){VK_FORMAT_R16G16_SINT};
    case 0x16: return (VkFmt){VK_FORMAT_R32G32_SFLOAT};
    case 0x17: return (VkFmt){VK_FORMAT_R32G32_UINT};
    case 0x18: return (VkFmt){VK_FORMAT_R32G32_SINT};
    case 0x19: return (VkFmt){VK_FORMAT_R8G8B8A8_UNORM, 1, 1};  // RGB8: expanded on upload
    case 0x25: return (VkFmt){VK_FORMAT_R8G8B8A8_UNORM};
    case 0x26: return (VkFmt){VK_FORMAT_R8G8B8A8_SNORM};
    case 0x27: return (VkFmt){VK_FORMAT_R8G8B8A8_UINT};
    case 0x28: return (VkFmt){VK_FORMAT_R8G8B8A8_SINT};
    case 0x29: return (VkFmt){VK_FORMAT_R16G16B16A16_SFLOAT};
    case 0x2A: return (VkFmt){VK_FORMAT_R16G16B16A16_UNORM};
    case 0x2B: return (VkFmt){VK_FORMAT_R16G16B16A16_SNORM};
    case 0x2C: return (VkFmt){VK_FORMAT_R16G16B16A16_UINT};
    case 0x2D: return (VkFmt){VK_FORMAT_R16G16B16A16_SINT};
    case 0x2E: return (VkFmt){VK_FORMAT_R32G32B32A32_SFLOAT};
    case 0x2F: return (VkFmt){VK_FORMAT_R32G32B32A32_UINT};
    case 0x30: return (VkFmt){VK_FORMAT_R32G32B32A32_SINT};
    case 0x31: return (VkFmt){VK_FORMAT_S8_UINT};
    case 0x32: return (VkFmt){VK_FORMAT_D16_UNORM};
    case 0x33: return (VkFmt){VK_FORMAT_D32_SFLOAT};  // DEPTH24 (as on Metal: no 24-bit depth there)
    case 0x34: return (VkFmt){VK_FORMAT_D32_SFLOAT};
    case 0x35: return (VkFmt){depth24_stencil8()};
    case 0x36: return (VkFmt){VK_FORMAT_D32_SFLOAT_S8_UINT};
    case 0x37: return (VkFmt){VK_FORMAT_R8G8B8A8_SRGB, 0, 1};
    case 0x38: return (VkFmt){VK_FORMAT_R8G8B8A8_SRGB};
    case 0x39: return (VkFmt){VK_FORMAT_R4G4B4A4_UNORM_PACK16};   // Metal ABGR4Unorm
    case 0x3A: return (VkFmt){VK_FORMAT_R5G6B5_UNORM_PACK16};     // Metal B5G6R5Unorm
    case 0x3B: return (VkFmt){VK_FORMAT_R5G5B5A1_UNORM_PACK16};   // Metal A1BGR5Unorm
    case 0x3C: return (VkFmt){VK_FORMAT_R5G6B5_UNORM_PACK16};
    case 0x3D: return (VkFmt){VK_FORMAT_A2B10G10R10_UNORM_PACK32};
    case 0x3E: return (VkFmt){VK_FORMAT_A2B10G10R10_UINT_PACK32};
    case 0x3F: return (VkFmt){VK_FORMAT_B10G11R11_UFLOAT_PACK32};
    case 0x40: return (VkFmt){VK_FORMAT_E5B9G9R9_UFLOAT_PACK32};
    case 0x41: case 0x42: return (VkFmt){VK_FORMAT_BC1_RGBA_UNORM_BLOCK};
    case 0x43: return (VkFmt){VK_FORMAT_BC2_UNORM_BLOCK};
    case 0x44: return (VkFmt){VK_FORMAT_BC3_UNORM_BLOCK};
    case 0x45: case 0x46: return (VkFmt){VK_FORMAT_BC1_RGBA_SRGB_BLOCK};
    case 0x47: return (VkFmt){VK_FORMAT_BC2_SRGB_BLOCK};
    case 0x48: return (VkFmt){VK_FORMAT_BC3_SRGB_BLOCK};
    case 0x49: return (VkFmt){VK_FORMAT_BC4_UNORM_BLOCK};
    case 0x4A: return (VkFmt){VK_FORMAT_BC4_SNORM_BLOCK};
    case 0x4B: return (VkFmt){VK_FORMAT_BC5_UNORM_BLOCK};
    // 0x4C = signed RGTC2; LARECOMP_BC5_UNORM=1 decodes it unsigned (see metal.m / notes/PLAN.md)
    case 0x4C: {
        static int unorm = -1;  // (per texture lookup: getenv scans the environment, notably on Windows)
        if (unorm < 0) unorm = getenv("LARECOMP_BC5_UNORM") != NULL;
        return (VkFmt){unorm ? VK_FORMAT_BC5_UNORM_BLOCK : VK_FORMAT_BC5_SNORM_BLOCK};
    }
    case 0x4D: return (VkFmt){VK_FORMAT_BC7_UNORM_BLOCK};
    case 0x4E: return (VkFmt){VK_FORMAT_BC7_SRGB_BLOCK};
    case 0x4F: return (VkFmt){VK_FORMAT_BC6H_SFLOAT_BLOCK};
    case 0x50: return (VkFmt){VK_FORMAT_BC6H_UFLOAT_BLOCK};
    case 0x6D: return (VkFmt){VK_FORMAT_R8G8B8A8_UNORM, 0, 1};
    case 0x71: return (VkFmt){VK_FORMAT_R16G16B16A16_SFLOAT, 0, 1};
    case 0x76: return (VkFmt){VK_FORMAT_R32G32B32A32_SFLOAT, 0, 1};
    case 0x79: return (VkFmt){VK_FORMAT_ASTC_4x4_UNORM_BLOCK};
    case 0x7A: return (VkFmt){VK_FORMAT_ASTC_5x4_UNORM_BLOCK};
    case 0x7B: return (VkFmt){VK_FORMAT_ASTC_5x5_UNORM_BLOCK};
    case 0x7C: return (VkFmt){VK_FORMAT_ASTC_6x5_UNORM_BLOCK};
    case 0x7D: return (VkFmt){VK_FORMAT_ASTC_6x6_UNORM_BLOCK};
    case 0x7E: return (VkFmt){VK_FORMAT_ASTC_8x5_UNORM_BLOCK};
    case 0x7F: return (VkFmt){VK_FORMAT_ASTC_8x6_UNORM_BLOCK};
    case 0x80: return (VkFmt){VK_FORMAT_ASTC_8x8_UNORM_BLOCK};
    case 0x81: return (VkFmt){VK_FORMAT_ASTC_10x5_UNORM_BLOCK};
    case 0x82: return (VkFmt){VK_FORMAT_ASTC_10x6_UNORM_BLOCK};
    case 0x83: return (VkFmt){VK_FORMAT_ASTC_10x8_UNORM_BLOCK};
    case 0x84: return (VkFmt){VK_FORMAT_ASTC_10x10_UNORM_BLOCK};
    case 0x85: return (VkFmt){VK_FORMAT_ASTC_12x10_UNORM_BLOCK};
    case 0x86: return (VkFmt){VK_FORMAT_ASTC_12x12_UNORM_BLOCK};
    case 0x87: return (VkFmt){VK_FORMAT_ASTC_4x4_SRGB_BLOCK};
    case 0x88: return (VkFmt){VK_FORMAT_ASTC_5x4_SRGB_BLOCK};
    case 0x89: return (VkFmt){VK_FORMAT_ASTC_5x5_SRGB_BLOCK};
    case 0x8A: return (VkFmt){VK_FORMAT_ASTC_6x5_SRGB_BLOCK};
    case 0x8B: return (VkFmt){VK_FORMAT_ASTC_6x6_SRGB_BLOCK};
    case 0x8C: return (VkFmt){VK_FORMAT_ASTC_8x5_SRGB_BLOCK};
    case 0x8D: return (VkFmt){VK_FORMAT_ASTC_8x6_SRGB_BLOCK};
    case 0x8E: return (VkFmt){VK_FORMAT_ASTC_8x8_SRGB_BLOCK};
    case 0x8F: return (VkFmt){VK_FORMAT_ASTC_10x5_SRGB_BLOCK};
    case 0x90: return (VkFmt){VK_FORMAT_ASTC_10x6_SRGB_BLOCK};
    case 0x91: return (VkFmt){VK_FORMAT_ASTC_10x8_SRGB_BLOCK};
    case 0x92: return (VkFmt){VK_FORMAT_ASTC_10x10_SRGB_BLOCK};
    case 0x93: return (VkFmt){VK_FORMAT_ASTC_12x10_SRGB_BLOCK};
    case 0x94: return (VkFmt){VK_FORMAT_ASTC_12x12_SRGB_BLOCK};
    case 0x95: case 0x96: case 0x97: return (VkFmt){VK_FORMAT_R5G5B5A1_UNORM_PACK16};
    case 0x98: return (VkFmt){VK_FORMAT_B8G8R8A8_UNORM, 0, 1};
    case 0x99: return (VkFmt){VK_FORMAT_B8G8R8A8_UNORM};
    case 0x9A: return (VkFmt){VK_FORMAT_B8G8R8A8_SRGB, 0, 1};
    case 0x9B: return (VkFmt){VK_FORMAT_B8G8R8A8_SRGB};
    default: return (VkFmt){VK_FORMAT_R8G8B8A8_UNORM};
    }
}

bool renderer_format_is_depth(uint32_t f) { return f >= 0x31 && f <= 0x36; }
bool renderer_format_has_stencil(uint32_t f) { return f == 0x31 || f == 0x35 || f == 0x36; }
VkFormat vk_format(uint32_t f) { return fmt_of(f).vf; }
bool vk_format_alpha_one(uint32_t f) { return fmt_of(f).alpha_one; }
bool renderer_format_alpha_one(uint32_t f) { return fmt_of(f).alpha_one; }

static VkImageAspectFlags aspect_of(uint32_t f) {
    if (f == 0x31) return VK_IMAGE_ASPECT_STENCIL_BIT;
    if (f == 0x35 || f == 0x36) return VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
    if (renderer_format_is_depth(f)) return VK_IMAGE_ASPECT_DEPTH_BIT;
    return VK_IMAGE_ASPECT_COLOR_BIT;
}

static bool format_supports(VkFormat f, VkFormatFeatureFlags want) {
    VkFormatProperties p;
    vkGetPhysicalDeviceFormatProperties(g_vk.phys, f, &p);
    return (p.optimalTilingFeatures & want) == want;
}

// (shader preparation) the format and aspects an image of this NVN format gets as a render target
// (create_backend_image: a format the device can't sample becomes RGBA8; compressed formats are never targets)
VkFormat vk_image_format(uint32_t nvn, VkImageAspectFlags *aspect) {
    VkFormat vf = vk_format(nvn);
    if (!format_supports(vf, VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT)) vf = VK_FORMAT_R8G8B8A8_UNORM;
    if (aspect) *aspect = renderer_format_is_depth(nvn) ? aspect_of(nvn) : VK_IMAGE_ASPECT_COLOR_BIT;
    return vf;
}

// ================================================================== output resolution / per-frame clears
// Same rules as metal.m (see the comments there).
static float g_rs_x = 1, g_rs_y = 1;   // the render scale: what the frame is drawn at
static float g_al_x = 1, g_al_y = 1;   // the allocation scale: the size of scalable textures (Dynamic: the frame uses a part)
void renderer_get_scale(float *sx, float *sy) { *sx = g_rs_x; *sy = g_rs_y; }
void renderer_set_scale(float sx, float sy) { g_rs_x = sx; g_rs_y = sy; }
void renderer_set_alloc_scale(float ax, float ay) { g_al_x = ax; g_al_y = ay; }
// FSR 2 upscaling (exec.c vk_taa_render_share): the scene is drawn into a part of its images, as with Dynamic, but the
// shown image whole - FSR 2's output and the HUD over it at the full resolution (and what a pass draws with it: exec.c)
static bool g_present_full;
void renderer_set_present_full(bool on) { g_present_full = on; }
bool renderer_present_full(void) { return g_present_full; }
// The part of a scalable texture its contents occupy (Dynamic: the render scale over the allocation scale; 1 otherwise).
void renderer_texture_fraction(NvnTexture *t, float *fx, float *fy) {
    TexBackend *b = t ? (TexBackend *)t->backend : NULL;
    *fx = *fy = 1;
    if (b && b->scalable && b->ax > 0 && b->ay > 0) { *fx = b->sx / b->ax; *fy = b->sy / b->ay; }
}
uint64_t renderer_present_count(void);

// A render target of the screen's height but narrower than it, drawn with the screen's depth: Pokémon Z-A's outfit
// and appearance previews (Outfit & Looks, boutiques, salon) draw the player into a 1600x1080 x 6 array with the
// scene's 1920x1080 depth, a new game's character screens into 960x1080. Left at the game's size next to a scaled depth,
// the pass's area was the smaller of the two - the depth's scaled size - so only the preview's top-left 960x540 (render
// scale 0.5) or 1280x720 (0.667) was drawn and the rest showed old contents (issues #318, #344), and at 4K the player was
// stretched to twice the size, jagged. Scaled like the depth, both have one size again.
// The menu shows it after the scene was upscaled, or without one: with DLSS / FSR it is drawn whole, and takes no jitter
// (exec.c pass_whole, fsr2_scene_pass).
static bool tex_portrait(const NvnTexture *t) {
    return (t->target == 1 || t->target == 4) && (t->height == 1080 || t->height == 720) && t->width * 9 >= t->height * 8 &&
           t->width * 100ull <= t->height * 174ull;
}
static bool tex_scalable(const NvnTexture *t) {
    static int off = -1;  // (per texture lookup: cached)
    if (off < 0) off = getenv("LARECOMP_NO_SCALE") != NULL;
    if (off) return false;
    if (t->samples > 1 || !(t->flags & 8) || t->width < 32 || t->height < 16) return false;
    float a = (float)t->width / (float)t->height;
    if (t->target == 1 && a > 1.74f && a < 1.81f) return true;
    if (tex_portrait(t)) {
        static int nlog;
        if (nlog++ < 4) LOG("[vk] render target %ux%u (%u layers) scaled with the screen (its height)\n", t->width, t->height,
                            t->target == 4 ? t->depth : 1);
        return true;
    }
    return false;
}

// Shadow maps (square depth render targets, also arrays: Pokemon Z-A's cascades are 1024x1024 x 3) keep the game's size
// at any render scale, so their texels get bigger on screen as the image gets sharper: soft, blocky shadow edges at
// 1.5x-4x. F1 > Shadow resolution (shadow_resolution in the ini; LARECOMP_SHADOW_SCALE=<1-4> overrides it): they're
// drawn at that many times the size instead. A change is taken between two frames, and each map made anew at its next
// use (tex_backend), as the screen's targets are at another output resolution. Shaders sample them with normalized coordinates (texel-based reads get the scale like the HD pack's textures:
// renderer_texture_scale), and their passes' viewports follow it as for the scaled targets. A colour target drawn in
// the same pass must have the same size (Z-A's: an 8-bit 1024x1024 x 3 next to the cascades - left as it was, only a
// quarter of the bigger map was drawn), so square render-target arrays of 2-4 layers are scaled too, depth or not.
// Z-A at 4x: 4096x4096 x 3, ~240 MB of GPU memory for the two (15 MB at the game's size); RTX 4060, 1.5x, the shadow
// passes 3.1-3.4 -> 3.7 ms a frame. 1 (the game's size) by default.
static uint8_t g_shadow_res;  // this frame's (0: before the first one)
void renderer_shadow_frame(void) {  // (the present, with the frame's scale)
    static int env = -1;
    if (env < 0) { const char *e = getenv("LARECOMP_SHADOW_SCALE"); env = e ? atoi(e) : 0; }
    int k = env ? env : g_settings.shadow_res;
    g_shadow_res = (uint8_t)(k < 1 ? 1 : k > 4 ? 4 : k);
}
static float tex_shadow_scale(const NvnTexture *t) {
    if (!g_shadow_res) renderer_shadow_frame();
    int k = g_shadow_res;
    if (k == 1 || !(t->flags & 8) || t->samples > 1 || t->width != t->height || t->width < 256 || t->width * k > 8192) return 1;
    bool array = t->target == 4 && t->depth >= 2 && t->depth <= 4;
    if (!array && !(t->target == 1 && renderer_format_is_depth(t->format))) return 1;
    static int nlog;
    if (nlog++ < 12) LOG("[vk] shadow map %s %ux%u (%u layers) drawn at %ux%u\n", renderer_format_is_depth(t->format) ? "depth" : "colour", t->width, t->height, t->target == 4 ? t->depth : 1,
                        t->width * k, t->height * k);
    return (float)k;
}

bool renderer_texture_first_write(NvnTexture *t) {
    TexBackend *b = t ? (TexBackend *)t->backend : NULL;
    extern uint64_t renderer_exec_frame(void);
    uint64_t total_frames = renderer_exec_frame();  // (the frame being translated)
    if (!b || !b->presented || (b->sx == b->sy) || b->touched_frame == total_frames + 1) return false;
    b->touched_frame = total_frames + 1;
    return true;
}

static uint32_t g_level_gen = 1;
void vk_level_change_check(void) {
    extern const char *game_level_name(void);
    static char last[64];
    const char *lv = game_level_name();
    if (strncmp(lv, last, sizeof last - 1) != 0) {
        strlcpy(last, lv, sizeof last);
        if (!strncmp(lv, "TelephoneBox", 12) || ENV("LARECOMP_CLEAR_ALL_LEVELS")) g_level_gen++;
    }
}

// (would the next line's function say so? Without marking it)
bool renderer_texture_frame_first(const TexBackend *b) {
    extern uint64_t renderer_exec_frame(void);
    return b->frame_cleared != renderer_exec_frame() + 1;
}
bool renderer_texture_frame_fresh(NvnTexture *t) {
    TexBackend *b = t ? (TexBackend *)t->backend : NULL;
    extern uint64_t renderer_exec_frame(void);
    uint64_t total_frames = renderer_exec_frame();  // (the frame being translated)
    if (!b || !b->scalable || b->kept || b->frame_cleared == total_frames + 1) return false;
    // LARECOMP_NO_FRAME_CLEAR skips the clear only while the contents cover the whole target: below 1x a frame draws
    // into part of it, and the rest would show what an earlier frame left there (issue #205: the upper part flickered)
    // (Dynamic: the contents cover the whole target only at the factor 1 - its render scale is the allocation's)
    if (g_vk.no_frame_clear && b->sx >= 1.0f && b->sy >= 1.0f && b->sx >= b->ax && b->sy >= b->ay) return false;
    b->frame_cleared = total_frames + 1;
    return true;
}

bool renderer_texture_level_fresh(NvnTexture *t) {
    TexBackend *b = t ? (TexBackend *)t->backend : NULL;
    static int keep = -1;
    if (keep < 0) keep = ENV("LARECOMP_KEEP_TARGETS") != NULL;
    if (!b || keep || b->level_gen == g_level_gen) return false;
    if (!b->scalable || b->kept) { b->level_gen = g_level_gen; return false; }
    bool fresh = b->level_gen != 0;
    b->level_gen = g_level_gen;
    return fresh;
}

void renderer_texture_mark_presented(NvnTexture *t) {
    TexBackend *b = t ? (TexBackend *)t->backend : NULL;
    if (b) b->presented = true;
}

bool renderer_texture_presented(NvnTexture *t) {
    TexBackend *b = t ? (TexBackend *)t->backend : NULL;
    return b && b->presented;
}

void renderer_texture_scale(NvnTexture *t, float *sx, float *sy) {
    TexBackend *b = t ? (TexBackend *)t->backend : NULL;
    if (b && (b->scalable || b->hd || b->shadow_k > 1 || b->text_k)) { *sx = b->sx; *sy = b->sy; }
    else { *sx = 1; *sy = 1; }
}

// ================================================================== images
void vk_image_init_layout(VkCommandBuffer cb, VkImage img, VkImageAspectFlags aspect) {
    VkImageMemoryBarrier2 b = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
                               .srcStageMask = VK_PIPELINE_STAGE_2_NONE, .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                               .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
                               .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL, .image = img,
                               .subresourceRange = {aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS},
                               .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &b};
    rec_CmdPipelineBarrier2(cb, &di);
}

// Images destroyed by the guest are kept until the submissions that may use them have completed.
typedef struct { VkImage img; VmaAllocation mem; VkImageView view; VkBuffer buf; VkDeviceMemory bmem; uint64_t seq; } Dead;
static Dead *dead;
static int ndead, cap_dead;
static void views_forget(TexBackend *b);

void vk_collect_dead(void) {
    uint64_t done = vk_completed_seq();
    int k = 0;
    for (int i = 0; i < ndead; i++) {
        if (dead[i].seq > done) { dead[k++] = dead[i]; continue; }
        if (dead[i].view) vkDestroyImageView(g_vk.dev, dead[i].view, NULL);
        else if (dead[i].buf) { vkDestroyBuffer(g_vk.dev, dead[i].buf, NULL); vkFreeMemory(g_vk.dev, dead[i].bmem, NULL); }
        else vmaDestroyImage(g_vk.vma, dead[i].img, dead[i].mem);
    }
    ndead = k;
}

// The sRGB / UNORM counterpart of a colour format (VK_FORMAT_UNDEFINED: none). (g_vk.lean_usage format lists)
static VkFormat srgb_twin(VkFormat f) {
    switch (f) {
    case VK_FORMAT_R8G8B8A8_UNORM: return VK_FORMAT_R8G8B8A8_SRGB;
    case VK_FORMAT_R8G8B8A8_SRGB: return VK_FORMAT_R8G8B8A8_UNORM;
    case VK_FORMAT_B8G8R8A8_UNORM: return VK_FORMAT_B8G8R8A8_SRGB;
    case VK_FORMAT_B8G8R8A8_SRGB: return VK_FORMAT_B8G8R8A8_UNORM;
    case VK_FORMAT_BC1_RGBA_UNORM_BLOCK: return VK_FORMAT_BC1_RGBA_SRGB_BLOCK;
    case VK_FORMAT_BC1_RGBA_SRGB_BLOCK: return VK_FORMAT_BC1_RGBA_UNORM_BLOCK;
    case VK_FORMAT_BC2_UNORM_BLOCK: return VK_FORMAT_BC2_SRGB_BLOCK;
    case VK_FORMAT_BC2_SRGB_BLOCK: return VK_FORMAT_BC2_UNORM_BLOCK;
    case VK_FORMAT_BC3_UNORM_BLOCK: return VK_FORMAT_BC3_SRGB_BLOCK;
    case VK_FORMAT_BC3_SRGB_BLOCK: return VK_FORMAT_BC3_UNORM_BLOCK;
    case VK_FORMAT_BC7_UNORM_BLOCK: return VK_FORMAT_BC7_SRGB_BLOCK;
    case VK_FORMAT_BC7_SRGB_BLOCK: return VK_FORMAT_BC7_UNORM_BLOCK;
    default:
        if (f >= VK_FORMAT_ASTC_4x4_UNORM_BLOCK && f <= VK_FORMAT_ASTC_12x12_SRGB_BLOCK)  // (UNORM, SRGB alternate)
            return (f - VK_FORMAT_ASTC_4x4_UNORM_BLOCK) & 1 ? f - 1 : f + 1;
        return VK_FORMAT_UNDEFINED;
    }
}

VkFormat vk_view_format(TexBackend *b, VkFormat want) {
    if (!b || !b->nview_fmt || want == b->format) return want;
    for (int i = 0; i < b->nview_fmt; i++) if (b->view_fmt[i] == want) return want;
    static int nlog;
    if (nlog++ < 10) LOG("[vk] lean usage: view format %d of an image of format %d refused (its own instead)\n", want, b->format);
    return b->format;
}

static void create_image(NvnTexture *t, TexBackend *b) {
    VkFmt mf = fmt_of(t->format);
    b->ax = b->scalable ? g_al_x : 1;
    b->ay = b->scalable ? g_al_y : 1;
    b->sx = b->scalable ? g_rs_x : 1;
    b->sy = b->scalable ? g_rs_y : 1;
    uint32_t tw = t->width ? t->width : 1, th = t->height ? t->height : 1;
    if (b->scalable) {
        tw = (uint32_t)lroundf(tw * b->ax); th = (uint32_t)lroundf(th * b->ay);
        if (tw < 1) tw = 1;
        if (th < 1) th = 1;
    }
    if (b->shadow_k > 1) {
        tw = (uint32_t)lroundf(tw * b->shadow_k); th = (uint32_t)lroundf(th * b->shadow_k);
        b->sx = b->sy = b->shadow_k;
    }
    if (b->text_k) tw *= b->text_k, th *= b->text_k, b->sx = b->sy = b->text_k;  // (text_upload)
    VkImageType type = VK_IMAGE_TYPE_2D;
    uint32_t layers = 1, depth = 1;
    switch (t->target) {
    case 0: type = VK_IMAGE_TYPE_1D; th = 1; break;
    case 2: type = VK_IMAGE_TYPE_3D; depth = t->depth ? t->depth : 1; break;
    case 3: type = VK_IMAGE_TYPE_1D; layers = t->height ? t->height : 1; th = 1; break;
    case 4: case 6: layers = t->depth ? t->depth : 1; break;
    case 8: layers = 6; break;
    case 9: layers = t->depth ? t->depth : 6; break;
    default: break;
    }
    uint32_t levels = b->text_k ? 2 : t->levels ? t->levels : 1;
    {   // never more levels than the size allows (scaled targets, odd guest values)
        uint32_t m = 1, sz = tw > th ? tw : th;
        if (depth > sz) sz = depth;
        while (sz > 1) { sz >>= 1; m++; }
        if (levels > m) levels = m;
    }
    uint32_t samples = t->samples > 1 ? t->samples : 1;
    if (samples > 1) levels = 1;
    {   // A depth pyramid drawn at 2x / 4x (scalable, mipmapped, depth): log2(scale) levels more, so the GPU culling's view
        // of it can start that many levels down (vk_view_pyramid) and still have all of the game's. Nothing draws them:
        // they keep the far value they are cleared to below, which hides nothing.
        uint32_t k = vk_pyramid_shift(b);
        if (k && levels > 1 && renderer_format_is_depth(t->format)) {
            uint32_t m = 1, sz = tw > th ? tw : th;
            while (sz > 1) { sz >>= 1; m++; }
            levels = levels + k < m ? levels + k : m;
        }
    }
    VkFormat vf = mf.vf;
    VkFormatFeatureFlags need = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
    b->astc_bw = b->astc_bh = 0;
    if (!format_supports(vf, need)) {
        bool astc = vf >= VK_FORMAT_ASTC_4x4_UNORM_BLOCK && vf <= VK_FORMAT_ASTC_12x12_SRGB_BLOCK;
        const FormatInfo *fi = t->layout.fmt;
        if (astc && fi && fi->bpb == 16) {  // desktop GPUs: decoded on the CPU into an RGBA8 image of the same colour space
            b->astc_bw = fi->bw;
            b->astc_bh = fi->bh;
            b->astc_srgb = t->format >= 0x87;
            vf = b->astc_srgb ? VK_FORMAT_R8G8B8A8_SRGB : VK_FORMAT_R8G8B8A8_UNORM;
        } else {
            static int nlog;
            if (nlog++ < 20) LOG("[vk] format %d (nvn %#x) not supported: RGBA8 instead\n", vf, t->format);
            vf = VK_FORMAT_R8G8B8A8_UNORM;
        }
    }
    bool depthfmt = renderer_format_is_depth(t->format);
    VkImageUsageFlags usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (depthfmt) usage |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    else if (format_supports(vf, VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT)) usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    // (written by a fragment shader by handle: vk_store_image. Every device can store to this format, and do atomics)
    if (vf == VK_FORMAT_R32_UINT && type == VK_IMAGE_TYPE_2D && samples == 1 && maxwell_image_stores) usage |= VK_IMAGE_USAGE_STORAGE_BIT;
    VkImageCreateFlags flags = 0;
    if (!depthfmt) flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;  // format views (NVN texture views, raw sRGB views)
    if (type == VK_IMAGE_TYPE_2D && layers >= 6 && tw == th && samples == 1) flags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    // 3D render targets (Pokémon Z-A's colour grading LUT, one slice per instance): rendered through 2D array views
    if (type == VK_IMAGE_TYPE_3D && (usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)) flags |= VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT;
    // g_vk.lean_usage (integrated GPUs, AMD): colour images may only be viewed as their own format and its sRGB / UNORM
    // twin, listed in a VkImageFormatListCreateInfo (no twin: not mutable at all). Mesa's AMD / Intel drivers keep
    // DCC / CCS compression for such images; with MUTABLE_FORMAT and no list they turn it off. Views in any other
    // format fall back to the image's own (vk_view_format, logged).
    VkImageFormatListCreateInfo fl = {.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO};
    b->nview_fmt = 0;
    if (!depthfmt && g_vk.lean_usage) {
        VkFormat twin = srgb_twin(vf);
        b->view_fmt[0] = vf;
        b->view_fmt[1] = twin;
        b->nview_fmt = twin != VK_FORMAT_UNDEFINED ? 2 : 1;
        if (b->nview_fmt == 1) flags &= ~VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
        else fl.viewFormatCount = 2, fl.pViewFormats = b->view_fmt;
    }
    VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .pNext = fl.viewFormatCount ? &fl : NULL,
                            .flags = flags, .imageType = type, .format = vf,
                            .extent = {tw, th, depth}, .mipLevels = levels, .arrayLayers = layers,
                            .samples = (VkSampleCountFlagBits)samples, .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = usage,
                            .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    // An integrated GPU whose "video memory" is a small carve-out of the RAM (#281: Ryzen 7 5700U, heap 0 = 256 MB,
    // budget 243 MB) got the game's ~4000 textures there anyway: 629 MB in it, 2.5x its budget, and after ~5 min a
    // 6.4 s frame, corrupted draws and device lost. Such a GPU reads system memory the same way (it is all RAM), so
    // there the textures stay within the heap's budget and the rest goes to system memory (VMA picks the next memory
    // type). Only when the largest device-local heap is under 1 GB; LARECOMP_VK_TEX_BUDGET=0 off, =1 on any GPU.
    static int within = -1;
    if (within < 0) {
        const char *e = getenv("LARECOMP_VK_TEX_BUDGET");
        VkPhysicalDeviceMemoryProperties mp;
        vkGetPhysicalDeviceMemoryProperties(g_vk.phys, &mp);
        VkDeviceSize big = 0;
        for (uint32_t h = 0; h < mp.memoryHeapCount; h++)
            if ((mp.memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) && mp.memoryHeaps[h].size > big) big = mp.memoryHeaps[h].size;
        within = e ? atoi(e) != 0
                   : g_vk.props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU && big < (1ull << 30);
        if (within) LOG("[vk] textures kept within the video memory budget (largest device-local heap %llu MB): the rest in system memory\n",
                        (unsigned long long)(big >> 20));
    }
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
                                  .flags = within ? VMA_ALLOCATION_CREATE_WITHIN_BUDGET_BIT : 0};
    VkResult r = vmaCreateImage(g_vk.vma, &ci, &ai, &b->image, &b->mem, NULL);
    if (r != VK_SUCCESS && ai.flags) {  // (over every heap's budget: as before, wherever it fits)
        ai.flags = 0;
        r = vmaCreateImage(g_vk.vma, &ci, &ai, &b->image, &b->mem, NULL);
    }
    if (r != VK_SUCCESS && b->shadow_k > 1) {  // (F1 > Shadow resolution raised with the video memory full: the game's own size)
        LOG("[vk] no memory for a shadow map of %ux%u (%d): drawn at the game's size\n", ci.extent.width, ci.extent.height, r);
        b->shadow_k = 1;
        create_image(t, b);
        return;
    }
    if (r != VK_SUCCESS && b->text_k) {  // (text_upload: the game's letters)
        LOG("[text] no memory for a glyph cache of %ux%u (%d): the game's size\n", ci.extent.width, ci.extent.height, r);
        b->text_k = 0;
        create_image(t, b);
        return;
    }
    if (r != VK_SUCCESS) {
        // (the Vulkan side too: a driver can refuse a format / usage / tiling combination with "out of device memory",
        // issue #45 - a GTX 1060 failing a 1920x1080 image with plenty of memory free)
        LOG("[vk] image creation failed (%d): nvn fmt %#x %ux%ux%u target %u - vk format %d, usage %#x, flags %#x, "
            "%u levels, %u layers, %u samples\n", r, t->format, t->width, t->height, t->depth, t->target, ci.format,
            ci.usage, ci.flags, ci.mipLevels, ci.arrayLayers, (unsigned)ci.samples);
        vk_log_memory("image creation failed");
        ci.format = vf = VK_FORMAT_R8G8B8A8_UNORM;
        ci.pNext = NULL;  // (g_vk.lean_usage: the fallback image is mutable as before, no format list)
        ci.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
        b->nview_fmt = 0;
        ci.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                   VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        ci.flags &= ~VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
        VK_CHECK(vmaCreateImage(g_vk.vma, &ci, &ai, &b->image, &b->mem, NULL));
        depthfmt = false;
    }
    b->format = vf;
    b->view_usage = ci.usage & VK_IMAGE_USAGE_STORAGE_BIT ? ci.usage & ~VK_IMAGE_USAGE_STORAGE_BIT : 0;
    b->width = tw; b->height = th; b->depth = depth; b->layers = layers; b->levels = levels; b->samples = samples;
    b->aspect = depthfmt ? aspect_of(t->format) : VK_IMAGE_ASPECT_COLOR_BIT;
    nvn_slots_changed();
    b->base_type = type == VK_IMAGE_TYPE_1D ? (layers > 1 ? VK_IMAGE_VIEW_TYPE_1D_ARRAY : VK_IMAGE_VIEW_TYPE_1D)
                 : type == VK_IMAGE_TYPE_3D ? VK_IMAGE_VIEW_TYPE_3D
                 : t->target == 8 ? VK_IMAGE_VIEW_TYPE_CUBE : t->target == 9 ? VK_IMAGE_VIEW_TYPE_CUBE_ARRAY
                 : layers > 1 || t->target == 4 || t->target == 6 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
    vk_image_init_layout(vk_upload_cmd(), b->image, b->aspect);
    // New depth / stencil images start zeroed. The game builds its depth pyramid with depth-only copies, so the stencil
    // of those images was never written: whatever the memory held, different per image and per run, then failed or
    // passed the depth-of-field passes' stencil test in patches (flicker that came and went between runs, every other
    // frame, below 1x internal resolution).
    // Scalable colour targets too (as Metal's, metal.m clear_new_target): Dynamic resolution draws into their top-left
    // part only, and the game's blurs sample a few texels past it, where a new image holds whatever its memory held -
    // NaN / infinity in a float target among it, which the bloom chain spreads and keeps (a pure green band down the
    // right edge, issue #205; every window resize reallocates these images). Copies into them write only the contents'
    // part, and with LARECOMP_NO_FRAME_CLEAR the per-frame clear is skipped. LARECOMP_NEW_TARGET_FILL=<r>,<g>,<b>,<a>
    // (test): that colour instead of zeros.
    bool clear_color = !depthfmt && ((b->scalable && (ci.usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)) || b->text_k);
    if (depthfmt || clear_color) {
        VkCommandBuffer cb = vk_upload_cmd();
        VkImageSubresourceRange rg = {b->aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
        if (depthfmt) {
            VkClearDepthStencilValue zero = {0.0f, 0};
            rec_CmdClearDepthStencilImage(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &rg);
            b->blank = (uint8_t)((1u << (layers < 8 ? layers : 8)) - 1), b->blank_val = 0;
            if (levels > 1 && (b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT)) {
                // Levels below 0 of a depth image (Pokémon Z-A's GPU culling tests small / distant objects against coarse
                // levels of its scene depth - a hierarchical-Z pyramid nothing here fills in): its depth is reversed, so
                // 0 is far and hides nothing (1.0 culled the gate, lamp posts and planters). LARECOMP_HIZ_FAR=<value>.
                static float far = -1;
                if (far < 0) far = ENV("LARECOMP_HIZ_FAR") ? (float)atof(ENV("LARECOMP_HIZ_FAR")) : 0.0f;
                if (far != 0) {  // (else they have it from the clear above)
                    VkClearDepthStencilValue fv = {far, 0};
                    VkImageSubresourceRange r1 = {VK_IMAGE_ASPECT_DEPTH_BIT, 1, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
                    vk_full_barrier(cb);
                    rec_CmdClearDepthStencilImage(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, &fv, 1, &r1);
                }
            }
        } else {
            static int fill = -1;
            static VkClearColorValue fc;
            if (fill < 0) {
                const char *e = getenv("LARECOMP_NEW_TARGET_FILL");
                float *c = fc.float32;
                fill = e && sscanf(e, "%f,%f,%f,%f", &c[0], &c[1], &c[2], &c[3]) == 4;
            }
            VkClearColorValue zero = {{0}};
            rec_CmdClearColorImage(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, fill ? &fc : &zero, 1, &rg);
        }
        VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                               .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                               .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT};
        VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
        rec_CmdPipelineBarrier2(cb, &di);
    }
}

static void defer(Dead d) {
    if (ndead == cap_dead) { cap_dead = cap_dead ? cap_dead * 2 : 256; dead = rt_grow(dead, cap_dead * sizeof *dead); }
    d.seq = vk_pending_seq() + VK_DEAD_MARGIN;
    dead[ndead++] = d;
}

void vk_defer_image(VkImage img, VmaAllocation mem) { defer((Dead){.img = img, .mem = mem}); }
void vk_defer_view(VkImageView v) { defer((Dead){.view = v}); }
void vk_defer_buffer(VkBuffer b, VkDeviceMemory m) { defer((Dead){.buf = b, .bmem = m}); }  // (raw memory, not VMA)

void vk_dl_note_upload(void *img, uint32_t w, uint32_t h, uint32_t lv);  // (exec.c: LARECOMP_VK_DEVLOST_TRACE)

static uint32_t level_w(const TexBackend *b, uint32_t lv) { uint32_t v = b->width >> lv; return v ? v : 1; }
static uint32_t level_h(const TexBackend *b, uint32_t lv) { uint32_t v = b->height >> lv; return v ? v : 1; }

static void destroy_image(TexBackend *b) {
    if (b->store) destroy_image(b->store), free(b->store), b->store = NULL;
    views_forget(b);
    if (b->image || b->mem) defer((Dead){.img = b->image, .mem = b->mem});  // (never the same allocation twice)
    b->image = VK_NULL_HANDLE;
    b->mem = VK_NULL_HANDLE;
}

// Live game textures: an in-place reboot (vk_textures_reset) destroys them all. The list holds the backends (ours,
// freed only here) with their textures beside them, not the textures: #70 crashed in it on a texture freed under it,
// its backend pointer garbage (objects.c nvn_texture_exists).
static TexBackend **g_live;
static int g_nlive, g_cap_live;
static void live_add(NvnTexture *t, TexBackend *b) {
    if (g_nlive == g_cap_live) { g_cap_live = g_cap_live ? g_cap_live * 2 : 1024; g_live = rt_grow(g_live, g_cap_live * sizeof *g_live); }
    g_live[g_nlive++] = b;
    b->reg = g_nlive;
    b->owner = t;
}
static void live_remove(TexBackend *b) {
    if (!b->reg) return;
    if (b->reg > g_nlive || g_live[b->reg - 1] != b) {  // (never seen: the list's own bookkeeping broken)
        static int nlog;
        if (nlog++ < 20) LOG("[vk] texture %p: not where the live list says (slot %d of %d) - left in place\n", (void *)b, b->reg, g_nlive);
        b->reg = 0;
        return;
    }
    TexBackend *last = g_live[--g_nlive];
    g_live[b->reg - 1] = last;
    last->reg = b->reg;
    b->reg = 0;
}
int vk_textures_live(void) { return g_nlive; }

static TexBackend *tex_backend(NvnTexture *t) {
    TexBackend *b = t->backend;
    if (b) {
        // output resolution changed: reallocate (not a menu's picture, copied once: it stays as it is until the next copy)
        if (b->scalable && !b->kept && (b->ax != g_al_x || b->ay != g_al_y)) {
            destroy_image(b);
            create_image(t, b);
        }
        if (b->shadow_of != g_shadow_res) {  // F1 > Shadow resolution changed: a shadow map is made anew
            float k = tex_shadow_scale(t);
            b->shadow_of = g_shadow_res;
            if (k != b->shadow_k) {
                destroy_image(b);
                b->shadow_k = k;
                create_image(t, b);
            }
        }
        return b;
    }
    vk_collect_dead();
    b = calloc(1, sizeof *b);
    b->scalable = tex_scalable(t), b->portrait = b->scalable && tex_portrait(t);
    b->shadow_k = tex_shadow_scale(t), b->shadow_of = g_shadow_res;
    create_image(t, b);
    t->backend = b;
    nvn_slots_changed();
    live_add(t, b);
    return b;
}

// A texture that gets a whole copy of a scaled one is made at the scaled size from then on, until data is loaded into it
// (exec.c copy_texture_gpu, copy_buffer_to_texture)
static int g_kept;
int renderer_textures_kept(void) { return g_kept; }
void renderer_texture_keep(NvnTexture *t, bool on) {
    TexBackend *b = tex_backend(t);
    if (b->kept && on) {
        if (b->ax == g_al_x && b->ay == g_al_y) return;  // (else made for another output resolution)
    } else if (b->kept == on || (on && (b->scalable || b->hd || b->shadow_k > 1 || b->levels > 1 || b->layers > 1 || b->samples > 1 || t->target != 1 ||
                                 (b->aspect & ~VK_IMAGE_ASPECT_COLOR_BIT))))
        return;
    g_kept += (int)on - (int)b->kept;
    b->kept = b->scalable = on;
    destroy_image(b);
    create_image(t, b);
}

static void hd_forget(NvnTexture *t);  // (HD texture packs, below)
void backend_texture_destroyed(NvnTexture *t) {
    TexBackend *b = t->backend;
    if (b) {
        extern void vk_alias_texture_destroyed(NvnTexture *t);  // (exec.c copy aliases: a source's contents handed over)
        vk_alias_texture_destroyed(t);
        extern void vk_exec_texture_destroyed(NvnTexture *t);  // (exec.c: bound render targets and snapshots forget it)
        vk_exec_texture_destroyed(t);
        extern void vk_device_texture_destroyed(NvnTexture *t);  // (device.c: the last presented texture)
        vk_device_texture_destroyed(t);
        g_kept -= b->kept;
        hd_forget(t);
        live_remove(b);
        destroy_image(b);
        free(b->pending_rgba);
        free(b);
    }
    t->backend = NULL;
    nvn_slots_changed();
}

// Reboot (device.c backend_reset; GPU idle): every game texture and its views go. A backend whose texture no longer
// exists (or names another backend) is released on its own, its texture not touched.
static void hd_prompts_reset(void), hd_pack_reset(void);
void vk_textures_reset(void) {
    int n = g_nlive, stale = 0;
    hd_prompts_reset();
    hd_pack_reset();
    extern void vk_alias_reset(void);
    extern bool nvn_texture_exists(NvnTexture *t);
    vk_alias_reset();
    while (g_nlive > 0) {
        TexBackend *b = g_live[g_nlive - 1];
        NvnTexture *t = b->owner;
        if (nvn_texture_exists(t) && t->backend == b) { backend_texture_destroyed(t); continue; }
        stale++;
        live_remove(b);
        destroy_image(b);
        free(b->pending_rgba);
        free(b);
    }
    vk_collect_dead();
    LOG("[vk] reboot: %d textures released%s\n", n, stale ? " (some without their texture: see below)" : "");
    if (stale) LOG("[vk] reboot: %d of them belonged to textures already gone (#70)\n", stale);
}


// ================================================================== HD texture packs
// A game texture is known by hash_full of its bytes as the game wrote them (deterministic: the same texture has the
// same name in every run). LARECOMP_TEX_DUMP=1 (or setting tex_dump) saves each 2D colour texture the game uploads, as
// it decodes (BCn / ASTC through the GPU), to textures/dump/<hash>.png - feed those to an upscaler (tools/za/
// upscale_textures.py) and put the results in textures/hd/<hash>.png: such a texture is then drawn from that image
// instead (any size; RGBA8, mipmaps made here), the shaders told its size over the game's as for render targets at the
// internal resolution (texel fetches and size queries stay in the game's units). Textures the game rewrites go back to
// its own data. Setting tex_hd = 0 / LARECOMP_TEX_HD=0: packs off; F1 > Textures switches them while playing.
// A pack texture can also be <hash>.dds (BC7 / BC1 / BC3, or BC4 / BC5 for the UI's one and two channel shapes, with its
// mip levels, as tools/za/hd_pack.py makes them): smaller in GPU memory and quicker to load than a PNG, and preferred
// when both are there. A BC4 / BC5 one has the game texture's own channels: the view's swizzle (white + the shape as
// alpha, for most of the UI) applies to it as to the game's.
// The same way, whatever the HD setting: the game's own button icons relabelled for the prompts' style
// (textures/prompts/<style>, runtime/hle/pl.c pl_prompt_set; made by tools/za/prompt_textures.py), ahead of the pack.
static int hd_on = -1, hd_dump = -1;
// sorted hashes of <dir>/**/*.png, *.dds; f[i]: the folder (fold[f[i]]) the texture h[i] is in. Subfolders count,
// four deep: a pack unzipped as it was downloaded sits in a folder of its own (textures/hd/<pack>/...), and was
// silently ignored (#139: "turning it on nothing changes")
typedef struct { uint64_t *h; uint16_t *f; int n; char dir[48]; char (*fold)[400]; int nfold; } HdSet;
static HdSet hd_sets[2];  // [0] button prompts, [1] HD pack
static int hd_cmp(const void *a, const void *b) { uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b; return x < y ? -1 : x > y; }
typedef struct { uint64_t h; uint16_t f; } HdEnt;
static int hd_ent_cmp(const void *a, const void *b) {
    const HdEnt *x = a, *y = b;
    return x->h != y->h ? (x->h < y->h ? -1 : 1) : (x->f > y->f) - (x->f < y->f);  // (a hash in two folders: the first found)
}

static void hd_scan_dir(HdSet *s, const char *dir, int depth, HdEnt **e, int *cap) {
    DIR *d = opendir(dir);
    if (!d) return;
    if (s->nfold >= 4096) { closedir(d); return; }
    s->fold = rt_grow(s->fold, (s->nfold + 1) * sizeof *s->fold);
    uint16_t me = (uint16_t)s->nfold++;
    snprintf(s->fold[me], sizeof s->fold[me], "%s", dir);
    char (*sub)[400] = malloc(64 * sizeof *sub);  // (heap: the render thread's stack is small)
    int nsub = 0;
    // textures/hd/made, the pack made on this PC (tools/za/hd_pack.py), comes after the player's own: for a texture in
    // two folders the first one found is used, and by name it stood before most (textures/hd/MyPack)
    const bool made = depth == 0 && s == &hd_sets[1];
    bool last = false;
    for (struct dirent *de; (de = readdir(d));) {
        unsigned long long h;
        char ext[8] = "";
        if (strlen(de->d_name) == 20 && sscanf(de->d_name, "%16llx.%4s", &h, ext) == 2 && (!strcmp(ext, "png") || !strcmp(ext, "dds"))) {
            if (s->n == *cap) { *cap = *cap ? *cap * 2 : 1024; *e = realloc(*e, *cap * sizeof **e); }
            (*e)[s->n++] = (HdEnt){h, me};
            continue;
        }
        if (made && !strcasecmp(de->d_name, "made")) { last = true; continue; }
        if (!sub || de->d_name[0] == '.' || depth >= 4 || nsub == 64) continue;
        char p[400];
        struct stat st;
        if (snprintf(p, sizeof p, "%s/%s", dir, de->d_name) < (int)sizeof p && !stat(p, &st) && S_ISDIR(st.st_mode))
            snprintf(sub[nsub++], sizeof sub[0], "%s", p);
    }
    closedir(d);
    for (int i = 0; i < nsub; i++) hd_scan_dir(s, sub[i], depth + 1, e, cap);
    free(sub);
    char p[400];
    if (last && snprintf(p, sizeof p, "%s/made", dir) < (int)sizeof p) hd_scan_dir(s, p, depth + 1, e, cap);
}

static void hd_scan(HdSet *s, const char *dir) {
    snprintf(s->dir, sizeof s->dir, "%s", dir);
    free(s->h), free(s->f), free(s->fold);
    s->h = NULL, s->f = NULL, s->fold = NULL, s->n = s->nfold = 0;
    HdEnt *e = NULL;
    int cap = 0;
    hd_scan_dir(s, dir, 0, &e, &cap);
    if (!s->n) { free(e); return; }
    qsort(e, s->n, sizeof *e, hd_ent_cmp);
    s->h = malloc(s->n * sizeof *s->h), s->f = malloc(s->n * sizeof *s->f);
    int k = 0;  // (a texture there as both .png and .dds, or in two folders: once)
    for (int i = 0; i < s->n; i++)
        if (!k || e[i].h != s->h[k - 1]) s->h[k] = e[i].h, s->f[k] = e[i].f, k++;
    free(e);
    s->n = k;
    LOG("[tex] %d textures in %s (%d folders)\n", s->n, dir, s->nfold);
}

// The folder pack texture h is in (hd_find's set)
static const char *hd_folder(const HdSet *s, uint64_t h) {
    const uint64_t *p = bsearch(&h, s->h, s->n, sizeof h, hd_cmp);
    return p ? s->fold[s->f[p - s->h]] : s->dir;
}

static bool hd_prompts_ready;  // (hd_sets[0] scanned for this boot's set; vk_textures_reset clears it)
static char hd_prompts_set[16];  // (the set hd_sets[0] holds: "" none; prompts_switch changes it while playing)
static void hd_init(void) {
    if (!hd_prompts_ready) {
        // The set is the one this boot chose: going back to the start screen (F1) and picking another reboots the
        // game in this process - the previous set's textures stayed (the PlayStation icons after choosing Xbox)
        hd_prompts_ready = true;
        extern const char *pl_prompt_set(void);
        const char *set = pl_prompt_set();
        char dir[48];
        snprintf(dir, sizeof dir, "textures/prompts/%s", set ? set : "");
        snprintf(hd_prompts_set, sizeof hd_prompts_set, "%s", set ? set : "");
        if (set) hd_scan(&hd_sets[0], dir);
    }
    if (hd_on >= 0) return;
    const char *e = ENV("LARECOMP_TEX_HD");
    hd_on = e ? atoi(e) != 0 : g_settings.tex_hd;
    e = ENV("LARECOMP_TEX_DUMP");
    hd_dump = e ? atoi(e) != 0 : g_settings.tex_dump;
    if (hd_dump) { SDL_CreateDirectory("textures"); SDL_CreateDirectory("textures/dump"); }
    if (hd_on) hd_scan(&hd_sets[1], "textures/hd");
}

// (F1: the textures the HD pack has; 0: none installed, -1: not looked for yet)
int vk_tex_hd_count(void) { return hd_on > 0 ? hd_sets[1].n : -1; }

static const HdSet *hd_find(uint64_t h) {
    for (int i = 0; i < (hd_on > 0 ? 2 : 1); i++)
        if (hd_sets[i].n && bsearch(&h, hd_sets[i].h, hd_sets[i].n, sizeof h, hd_cmp)) return &hd_sets[i];
    return NULL;
}
static bool hd_has(uint64_t h) { return hd_find(h) != NULL; }
// Reboot: the button prompt set is chosen again (runtime/hle/pl.c pl_reset) and scanned again at first use
static void hd_prompts_reset(void) {
    HdSet *s = &hd_sets[0];
    free(s->h), free(s->f), free(s->fold);
    memset(s, 0, sizeof *s);
    hd_prompts_ready = false;
    hd_prompts_set[0] = 0;
}
// Reboot: textures/hd is looked through again at the first texture - the start screen can make or remove a pack
// (runtime/ui/launcher_hdpack.h). The reader's queue has its own copies of the folders' names
static void hdc_reset(void);
static void hd_pack_reset(void) {
    hdc_reset();
    HdSet *s = &hd_sets[1];
    free(s->h), free(s->f), free(s->fold);
    memset(s, 0, sizeof *s);
    hd_on = -1;
}
static bool hd_prompt_listed(uint64_t h) { return hd_sets[0].n && bsearch(&h, hd_sets[0].h, hd_sets[0].n, sizeof h, hd_cmp); }

// plain 2D colour textures the game fills from the CPU (not render targets, video frames or linear / changing ones)
static bool hd_candidate(const NvnTexture *t, const TexBackend *b) {
    return (t->target == 1 || t->target == 5) && !b->scalable && !b->gpu_owned && !b->dynamic && !b->pending_rgba &&
           b->aspect == VK_IMAGE_ASPECT_COLOR_BIT && b->depth == 1 && b->layers == 1 && b->samples == 1 &&
           t->width >= 16 && t->height >= 16 && !(t->flags & 0x10);
}

// A pack texture's data as read from its file (any thread): a .dds's block-compressed levels as they are in the file
// (buf + off, total bytes), or a .png's RGBA8 pixels, tightly packed (png: mip levels made on the GPU)
typedef struct { uint8_t *buf; uint64_t off, total; uint32_t w, h, levels, bpb; VkFormat vf; bool png; } HdData;

// A .dds pack texture: block-compressed, every mip level in the file (DX10 header: BC7 / BC1 / BC3, sRGB or not, BC4 /
// BC5; or the legacy DXT1 / DXT5 / ATI1 / ATI2 codes). False: no such file (quietly), or not one we can use (logged)
static bool hd_read_dds(const char *path, HdData *o) {
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *d = len > 148 ? malloc(len) : NULL;
    bool ok = d && fread(d, 1, len, f) == (size_t)len && !memcmp(d, "DDS ", 4);
    fclose(f);
    if (!ok) { free(d); LOG("[tex] %s: not a DDS file\n", path); return false; }
    uint32_t hh, w, levels, fourcc, dxgi = 0;
    memcpy(&hh, d + 12, 4);
    memcpy(&w, d + 16, 4);
    memcpy(&levels, d + 28, 4);
    memcpy(&fourcc, d + 84, 4);
    size_t off = 128;
    if (!memcmp(&fourcc, "DX10", 4)) { memcpy(&dxgi, d + 128, 4); off = 148; }
    else if (!memcmp(&fourcc, "DXT1", 4)) dxgi = 71;
    else if (!memcmp(&fourcc, "DXT5", 4)) dxgi = 77;
    else if (!memcmp(&fourcc, "ATI1", 4) || !memcmp(&fourcc, "BC4U", 4)) dxgi = 80;
    else if (!memcmp(&fourcc, "ATI2", 4) || !memcmp(&fourcc, "BC5U", 4)) dxgi = 83;
    VkFormat vf;
    uint32_t bpb = 16;
    switch (dxgi) {
    case 98: vf = VK_FORMAT_BC7_UNORM_BLOCK; break;
    case 99: vf = VK_FORMAT_BC7_SRGB_BLOCK; break;
    case 71: vf = VK_FORMAT_BC1_RGBA_UNORM_BLOCK; bpb = 8; break;
    case 72: vf = VK_FORMAT_BC1_RGBA_SRGB_BLOCK; bpb = 8; break;
    case 77: vf = VK_FORMAT_BC3_UNORM_BLOCK; break;
    case 78: vf = VK_FORMAT_BC3_SRGB_BLOCK; break;
    case 80: vf = VK_FORMAT_BC4_UNORM_BLOCK; bpb = 8; break;
    case 83: vf = VK_FORMAT_BC5_UNORM_BLOCK; break;
    default: free(d); LOG("[tex] %s: unsupported DDS format %u\n", path, dxgi); return false;
    }
    if (!levels) levels = 1;
    if (!w || !hh || w > 16384 || hh > 16384) { free(d); LOG("[tex] %s: %u x %u is no size for a texture\n", path, w, hh); return false; }
    uint32_t most = 1;
    while (w >> most || hh >> most) most++;
    if (levels > most) levels = most;  // (more than the size has: a damaged header)
    uint64_t total = 0;
    for (uint32_t lv = 0; lv < levels; lv++) {
        uint32_t lw = w >> lv ? w >> lv : 1, lh = hh >> lv ? hh >> lv : 1;
        total += (uint64_t)((lw + 3) / 4) * ((lh + 3) / 4) * bpb;
    }
    if (off + total > (uint64_t)len) { free(d); LOG("[tex] %s: truncated\n", path); return false; }
    *o = (HdData){.buf = d, .off = off, .total = total, .w = w, .h = hh, .levels = levels, .bpb = bpb, .vf = vf};
    return true;
}

static bool hd_read_png(const char *path, HdData *o) {
    SDL_Surface *s0 = SDL_LoadPNG(path);
    if (!s0) { LOG("[tex] %s: %s\n", path, SDL_GetError()); return false; }
    SDL_Surface *s = SDL_ConvertSurface(s0, SDL_PIXELFORMAT_ABGR8888);  // (R, G, B, A bytes)
    SDL_DestroySurface(s0);
    if (!s) return false;
    uint32_t w = (uint32_t)s->w, hh = (uint32_t)s->h;
    uint8_t *px = malloc((uint64_t)w * hh * 4);
    if (px) for (uint32_t y = 0; y < hh; y++) memcpy(px + (uint64_t)y * w * 4, (const uint8_t *)s->pixels + (uint64_t)y * s->pitch, (size_t)w * 4);
    SDL_DestroySurface(s);
    if (!px) return false;
    *o = (HdData){.buf = px, .total = (uint64_t)w * hh * 4, .w = w, .h = hh, .levels = 1, .png = true};
    return true;
}

// <folder>/<hash>.dds, else <folder>/<hash>.png (a .dds is preferred when both are there)
static bool hd_read(uint64_t h, const char *folder, HdData *o) {
    char path[440];
    snprintf(path, sizeof path, "%s/%016llx.dds", folder, (unsigned long long)h);
    if (hd_read_dds(path, o)) return true;
    snprintf(path, sizeof path, "%s/%016llx.png", folder, (unsigned long long)h);
    return hd_read_png(path, o);
}

// The texture drawn from the pack's image from now on (the uploading thread: it records the upload)
static bool hd_apply(NvnTexture *t, TexBackend *b, uint64_t h, const HdData *d) {
    uint32_t w = d->w, hh = d->h, levels = d->levels;
    VkFormat vf = d->vf;
    if (!d->png) {  // sRGB or not as the game's own texture (the same bytes can be both: one file for the two)
        static const VkFormat pair[][2] = {{VK_FORMAT_BC7_UNORM_BLOCK, VK_FORMAT_BC7_SRGB_BLOCK},
                                           {VK_FORMAT_BC1_RGBA_UNORM_BLOCK, VK_FORMAT_BC1_RGBA_SRGB_BLOCK},
                                           {VK_FORMAT_BC3_UNORM_BLOCK, VK_FORMAT_BC3_SRGB_BLOCK}};
        for (int i = 0; i < 3; i++)
            if (vf == pair[i][0] || vf == pair[i][1]) { vf = pair[i][vk_format_is_srgb(fmt_of(t->format).vf)]; break; }
    }
    if (d->png) {
        levels = 1;
        for (uint32_t m = w > hh ? w : hh; m > 1; m >>= 1) levels++;
        vf = vk_format_is_srgb(b->format) ? VK_FORMAT_R8G8B8A8_SRGB : VK_FORMAT_R8G8B8A8_UNORM;
    }
    VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT,
                            .imageType = VK_IMAGE_TYPE_2D, .format = vf, .extent = {w, hh, 1}, .mipLevels = levels,
                            .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
                            .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                            .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    VkImage img;
    VmaAllocation mem;
    if (vmaCreateImage(g_vk.vma, &ci, &ai, &img, &mem, NULL) != VK_SUCCESS) return false;
    destroy_image(b);
    b->image = img, b->mem = mem, b->format = vf;
    b->width = w, b->height = hh, b->depth = 1, b->layers = 1, b->levels = levels, b->samples = 1;
    b->aspect = VK_IMAGE_ASPECT_COLOR_BIT, b->base_type = VK_IMAGE_VIEW_TYPE_2D, b->astc_bw = b->astc_bh = 0;
    nvn_slots_changed();
    b->hd = true, b->sx = (float)w / (float)t->width, b->sy = (float)hh / (float)t->height;
    VkCommandBuffer cb = vk_upload_cmd();
    vk_image_init_layout(cb, img, VK_IMAGE_ASPECT_COLOR_BIT);
    VkSpan sp = vk_transient(d->total, 16);
    memcpy(sp.ptr, d->buf + d->off, d->total);
    VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
                           .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                           .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
    if (d->png) {
        VkBufferImageCopy rg = {.bufferOffset = sp.off, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {w, hh, 1}};
        rec_CmdCopyBufferToImage(cb, sp.buf, img, VK_IMAGE_LAYOUT_GENERAL, 1, &rg);
        for (uint32_t lv = 1; lv < levels; lv++) {  // each level a linear downsample of the one above
            rec_CmdPipelineBarrier2(cb, &di);
            int32_t sw = (int32_t)level_w(b, lv - 1), sh = (int32_t)level_h(b, lv - 1);
            VkImageBlit bl = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, lv - 1, 0, 1}, .srcOffsets = {{0, 0, 0}, {sw, sh, 1}},
                              .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, lv, 0, 1},
                              .dstOffsets = {{0, 0, 0}, {(int32_t)level_w(b, lv), (int32_t)level_h(b, lv), 1}}};
            rec_CmdBlitImage(cb, img, VK_IMAGE_LAYOUT_GENERAL, img, VK_IMAGE_LAYOUT_GENERAL, 1, &bl, VK_FILTER_LINEAR);
        }
    } else {
        uint64_t at = 0;
        for (uint32_t lv = 0; lv < levels; lv++) {
            uint32_t lw = w >> lv ? w >> lv : 1, lh = hh >> lv ? hh >> lv : 1;
            VkBufferImageCopy rg = {.bufferOffset = sp.off + at, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, lv, 0, 1},
                                    .imageExtent = {lw, lh, 1}};
            rec_CmdCopyBufferToImage(cb, sp.buf, img, VK_IMAGE_LAYOUT_GENERAL, 1, &rg);
            at += (uint64_t)((lw + 3) / 4) * ((lh + 3) / 4) * d->bpb;
        }
    }
    rec_CmdPipelineBarrier2(cb, &di);
    static int n;
    if (n++ < 20) LOG("[tex] HD %016llx: %ux%u (%u levels) for %ux%u\n", (unsigned long long)h, w, hh, levels, t->width, t->height);
    return true;
}

// Read and applied at once, on the uploading thread (the button prompts; LARECOMP_TEX_HD_ASYNC=0: the pack too)
static bool hd_replace(NvnTexture *t, TexBackend *b, uint64_t h) {
    HdData d;
    if (!hd_read(h, hd_folder(hd_find(h), h), &d)) return false;
    bool ok = hd_apply(t, b, h, &d);
    free(d.buf);
    return ok;
}

// ---- the pack's textures read in the background
// Reading a pack texture's file on the uploading (render) thread stopped the frame until it was read: ~85 ms for a
// group of them as a scene loads, longer when Windows had to read them from the disk. Two worker threads read them
// now; until a texture's image is read the game's own is drawn, and it switches to the pack's between two frames once
// read (hd_pending_process, from the present) - a few frames later. The images read are kept in memory up to the
// setting tex_hd_cache_mb (F1 > Textures > HD texture memory; 0: none), the ones used longest ago let go first: the
// game frees and loads the same textures again and again (a menu, a battle, an area), and a texture whose image is
// kept switches at its upload, as before, with no file read. LARECOMP_TEX_HD_ASYNC=0: read at the upload, as before.
enum { HDC_NONE, HDC_QUEUED, HDC_READY, HDC_FAILED };
// One per pack texture asked for (open addressing by hash; a slot stays its hash's once taken, its image comes and
// goes). key 0 can't be told from an empty slot: such a hash is read at the upload.
typedef struct { uint64_t h; int state; HdData d; uint64_t last_use, req_ns; } HdCacheEnt;
static HdCacheEnt *hdc;
static uint32_t hdc_cap, hdc_used;
static uint64_t hdc_bytes;  // the images held (READY)
static uint32_t hdc_gen;    // (one more at each hdc_reset: an image asked for before it is let go when read)
typedef struct { uint64_t h; uint32_t gen; char folder[400]; } HdReq;
#define HDQ_CAP 1024
static HdReq hdq[HDQ_CAP];
static uint32_t hdq_head, hdq_n;
static pthread_mutex_t hdc_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t hdq_cv = PTHREAD_COND_INITIALIZER;
typedef struct { NvnTexture *t; uint64_t h, since_frame; } HdWait;
static HdWait hd_wait[4096];  // textures drawn from the game's image until their pack image is read
static int hd_wait_n;
// (the "[hdload]" line a minute) images read: count, bytes, ms from request to read (sum, longest); drawn from memory at
// the upload; switched after waiting, frames waited (sum, longest); unreadable; no longer needed when read
static uint64_t hds_read, hds_read_bytes, hds_read_ms, hds_read_max, hds_hits, hds_waited, hds_wait_frames, hds_wait_max;
static uint64_t hds_failed, hds_dropped;

static int hd_async(void) {
    static int on = -1;
    if (on < 0) { const char *e = ENV("LARECOMP_TEX_HD_ASYNC"); on = !e || atoi(e) != 0; }
    return on;
}
static HdCacheEnt *hdc_get(uint64_t h, bool add) {  // (hdc_lock held)
    if (!h) return NULL;
    if (!hdc) {
        if (!add) return NULL;
        uint32_t want = 1024;
        while (want < 2u * (uint32_t)hd_sets[1].n + 64) want <<= 1;
        hdc = calloc(want, sizeof *hdc);
        if (!hdc) return NULL;
        hdc_cap = want;
    }
    uint32_t m = hdc_cap - 1, i = (uint32_t)(h ^ (h >> 31)) & m;
    for (uint32_t k = 0; k < hdc_cap; k++, i = (i + 1) & m) {
        if (hdc[i].h == h) return &hdc[i];
        if (!hdc[i].h) {
            if (!add || hdc_used * 4 >= hdc_cap * 3) return NULL;  // (75% full: the rest are read at the upload)
            hdc[i].h = h, hdc_used++;
            return &hdc[i];
        }
    }
    return NULL;
}
// Reboot (the uploading thread is idle): the images are those of the pack as it was, and the table was made for its size.
// Kept, a small pack's was too small for the 8900 textures of a whole one made since: past 768 all were read at the
// upload, with a stutter each, until ZA Recomp was started again
static void hdc_reset(void) {
    pthread_mutex_lock(&hdc_lock);
    for (uint32_t i = 0; hdc && i < hdc_cap; i++)
        if (hdc[i].state == HDC_READY) free(hdc[i].d.buf);
    free(hdc);
    hdc = NULL, hdc_cap = hdc_used = 0, hdc_bytes = 0;
    hdq_head = hdq_n = 0, hdc_gen++;
    hd_wait_n = 0;
    pthread_mutex_unlock(&hdc_lock);
}
static void *hd_worker(void *arg) {
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&hdc_lock);
        while (!hdq_n) pthread_cond_wait(&hdq_cv, &hdc_lock);
        HdReq r = hdq[hdq_head];
        hdq_head = (hdq_head + 1) % HDQ_CAP, hdq_n--;
        pthread_mutex_unlock(&hdc_lock);
        HdData d;
        bool ok = hd_read(r.h, r.folder, &d);
        pthread_mutex_lock(&hdc_lock);
        HdCacheEnt *e = r.gen == hdc_gen ? hdc_get(r.h, false) : NULL;
        if (e && e->state == HDC_QUEUED) {
            e->state = ok ? HDC_READY : HDC_FAILED;
            if (ok) {
                e->d = d, hdc_bytes += d.total;
                uint64_t ms = (plat_now_ns() - e->req_ns) / 1000000;
                hds_read++, hds_read_bytes += d.total, hds_read_ms += ms;
                if (ms > hds_read_max) hds_read_max = ms;
            } else hds_failed++;
        } else if (ok) free(d.buf);
        pthread_mutex_unlock(&hdc_lock);
    }
    return NULL;
}
static void hd_queue_read(HdCacheEnt *e, uint64_t h) {  // (hdc_lock held; the queue full: asked again next frame)
    static bool started;
    if (!started) {
        started = true;
        for (int i = 0; i < 2; i++) { pthread_t th; if (!pthread_create(&th, NULL, hd_worker, NULL)) pthread_detach(th); }
    }
    if (hdq_n == HDQ_CAP) return;
    HdReq *r = &hdq[(hdq_head + hdq_n) % HDQ_CAP];
    r->h = h, r->gen = hdc_gen;
    snprintf(r->folder, sizeof r->folder, "%s", hd_folder(&hd_sets[1], h));
    hdq_n++;
    e->state = HDC_QUEUED, e->req_ns = plat_now_ns();
    pthread_cond_signal(&hdq_cv);
}
static void hd_wait_add(NvnTexture *t, uint64_t h) {
    uint64_t f = vk_frame_counter();
    for (int i = 0; i < hd_wait_n; i++) if (hd_wait[i].t == t) { hd_wait[i].h = h, hd_wait[i].since_frame = f; return; }
    if (hd_wait_n < 4096) hd_wait[hd_wait_n++] = (HdWait){t, h, f};
}
// Its image applied (the uploading thread). Without memory for them it is let go at once.
static bool hd_use(NvnTexture *t, TexBackend *b, uint64_t h, HdCacheEnt *e) {
    bool ok = hd_apply(t, b, h, &e->d);
    e->last_use = vk_frame_counter();
    if (g_settings.tex_hd_cache_mb <= 0) {
        pthread_mutex_lock(&hdc_lock);
        hdc_bytes -= e->d.total;
        free(e->d.buf);
        e->d.buf = NULL, e->state = HDC_NONE;
        pthread_mutex_unlock(&hdc_lock);
    }
    return ok;
}
// At a pack texture's upload: 1 its image was in memory and is drawn now; 0 it is being read (the game's image is
// drawn meanwhile); -1 none to be had (read failed)
static int hd_request(NvnTexture *t, TexBackend *b, uint64_t h) {
    if (!hd_async() || hd_find(h) != &hd_sets[1]) return hd_replace(t, b, h) ? 1 : -1;
    pthread_mutex_lock(&hdc_lock);
    HdCacheEnt *e = hdc_get(h, true);
    if (!e) { pthread_mutex_unlock(&hdc_lock); return hd_replace(t, b, h) ? 1 : -1; }
    int st = e->state;
    if (st == HDC_NONE) hd_queue_read(e, h);
    pthread_mutex_unlock(&hdc_lock);
    if (st == HDC_READY) { hds_hits++; return hd_use(t, b, h, e) ? 1 : -1; }  // (a READY entry only changes on this thread)
    if (st == HDC_FAILED) return -1;
    hd_wait_add(t, h);
    return 0;
}
// Between frames (vk_texdump_process): the textures whose pack image has been read switch to it; the memory kept is
// brought back under the setting; a line a minute
static void hd_pending_process(void) {
    uint64_t frame = vk_frame_counter();
    int k = 0;
    for (int i = 0; i < hd_wait_n; i++) {
        HdWait w = hd_wait[i];
        TexBackend *b = w.t ? w.t->backend : NULL;
        if (!b || hd_on <= 0 || b->hd || b->name_hash != w.h || !b->image || !hd_candidate(w.t, b)) { hds_dropped++; continue; }
        pthread_mutex_lock(&hdc_lock);
        HdCacheEnt *e = hdc_get(w.h, false);
        int st = e ? e->state : HDC_FAILED;
        if (e && st == HDC_NONE) hd_queue_read(e, w.h);  // (let go before it was used, or the queue was full: asked again)
        pthread_mutex_unlock(&hdc_lock);
        if (st == HDC_READY) {
            hd_use(w.t, b, w.h, e);
            uint64_t f = frame - w.since_frame;
            hds_waited++, hds_wait_frames += f;
            if (f > hds_wait_max) hds_wait_max = f;
            continue;
        }
        if (st == HDC_FAILED) continue;
        hd_wait[k++] = w;
    }
    hd_wait_n = k;
    // (the pack switched off in F1: everything kept goes)
    uint64_t budget = hd_on > 0 && g_settings.tex_hd_cache_mb > 0 ? (uint64_t)g_settings.tex_hd_cache_mb << 20 : 0;
    // the images used longest ago go (a few a frame), found in one pass over the table: a pass for each took up to 7 ms
    // a frame on a Steam Deck
    HdCacheEnt *oldest[64];
    int nold = 0;
    for (uint32_t i = 0; hdc && hdc_bytes > budget && i < hdc_cap; i++) {
        if (hdc[i].state != HDC_READY || (nold == 64 && hdc[i].last_use >= oldest[63]->last_use)) continue;
        int at = nold < 64 ? nold++ : 63;
        for (; at > 0 && hdc[i].last_use < oldest[at - 1]->last_use; at--) oldest[at] = oldest[at - 1];
        oldest[at] = &hdc[i];
    }
    for (int n = 0; n < nold && hdc_bytes > budget; n++) {
        HdCacheEnt *old = oldest[n];
        bool waited_for = false;  // (one a texture is still waiting for stays)
        for (int i = 0; i < hd_wait_n && !waited_for; i++) waited_for = hd_wait[i].h == old->h;
        if (waited_for) break;
        pthread_mutex_lock(&hdc_lock);
        hdc_bytes -= old->d.total;
        free(old->d.buf);
        old->d.buf = NULL, old->state = HDC_NONE;
        pthread_mutex_unlock(&hdc_lock);
    }
    static uint64_t last_log;
    uint64_t now = plat_now_ns();
    if (!last_log) last_log = now;
    if (now - last_log >= 60000000000ull) {
        last_log = now;
        if (hds_read || hds_hits || hds_waited || hds_failed) {
            uint32_t held = 0;
            for (uint32_t i = 0; hdc && i < hdc_cap; i++) held += hdc[i].state == HDC_READY;
            LOG("[hdload] last minute: %llu images read in the background (%.1f MB, %.0f ms on average from the request, "
                "longest %llu ms), %llu drawn from memory at once, %llu switched after %.1f frames on average (longest %llu); "
                "%llu unreadable, %llu no longer needed; in memory: %u images, %.0f of %d MB\n",
                (unsigned long long)hds_read, hds_read_bytes / 1048576.0, hds_read ? (double)hds_read_ms / hds_read : 0.0,
                (unsigned long long)hds_read_max, (unsigned long long)hds_hits, (unsigned long long)hds_waited,
                hds_waited ? (double)hds_wait_frames / hds_waited : 0.0, (unsigned long long)hds_wait_max,
                (unsigned long long)hds_failed, (unsigned long long)hds_dropped, held, hdc_bytes / 1048576.0,
                g_settings.tex_hd_cache_mb);
        }
        hds_read = hds_read_bytes = hds_read_ms = hds_read_max = hds_hits = hds_waited = hds_wait_frames = hds_wait_max = 0;
        hds_failed = hds_dropped = 0;
    }
}

// F1 > Textures (setting tex_hd) changed: between frames, every live texture goes back to the game's image or is
// looked up in the pack again (the next upload check rehashes it)
static void lm_process(void);
static void hd_switch(void) {
    lm_process();  // (the lightmaps queued for smoothing: also between frames, on the uploading thread)
    static int last = -1;
    static long flip_at = -2;  // (tests: LARECOMP_TEX_HD_FLIP=<frame> switches the setting at that frame, as F1 would)
    if (flip_at == -2) { const char *e = ENV("LARECOMP_TEX_HD_FLIP"); flip_at = e ? atol(e) : -1; }
    if (flip_at >= 0 && vk_frame_counter() == (uint64_t)flip_at) g_settings.tex_hd = !g_settings.tex_hd;
    hd_init();
    if (last < 0) { last = g_settings.tex_hd; return; }
    if (g_settings.tex_hd == last) return;
    last = g_settings.tex_hd;
    if (last && !hd_sets[1].n) hd_scan(&hd_sets[1], "textures/hd");
    bool was = hd_on > 0;
    hd_on = last;
    int n = 0;
    for (int i = 0; i < g_nlive; i++) {
        TexBackend *b = g_live[i];
        NvnTexture *t = b->owner;
        if (was && !hd_on && b->hd && !(hd_sets[0].n && bsearch(&b->name_hash, hd_sets[0].h, hd_sets[0].n, sizeof b->name_hash, hd_cmp))) {
            destroy_image(b);
            b->hd = false;
            create_image(t, b);
            b->uploaded = false;
            n++;
        } else if (hd_on && !b->hd && !b->dynamic) {
            b->uploaded = false;
            n++;
        }
    }
    LOG("[tex] textures: %s (%d re-uploaded)\n", hd_on ? "HD" : "original", n);
}

// The button prompts' set changed while playing (#343: on "Auto" the icons follow the keyboard / controller played with
// last, runtime/hle/pl.c pl_prompt_set_now; or F1 > Button icons): between frames, hd_sets[0] holds the new set and
// every texture drawn from the old set's image goes back to the game's own and is looked up again, as one the new set
// has (the next upload check: the same name in every set - tools/za/prompt_textures.py names them by the game's
// texture). Only the icons are re-uploaded: a few dozen small textures.
static void prompts_switch(void) {
    extern void fontswap_frame(void), fontswap_set_live(const char *set);
    fontswap_frame();
    if (!hd_prompts_ready) return;
    static uint64_t next;
    uint64_t frame = vk_frame_counter();
    if (frame < next) return;
    next = frame + 6;  // (about ten checks a second)
    extern const char *pl_prompt_set_now(void);
    const char *set = pl_prompt_set_now();
    if (!strcmp(set ? set : "", hd_prompts_set)) return;
    HdSet old = hd_sets[0];
    memset(&hd_sets[0], 0, sizeof hd_sets[0]);
    char dir[48];
    snprintf(dir, sizeof dir, "textures/prompts/%s", set ? set : "");
    if (set) hd_scan(&hd_sets[0], dir);
    struct stat sb;  // (a set with its folder but no icons: all as the game's own - a Nintendo controller's)
    if (set && !hd_sets[0].n && (stat(dir, &sb) || !S_ISDIR(sb.st_mode))) {  // (that set isn't made: the icons stay as they are)
        free(hd_sets[0].h), free(hd_sets[0].f), free(hd_sets[0].fold);
        hd_sets[0] = old;
        snprintf(hd_prompts_set, sizeof hd_prompts_set, "%s", set);
        LOG("[tex] button prompts: no %s set made - the icons stay\n", dir);
        return;
    }
    char was[16];
    snprintf(was, sizeof was, "%s", hd_prompts_set);
    snprintf(hd_prompts_set, sizeof hd_prompts_set, "%s", set ? set : "");
    int n = 0;
    for (int i = 0; i < g_nlive; i++) {
        TexBackend *b = g_live[i];
        NvnTexture *t = b->owner;
        bool in_old = old.n && bsearch(&b->name_hash, old.h, old.n, sizeof b->name_hash, hd_cmp);
        bool in_new = hd_sets[0].n && bsearch(&b->name_hash, hd_sets[0].h, hd_sets[0].n, sizeof b->name_hash, hd_cmp);
        if (b->hd && in_old) {  // (drawn from the old set's image: the game's own again, then the new set's)
            destroy_image(b);
            b->hd = false;
            create_image(t, b);
            b->uploaded = false;
            n++;
        } else if (in_new && !b->hd && !b->dynamic) {
            b->uploaded = false;
            n++;
        }
    }
    free(old.h), free(old.f), free(old.fold);
    LOG("[tex] button prompts: %s -> %s (%d icons re-uploaded)\n", was[0] ? was : "the game's own", set ? set : "the game's own", n);
    fontswap_set_live(set);  // (the icons inside message text: runtime/hle/fontswap.c)
}

// Dumps: queued at upload, saved between frames (vk_texdump_process, from the present: no pass to interrupt)
typedef struct { NvnTexture *t; uint64_t h; } HdDump;
static HdDump hd_q[4096];
static int hd_qn;
static uint64_t *hd_done;  // hashes already dumped this run
static int hd_done_n, hd_done_cap;

static void hd_queue_dump(NvnTexture *t, uint64_t h) {
    for (int i = 0; i < hd_done_n; i++) if (hd_done[i] == h) return;
    if (hd_qn == 4096) return;
    if (hd_done_n == hd_done_cap) { hd_done_cap = hd_done_cap ? hd_done_cap * 2 : 1024; hd_done = rt_grow(hd_done, hd_done_cap * sizeof *hd_done); }
    hd_done[hd_done_n++] = h;
    hd_q[hd_qn++] = (HdDump){t, h};
}

// ================================================================== lightmap smoothing
// Pokémon Z-A bakes the light of some interiors into block-compressed lightmaps (a Pokémon Center's: 1024 x 1024,
// tiled sampling). Where one is stretched over a large wall, its 4x4 blocks show as square patches of light and shade,
// in the original game too. The lightmaps listed here are filtered once on the GPU after their upload (exec.c
// vk_lightmap_smooth_pass: an edge-preserving filter that keeps the edges between the atlas's regions) and drawn from
// that image instead, as an HD pack's (b->hd; a pack's own image for one comes first). LARECOMP_LIGHTMAP_SMOOTH=0: off.
static const uint64_t lm_list[] = {
    0x6e0df9ffdf98f824ull,  // Pokémon Center interior
};
static bool lm_listed(uint64_t h) {
    static int on = -1;
    if (on < 0) { const char *e = ENV("LARECOMP_LIGHTMAP_SMOOTH"); on = !e || atoi(e) != 0; }
    if (!on) return false;
    for (size_t i = 0; i < sizeof lm_list / sizeof *lm_list; i++) if (lm_list[i] == h) return true;
    return false;
}
typedef struct { NvnTexture *t; uint64_t h; } LmJob;
static LmJob lm_q[16];  // (queued at upload, filtered between frames: lm_process)
static int lm_qn;
static void lm_queue(NvnTexture *t, uint64_t h) {
    for (int i = 0; i < lm_qn; i++) if (lm_q[i].t == t) { lm_q[i].h = h; return; }
    if (lm_qn < 16) lm_q[lm_qn++] = (LmJob){t, h};
}

void vk_lightmap_smooth_pass(TexBackend *src, TexBackend *dst, float sigma_s, float sigma_r);
static void lm_smooth(NvnTexture *t, TexBackend *b, uint64_t h) {
    uint32_t w = b->width, hh = b->height, levels = 1;
    for (uint32_t m = w > hh ? w : hh; m > 1; m >>= 1) levels++;
    VkFormat vf = vk_format_is_srgb(b->format) ? VK_FORMAT_R8G8B8A8_SRGB : VK_FORMAT_R8G8B8A8_UNORM;
    VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT,
                            .imageType = VK_IMAGE_TYPE_2D, .format = vf, .extent = {w, hh, 1}, .mipLevels = levels,
                            .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
                            .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                                     VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                            .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    TexBackend nb = {.format = vf, .width = w, .height = hh, .depth = 1, .layers = 1, .levels = levels, .samples = 1,
                     .aspect = VK_IMAGE_ASPECT_COLOR_BIT, .base_type = VK_IMAGE_VIEW_TYPE_2D};
    if (vmaCreateImage(g_vk.vma, &ci, &ai, &nb.image, &nb.mem, NULL) != VK_SUCCESS) return;
    VkCommandBuffer cb = vk_cmd();
    vk_image_init_layout(cb, nb.image, VK_IMAGE_ASPECT_COLOR_BIT);
    vk_lightmap_smooth_pass(b, &nb, 3.5f, 28.0f / 255.0f);
    VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                           .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                           .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
    for (uint32_t lv = 1; lv < levels; lv++) {  // each level a linear downsample of the one above
        rec_CmdPipelineBarrier2(cb, &di);
        VkImageBlit bl = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, lv - 1, 0, 1},
                          .srcOffsets = {{0, 0, 0}, {(int32_t)level_w(&nb, lv - 1), (int32_t)level_h(&nb, lv - 1), 1}},
                          .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, lv, 0, 1},
                          .dstOffsets = {{0, 0, 0}, {(int32_t)level_w(&nb, lv), (int32_t)level_h(&nb, lv), 1}}};
        rec_CmdBlitImage(cb, nb.image, VK_IMAGE_LAYOUT_GENERAL, nb.image, VK_IMAGE_LAYOUT_GENERAL, 1, &bl, VK_FILTER_LINEAR);
    }
    rec_CmdPipelineBarrier2(cb, &di);
    vk_views_forget(&nb);  // (the pass's view of the new image: b makes its own)
    destroy_image(b);      // (the game's image: freed once the GPU is done with it, the pass above included)
    b->image = nb.image, b->mem = nb.mem, b->format = vf, b->levels = levels, b->astc_bw = b->astc_bh = 0;
    nvn_slots_changed();
    b->hd = true, b->sx = 1.0f, b->sy = 1.0f;
    static int n;
    if (n++ < 20) LOG("[tex] lightmap %016llx smoothed (%ux%u)\n", (unsigned long long)h, w, hh);
    (void)t;
}

static void lm_process(void) {
    for (int i = 0; i < lm_qn; i++) {
        NvnTexture *t = lm_q[i].t;
        TexBackend *b = t ? t->backend : NULL;
        if (b && b->image && !b->hd && b->data_hash == lm_q[i].h) lm_smooth(t, b, lm_q[i].h);
    }
    lm_qn = 0;
}

static void hd_forget(NvnTexture *t) {
    for (int i = 0; i < hd_qn; i++) if (hd_q[i].t == t) hd_q[i].t = NULL;
    for (int i = 0; i < hd_wait_n; i++) if (hd_wait[i].t == t) hd_wait[i].t = NULL;
    for (int i = 0; i < lm_qn; i++) if (lm_q[i].t == t) lm_q[i].t = NULL;
}

void renderer_save_texture_tex(TexBackend *b, const char *path);
void vk_texdump_process(void) {  // (device.c backend_present_now, each frame)
    hd_switch();
    prompts_switch();
    hd_pending_process();
    if (!hd_qn) return;
    int done = 0, k = 0;
    for (int i = 0; i < hd_qn; i++) {
        HdDump d = hd_q[i];
        TexBackend *b = d.t ? d.t->backend : NULL;
        if (!b || b->hd || b->name_hash != d.h) continue;  // (gone or changed)
        if (done >= 24) { hd_q[k++] = d; continue; }  // (a few per frame: each one waits for the GPU)
        char path[64];
        snprintf(path, sizeof path, "textures/dump/%016llx.png", (unsigned long long)d.h);
        FILE *f = fopen(path, "rb");
        if (f) { fclose(f); continue; }  // (from an earlier run)
        renderer_save_texture_tex(b, path);
        done++;
    }
    hd_qn = k;
}

// ================================================================== uploads (same change detection as metal.m)
static uint64_t full_hash_budget, full_hash_budget_frame;

// Four independent lanes (one serial multiply chain ran at ~1.5 bytes/cycle; dynamic textures are hashed every
// frame). Values are only compared within a run.
static uint64_t hash_full(const uint8_t *p, uint64_t n) { return tex_hash_prompt(p, n); }  // (tex_hash.h)

static uint64_t fnv_sample(const uint8_t *p, uint64_t n) {
    uint64_t h = 1469598103934665603ull;
    uint64_t step = n > 4096 ? n / 4096 : 1;
    for (uint64_t i = 0; i < n; i += step) { h ^= p[i]; h *= 1099511628211ull; }
    return h ^ n;
}

static pthread_mutex_t pending_lock = PTHREAD_MUTEX_INITIALIZER;

static void upload_pending(TexBackend *b) {
    pthread_mutex_lock(&pending_lock);
    void *px = b->pending_rgba;
    uint32_t w = b->pending_w, h = b->pending_h, stride = b->pending_stride, uv_off = b->pending_uv_off;
    bool nv12 = b->pending_nv12;
    b->pending_rgba = NULL;
    pthread_mutex_unlock(&pending_lock);
    if (!px) return;
    if (nv12) { vk_convert_nv12(b, px, w, h, stride, uv_off); free(px); return; }
    if (w > b->width) w = b->width;
    if (h > b->height) h = b->height;
    VkSpan s = vk_transient_copy(px, (uint64_t)stride * h, 16);
    free(px);
    VkBufferImageCopy rg = {.bufferOffset = s.off, .bufferRowLength = stride / 4,
                            .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {w, h, 1}};
    VkCommandBuffer cb = vk_upload_cmd();
    vk_dl_note_upload((void *)b->image, rg.imageExtent.width, rg.imageExtent.height, rg.imageSubresource.mipLevel);
                rec_CmdCopyBufferToImage(cb, s.buf, b->image, VK_IMAGE_LAYOUT_GENERAL, 1, &rg);
}

// ---- texture data unpacked on several threads
// A load's new textures (Pokémon Z-A starting a battle: 870 of them, 125 MB in one frame, 87 ms of the render thread)
// were each unpacked (block-linear -> linear rows) into the upload ring on the spot. The copy into the image is
// recorded right away but runs on the GPU only after its submission, so the unpacking only has to be done by then: the
// plain cases (no RGB expansion, ASTC decode or texture patch) are queued here, and vk_tex_unpack_finish (exec.c
// vk_submit_extra, before the submission) runs the queue on a few threads. LARECOMP_TEX_UNPACK_THREADS=<n>: how many
// (default half the CPU's, at most 6; 0: on the spot, as before).
typedef struct { const uint8_t *src; uint8_t *dst; uint32_t wb, hb, d, bpb, bh, bd, row, stride; bool linear; } Unpack;
static Unpack *up_q;
static size_t up_n, up_cap;
static uint64_t up_bytes;
static pthread_mutex_t up_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t up_go = PTHREAD_COND_INITIALIZER, up_done = PTHREAD_COND_INITIALIZER;
static _Atomic size_t up_next;
static size_t up_total;  // (up_lock; read by the helpers after they took it)
static int up_busy;
static uint32_t up_gen;

static int unpack_threads(void) {
    static int n = -1;
    if (n < 0) {
        const char *e = ENV("LARECOMP_TEX_UNPACK_THREADS");
        int cores = plat_cpu_count() > 0 ? plat_cpu_count() : SDL_GetNumLogicalCPUCores();
        n = e ? atoi(e) : cores / 2 < 6 ? cores / 2 : 6;
        if (n < 0) n = 0;
    }
    return n;
}

static void unpack_one(const Unpack *u) {
    if (u->linear) for (uint32_t y = 0; y < u->hb; y++) memcpy(u->dst + (uint64_t)y * u->row, u->src + (uint64_t)y * u->stride, u->row);
    else tegra_deswizzle(u->src, u->dst, u->wb, u->hb, u->d, u->bpb, u->bh, u->bd);
}

static void unpack_some(void) {  // (the queue's next items, until none are left)
    for (size_t i; (i = atomic_fetch_add(&up_next, 1)) < up_total;) unpack_one(&up_q[i]);
}

static void *unpack_helper(void *arg) {
    (void)arg;
    uint32_t seen = 0;
    for (;;) {
        pthread_mutex_lock(&up_lock);
        while (up_gen == seen) pthread_cond_wait(&up_go, &up_lock);
        seen = up_gen;
        up_busy++;
        pthread_mutex_unlock(&up_lock);
        unpack_some();
        pthread_mutex_lock(&up_lock);
        if (--up_busy == 0) pthread_cond_signal(&up_done);
        pthread_mutex_unlock(&up_lock);
    }
    return NULL;
}

void vk_tex_unpack_finish(void) {
    if (!up_n) return;
    int n = unpack_threads();
    if (up_bytes < (2u << 20) || n < 2) {  // (a few small ones: not worth waking anyone)
        for (size_t i = 0; i < up_n; i++) unpack_one(&up_q[i]);
    } else {
        static bool started;
        if (!started) {
            started = true;
            for (int i = 0; i < n - 1; i++) { pthread_t t; if (!pthread_create(&t, NULL, unpack_helper, NULL)) pthread_detach(t); }
        }
        pthread_mutex_lock(&up_lock);
        up_total = up_n;
        atomic_store(&up_next, 0);
        up_gen++;
        pthread_cond_broadcast(&up_go);
        pthread_mutex_unlock(&up_lock);
        unpack_some();  // (this thread too)
        pthread_mutex_lock(&up_lock);
        while (up_busy) pthread_cond_wait(&up_done, &up_lock);
        up_total = 0;
        pthread_mutex_unlock(&up_lock);
    }
    up_n = 0, up_bytes = 0;
}

uint64_t prof_tex_checks, prof_tex_samples, prof_tex_full, prof_tex_full_bytes, prof_tex_dyn, prof_tex_watch_skips;
uint64_t prof_tex_watch_written, prof_tex_watch_unknown, prof_tex_watch_gpu;  // (checks the page tracking couldn't skip: why)
// A glyph cache's texture with its letters at k times the game's size (runtime/hle/textsharp.c): an image that much
// larger, the parts that changed copied from there; the game's own bitmap memory isn't looked at. Its second level is
// half that size, for text drawn small (names over people in the distance: half of the larger image's texels were
// skipped there, and the letters would shimmer): vk_sampler_text.
bool vk_sharp_text(void) { return true; }
int textsharp_begin(uint64_t addr, uint32_t w, uint32_t h, void **cache);
void textsharp_take(void *cache, bool all, void (*put)(void *, int, int, int, int, const uint8_t *, int), void *ctx);
void textsharp_end(void);
void textsharp_off(const char *why);
static void text_put(void *ctx, int x, int y, int w, int h, const uint8_t *px, int row) {  // (all even)
    TexBackend *b = ctx;
    VkSpan s = vk_transient((uint64_t)w * (uint64_t)h * 5 / 4, 16);
    uint8_t *o = s.ptr, *half = o + (size_t)w * (size_t)h;
    for (int i = 0; i < h; i++) memcpy(o + (size_t)i * (size_t)w, px + (size_t)i * (size_t)row, (size_t)w);
    for (int i = 0; i < h / 2; i++) {
        const uint8_t *p = px + (size_t)(2 * i) * (size_t)row, *q = p + row;
        uint8_t *d = half + (size_t)i * (size_t)(w / 2);
        for (int j = 0; j < w / 2; j++) d[j] = (uint8_t)((p[2 * j] + p[2 * j + 1] + q[2 * j] + q[2 * j + 1] + 2) >> 2);
    }
    VkBufferImageCopy rg[2];
    for (uint32_t lv = 0; lv < 2; lv++)
        rg[lv] = (VkBufferImageCopy){.bufferOffset = s.off + (lv ? (uint64_t)w * (uint64_t)h : 0), .bufferRowLength = (uint32_t)w >> lv,
                                     .bufferImageHeight = (uint32_t)h >> lv, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, lv, 0, 1},
                                     .imageOffset = {x >> lv, y >> lv, 0}, .imageExtent = {(uint32_t)w >> lv, (uint32_t)h >> lv, 1}};
    rec_CmdCopyBufferToImage(vk_upload_cmd(), s.buf, b->image, VK_IMAGE_LAYOUT_GENERAL, 2, rg);
}
static bool text_upload(NvnTexture *t, TexBackend *b) {
    if (!(t->flags & 0x10) || t->format != 1 || t->width < 256) return false;  // (linear, R8)
    void *cache;
    int k = textsharp_begin(t->addr, t->width, t->height, &cache);
    bool fresh = b->text_k != k;
    if (fresh) {
        destroy_image(b);
        b->text_k = (uint8_t)k;
        create_image(t, b);
        b->uploaded = false;  // (k 0: the game's bitmaps again, all of them)
    }
    if (!k) return false;
    if (b->text_k) textsharp_take(cache, fresh, text_put, b);
    else textsharp_off("no video memory");
    textsharp_end();
    return b->uploaded = b->text_k != 0;
}

static void upload_texture(NvnTexture *t, TexBackend *b) {
    if (!t->addr || t->target == 10) return;
    uint64_t frame = vk_frame_counter();
    if (b->uploaded && b->checked_frame == frame) return;
    if (text_upload(t, b)) { b->checked_frame = frame; return; }
    // (a prefetched one: checked at its first use after that frame, not 1 frame in 8 - the game may have written its
    // data after registering it - and a change found then doesn't make it dynamic)
    if (b->uploaded && !b->dynamic && !b->prefetched && ((frame + ((uintptr_t)b >> 6)) & 7)) return;
    const FormatInfo *fi = t->layout.fmt;
    if (!fi || !fi->bpb) return;
    VkFmt mf = fmt_of(t->format);
    uint64_t total = tegra_total_size(&t->layout);
    bool was_prefetched = b->prefetched;
    if (b->uploaded) b->prefetched = false;
    b->checked_frame = frame;
    prof_tex_checks++;
    if (t->flags & 0x10) b->dynamic = true;
    if (full_hash_budget_frame != frame) { full_hash_budget_frame = frame; full_hash_budget = 4 << 20; }
    const uint8_t *mem = (const uint8_t *)(uintptr_t)t->addr;
    static int always_full = -1;
    if (always_full < 0) always_full = ENV("LARECOMP_TEX_FULLHASH") ? 1 : 0;
    bool full = b->dynamic || !b->uploaded || always_full;
    // (safety net: a full hash now and then. Every 600 frames - 10 s at 60 fps: since the page tracking covers the textures
    // outside the guest memory window too (exec.c pages_changed_outside), it rehashed up to 150 MB a second, finding
    // nothing. LARECOMP_TEX_RECHECK=<frames>: another interval)
    static long recheck = -1;
    if (recheck < 0) recheck = ENV("LARECOMP_TEX_RECHECK") ? atol(ENV("LARECOMP_TEX_RECHECK")) : 600;
    // (a texture bigger than the 4 MB budget gets it whole when it is the frame's first: before, it could never have
    // its safety-net hash. The budget saturates at 0 - a wrap made it unlimited for the rest of the frame)
#define TEX_BUDGET_TAKE(n) (full_hash_budget = full_hash_budget > (n) ? full_hash_budget - (n) : 0)
    bool budget_ok = full_hash_budget >= total || full_hash_budget == (4u << 20);
    bool periodic = frame - b->full_frame >= (uint64_t)recheck && budget_ok;
    bool by_periodic = !full && periodic;  // (only the safety net hashes it whole this time)
    if (!full && periodic) { full = true; TEX_BUDGET_TAKE(total); }
    bool identified_now = !b->tp;  // (button prompts / Hero Mode icon: re-uploaded when their look changes)
    if (identified_now) b->tp = texpatch_marker(t);
    bool restyle = b->tp > 0 && b->tp <= TEXPATCH_RECOLOUR_BASE && b->uploaded && b->tp_gen != texpatch_generation();
    // The OS's page write tracking (exec.c vk_pages_changed, shared with the vertex cache): texture memory the CPU
    // hasn't written since the last check is not hashed at all (dynamic textures were fully hashed every frame,
    // ~2.4 MB a frame in the overworld). The periodic full hash stays as a safety net. LARECOMP_VK_TEX_WATCH=0: off.
    static int watch = -1;
    if (watch < 0) { const char *e = ENV("LARECOMP_VK_TEX_WATCH"); watch = !e || atoi(e) != 0; }
    bool tracked_clean = false;  // (the tracking said unwritten: a full hash that finds a change means it missed one)
    if (watch && !always_full) {
        extern int vk_pages_changed(uint64_t addr, uint64_t size, uint32_t since, uint32_t *now);
        uint32_t now = 0;
        int ch = vk_pages_changed(t->addr, total, b->wgen, &now);
        if (ch > 0) prof_tex_watch_written++;
        else if (ch < 0) prof_tex_watch_unknown++, prof_tex_watch_gpu += ch == -2;
        if (ch > 0 && !full && b->uploaded) {
            // Written since the last check: the sparse sample (8 bytes in 2048) can miss the change, and the generation
            // would be used up - the texture stale for good. A full hash when the budget allows, else the write is kept
            // for the next check (its generation not taken) and only the sample is compared now.
            if (full_hash_budget >= total || full_hash_budget == (4u << 20)) { full = true; TEX_BUDGET_TAKE(total); b->wgen = now; }
        } else if (ch >= 0) {
            b->wgen = now;
            if (!ch && b->uploaded && !restyle) {
                if (!periodic) { prof_tex_watch_skips++; return; }
                tracked_clean = true;
                if (b->dynamic) TEX_BUDGET_TAKE(total);  // (the others took theirs above)
            }
        }
    }
    bool fast = tex_fast_hash();  // (runtime/nvn/tex_hash.h; LARECOMP_TEX_FASTHASH=0: the previous hashes)
    if (!full && !restyle) {
        prof_tex_samples++;
        uint64_t sh = fast ? tex_hash_sample(mem, total) : fnv_sample(mem, total);
        if (sh == b->sample_hash) return;
    }
    prof_tex_full++; prof_tex_full_bytes += total; if (b->dynamic) prof_tex_dyn++;
    extern void slow_note_full_hash(void), slow_note_upload(uint64_t bytes);  // (slowframe.h)
    slow_note_full_hash();
    uint64_t h = fast ? tex_hash_full(mem, total) : hash_full(mem, total);
    b->full_frame = frame;
    // (the sample is only compared while the texture isn't dynamic, and a dynamic one stays so: none for those)
    if (!fast) b->sample_hash = fnv_sample(mem, total);
    else if (!b->dynamic && !(b->uploaded && h != b->data_hash)) b->sample_hash = tex_hash_sample(mem, total);
    if (b->uploaded && h == b->data_hash && !restyle) return;
    if (by_periodic && !tracked_clean && b->uploaded && h != b->data_hash) {
        static int nsmiss;
        if (nsmiss++ < 40)
            LOG("[tex] %llx+%llx %ux%u changed and only the periodic full hash saw it (the sample missed it)\n",
                (unsigned long long)t->addr, (unsigned long long)total, t->width, t->height);
    }
    if (tracked_clean && h != b->data_hash) {
        static int nmiss;
        if (nmiss++ < 20)
            LOG("[tex] %llx+%llx changed although its pages show no write since the last check (the safety net caught it)\n",
                (unsigned long long)t->addr, (unsigned long long)total);
    }
    if (b->uploaded && h != b->data_hash && !was_prefetched) b->dynamic = true;    // new contents (the game reused the memory for another image, or the data arrived after the first check): which
    // known texture it is, if any, is decided again before this upload patches it
    if (!identified_now && h != b->data_hash) b->tp = texpatch_marker(t);
    if (b->tp > 0) b->tp_gen = texpatch_generation();
    b->data_hash = h;
    b->uploaded = true;
    hd_init();
    // The name its replacement goes by (tex_hash.h tex_pack_name: the button prompts and the HD pack are named by
    // different hashes, #229). Only worked out when a prompt set is there and the texture could be one of its icons.
    uint64_t name = h;
    if (hd_sets[0].n && (b->hd || hd_candidate(t, b))) name = tex_pack_name(mem, total, h, fast, hd_prompt_listed);
    b->name_hash = name;
    if (b->hd && (b->dynamic || !(hd_has(name) || lm_listed(h)))) {  // an HD-replaced texture the game rewrote: back to its own image
        destroy_image(b);
        b->hd = false;
        create_image(t, b);
    } else if (b->hd) {
        return;
    }
    if (hd_candidate(t, b)) {
        // (a pack texture: drawn from its image now when it is in memory, else the game's below until it is read)
        if (hd_has(name) && hd_request(t, b, name) > 0) return;
        if (hd_dump) hd_queue_dump(t, name);
        if (lm_listed(h)) lm_queue(t, h);
    }
    if (b->format != mf.vf && !b->astc_bw) return;  // unsupported format: nothing sensible to copy
    slow_note_upload(total);
    b->blank = 0;
    VkCommandBuffer cb = vk_upload_cmd();
    uint32_t layers = t->layout.layers ? t->layout.layers : 1;
    if (layers > b->layers && b->depth == 1) layers = b->layers;
    uint64_t layer_size = tegra_layer_size(&t->layout);
    bool linear = (t->flags & 0x10) != 0;
    uint32_t levels = t->layout.levels < b->levels ? t->layout.levels : b->levels;
    for (uint32_t layer = 0; layer < layers; layer++) {
        for (uint32_t lv = 0; lv < levels; lv++) {
            LevelLayout l = tegra_level(&t->layout, lv);
            if (b->astc_bw) {  // blocks -> linear block rows -> RGBA8 texels
                const uint8_t *src = (const uint8_t *)(uintptr_t)t->addr + layer * layer_size + l.offset;
                uint8_t *blocks = malloc((uint64_t)l.wb * l.hb * 16);
                if (linear) for (uint32_t y = 0; y < l.hb; y++) memcpy(blocks + (uint64_t)y * l.wb * 16, src + (uint64_t)y * t->stride, l.wb * 16);
                else tegra_deswizzle(src, blocks, l.wb, l.hb, 1, 16, l.block_height_log2, l.block_depth_log2);
                if (b->tp > 0 && layer == 0) texpatch_apply(b->tp - 1, lv, blocks, l.w, l.h, l.wb * 16);
                VkSpan s = vk_transient((uint64_t)l.w * l.h * 4, 16);
                astc_decode_ldr(blocks, l.w, l.h, b->astc_bw, b->astc_bh, b->astc_srgb, s.ptr);
                free(blocks);
                VkBufferImageCopy rg = {.bufferOffset = s.off, .bufferRowLength = l.w, .bufferImageHeight = l.h,
                                        .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, lv, layer, 1},
                                        .imageExtent = {l.w < level_w(b, lv) ? l.w : level_w(b, lv), l.h < level_h(b, lv) ? l.h : level_h(b, lv), 1}};
                vk_dl_note_upload((void *)b->image, rg.imageExtent.width, rg.imageExtent.height, rg.imageSubresource.mipLevel);
                rec_CmdCopyBufferToImage(cb, s.buf, b->image, VK_IMAGE_LAYOUT_GENERAL, 1, &rg);
                continue;
            }
            uint32_t row = l.wb * fi->bpb;
            uint64_t sz = (uint64_t)row * l.hb * l.d;
            bool expand = mf.expand_rgb && fi->bpb == 3;
            uint32_t out_row = expand ? l.wb * 4 : row;
            VkSpan s = vk_transient((uint64_t)out_row * l.hb * l.d, 16);
            uint8_t *lin = expand ? malloc(sz) : s.ptr;
            const uint8_t *src = (const uint8_t *)(uintptr_t)t->addr + layer * layer_size + l.offset;
            Unpack u = {src, lin, l.wb, l.hb, l.d, fi->bpb, l.block_height_log2, l.block_depth_log2, row, t->stride, linear};
            if (!expand && !(b->tp > 0 && layer == 0) && unpack_threads()) {  // (done before the submission: above)
                if (up_n == up_cap) up_q = rt_grow(up_q, sizeof *up_q * (up_cap = up_cap ? up_cap * 2 : 256));
                up_q[up_n++] = u;
                up_bytes += sz;
            } else unpack_one(&u);
            if (b->tp > 0 && layer == 0) texpatch_apply(b->tp - 1, lv, lin, l.w, l.h, row);
            if (expand) {  // RGB8 -> RGBA8
                uint8_t *o = s.ptr;
                uint64_t n = (uint64_t)l.wb * l.hb * l.d;
                for (uint64_t i = 0; i < n; i++) { o[i * 4] = lin[i * 3]; o[i * 4 + 1] = lin[i * 3 + 1]; o[i * 4 + 2] = lin[i * 3 + 2]; o[i * 4 + 3] = 255; }
                free(lin);
            }
            uint32_t w = l.w, hh = l.h, d = l.d;
            // the copy stays inside the image's level: a texture allocated at the internal resolution (16:9, render
            // target sized) can still be filled from the CPU - the save slots' screenshots on the title screen. Its
            // full-size data overran the scaled image (only the width was clamped): GPU writes past the allocation,
            // a device loss below 1x after a seed switch.
            if (w > level_w(b, lv)) w = level_w(b, lv);
            if (hh > level_h(b, lv)) hh = level_h(b, lv);
            VkBufferImageCopy rg = {.bufferOffset = s.off, .bufferRowLength = l.wb * fi->bw, .bufferImageHeight = l.hb * fi->bh,
                                    .imageSubresource = {b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT ? VK_IMAGE_ASPECT_DEPTH_BIT : b->aspect, lv,
                                                         b->depth > 1 ? 0 : layer, 1},
                                    .imageExtent = {w, b->base_type == VK_IMAGE_VIEW_TYPE_1D || b->base_type == VK_IMAGE_VIEW_TYPE_1D_ARRAY ? 1 : hh,
                                                    b->depth > 1 ? d : 1}};
            if (b->aspect == (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) continue;  // packed D/S: no CPU layout
            vk_dl_note_upload((void *)b->image, rg.imageExtent.width, rg.imageExtent.height, rg.imageSubresource.mipLevel);
                rec_CmdCopyBufferToImage(cb, s.buf, b->image, VK_IMAGE_LAYOUT_GENERAL, 1, &rg);
        }
    }
}
#undef TEX_BUDGET_TAKE

TexBackend *vk_tex(NvnTexture *t, bool for_render) {
    TexBackend *b = tex_backend(t);
    if (b->pending_rgba) {
        if (b->kept) renderer_texture_keep(t, false);  // (a picture of its own at the game's size)
        upload_pending(b);
    }
    if (for_render) b->gpu_owned = true;
    else if (!b->gpu_owned) {
        extern uint64_t prof_up_ns;
        uint64_t t0 = prof_up_ns != ~0ull ? SDL_GetTicksNS() : 0;
        upload_texture(t, b);
        if (prof_up_ns != ~0ull) prof_up_ns += SDL_GetTicksNS() - t0;
    }
    return b;
}

// (render thread, in queue order: rqueue.c IT_PREFETCH, from nvnTexturePoolRegisterTexture) A texture the game just
// registered, uploaded now instead of at its first draw: Pokémon Z-A registers a battle's ~2000 textures as it starts
// loading it, ~5 s before the battle's first frame draws 870 of them (125 MB: a 135 ms frame), and meanwhile the
// render thread waits through the game's loading (now a 57 ms frame). Its first use checks it again (upload_texture:
// data the game wrote after registering it is uploaded then). Costs GPU memory for registered textures never drawn
// (Z-A: ~950 MB of ours instead of ~600). LARECOMP_TEX_PREFETCH=0: off.
void backend_prefetch_texture(NvnTexture *t) {
    TexBackend *b = tex_backend(t);
    if (b->uploaded || b->gpu_owned) return;
    vk_tex(t, false);
    if (b->uploaded) b->prefetched = true;
}

// A GPU write (render target, copy destination): the contents are at the current render scale from here on.
void renderer_mark_target(NvnTexture *t) {  // (a pass says itself which layers of a depth image it draws: exec.c depth_layers_drawn)
    TexBackend *b = tex_backend(t);
    b->gpu_owned = true;
    if (b->scalable) { bool whole = b->kept || (g_present_full && (b->shown || b->portrait)); b->sx = whole ? b->ax : g_rs_x; b->sy = whole ? b->ay : g_rs_y; }
}
void renderer_mark_gpu_owned(NvnTexture *t) {
    renderer_mark_target(t);
    ((TexBackend *)t->backend)->blank = 0;
}
bool renderer_is_gpu_owned(NvnTexture *t) { return tex_backend(t)->gpu_owned; }
void backend_pool_written(uint64_t addr, uint64_t size) { (void)addr; (void)size; }

// Host-produced texel data (decoded video, any thread): applied on the render thread at the texture's next use.
static void upload_rgba_now(NvnTexture *t, const void *rgba, uint32_t w, uint32_t h, uint32_t stride) {
    TexBackend *b = t->backend;
    if (!b) return;  // the game binds the texture before decoding into it; first frames may arrive earlier
    void *copy = malloc((size_t)stride * h);
    memcpy(copy, rgba, (size_t)stride * h);
    pthread_mutex_lock(&pending_lock);
    free(b->pending_rgba);
    b->pending_rgba = copy;
    b->pending_w = w; b->pending_h = h; b->pending_stride = stride;
    b->pending_nv12 = false;
    b->gpu_owned = true;
    pthread_mutex_unlock(&pending_lock);
}

// Decoded video as NV12 (runtime/hle/movie.c): the planes (half the bytes of RGBA) go to the GPU, which converts them
// into the texture (exec.c vk_convert_nv12) - swscale plus the RGBA upload cost mid-range CPUs most of a frame at the
// movies' 60 fps. false: a texture format this doesn't handle (the caller converts on the CPU).
static bool nv12_format_ok(VkFormat f) {
    return f == VK_FORMAT_R8G8B8A8_UNORM || f == VK_FORMAT_R8G8B8A8_SRGB || f == VK_FORMAT_B8G8R8A8_UNORM || f == VK_FORMAT_B8G8R8A8_SRGB;
}
static bool upload_nv12_now(NvnTexture *t, const void *nv12, uint32_t w, uint32_t h, uint32_t stride, uint32_t uv_off);
// Movie frames (runtime/hle/movie.c, the game thread): with the render thread on they are queued behind the lists
// already submitted (rqueue.c), as a copy.
void renderer_upload_rgba(NvnTexture *t, const void *rgba, uint32_t w, uint32_t h, uint32_t stride) {
    if (!rq_on()) { upload_rgba_now(t, rgba, w, h, stride); return; }
    if (!t->backend) return;
    size_t n = (size_t)stride * h;
    void *copy = malloc(n);
    memcpy(copy, rgba, n);
    rq_upload(t, RQ_UPLOAD_RGBA, copy, w, h, stride, 0);
}
bool renderer_upload_nv12(NvnTexture *t, const void *nv12, uint32_t w, uint32_t h, uint32_t stride, uint32_t uv_off) {
    if (!rq_on()) return upload_nv12_now(t, nv12, w, h, stride, uv_off);
    if (!t->backend) return true;
    if (!nv12_format_ok(vk_format(t->format))) return false;
    size_t n = (size_t)uv_off + (size_t)stride * (h / 2);
    void *copy = malloc(n);
    memcpy(copy, nv12, n);
    rq_upload(t, RQ_UPLOAD_NV12, copy, w, h, stride, uv_off);
    return true;
}
void backend_upload_now(NvnTexture *t, int kind, void *data, uint32_t w, uint32_t h, uint32_t stride, uint32_t uv_off) {
    if (kind == RQ_UPLOAD_RGBA) upload_rgba_now(t, data, w, h, stride);
    else upload_nv12_now(t, data, w, h, stride, uv_off);
    free(data);
}
static bool upload_nv12_now(NvnTexture *t, const void *nv12, uint32_t w, uint32_t h, uint32_t stride, uint32_t uv_off) {
    TexBackend *b = t->backend;
    if (!b) return true;  // (as renderer_upload_rgba: a frame before the texture is first bound is dropped)
    if (!nv12_format_ok(b->format)) return false;
    size_t n = (size_t)uv_off + (size_t)stride * (h / 2);
    void *copy = malloc(n);
    memcpy(copy, nv12, n);
    pthread_mutex_lock(&pending_lock);
    free(b->pending_rgba);
    b->pending_rgba = copy;
    b->pending_w = w; b->pending_h = h; b->pending_stride = stride;
    b->pending_nv12 = true;
    b->pending_uv_off = uv_off;
    b->gpu_owned = true;
    pthread_mutex_unlock(&pending_lock);
    return true;
}

// ================================================================== views
#define VIEW_TAB 16384
typedef struct { TexBackend *b; uint64_t k1, k2; VkImageView view; } ViewEnt;
static ViewEnt view_tab[VIEW_TAB];

// Views may still be referenced by submitted or pending work: destroyed once that has completed.
void vk_views_forget(TexBackend *b) { views_forget(b); }
uint32_t vk_view_gen;  // bumped whenever a cached view may be destroyed (exec.c's per-frame texture memo)
static void views_forget(TexBackend *b) {
    vk_view_gen++;
    for (int i = 0; i < VIEW_TAB; i++)
        if (view_tab[i].b == b) { defer((Dead){.view = view_tab[i].view}); view_tab[i].b = NULL; view_tab[i].view = VK_NULL_HANDLE; }
}

VkImageView vk_image_view(TexBackend *b, VkImageViewType type, VkFormat fmt, uint32_t lv0, uint32_t nlv, uint32_t ly0,
                          uint32_t nly, VkComponentMapping sw, VkImageAspectFlags aspect) {
    fmt = vk_view_format(b, fmt);  // (g_vk.lean_usage: only the listed formats)
    uint64_t k1 = (uint64_t)type | (uint64_t)fmt << 8 | (uint64_t)lv0 << 40 | (uint64_t)nlv << 48 | (uint64_t)aspect << 56;
    uint64_t k2 = (uint64_t)ly0 | (uint64_t)nly << 16 | (uint64_t)sw.r << 32 | (uint64_t)sw.g << 40 | (uint64_t)sw.b << 48 | (uint64_t)sw.a << 56;
    uint64_t h = ((uint64_t)(uintptr_t)b * 0x9E3779B97F4A7C15ull) ^ (k1 * 0xC2B2AE3D27D4EB4Full) ^ (k2 * 0x165667B19E3779F9ull);
    uint32_t slot = (uint32_t)(h ^ (h >> 32)) & (VIEW_TAB - 1);
    for (int probe = 0; probe < 16; probe++, slot = (slot + 1) & (VIEW_TAB - 1)) {
        ViewEnt *e = &view_tab[slot];
        if (e->b == b && e->k1 == k1 && e->k2 == k2) return e->view;
        if (!e->b) break;
    }
    extern uint64_t prof_views_created;
    prof_views_created++;
    VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = b->image, .viewType = type,
                                .format = fmt, .components = sw, .subresourceRange = {aspect, lv0, nlv, ly0, nly}};
    // (a view has its image's usage unless it says otherwise, and sRGB for one can't be stored to)
    VkImageViewUsageCreateInfo vu = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO, .usage = b->view_usage};
    if (b->view_usage && fmt != b->format) vi.pNext = &vu;
    VkImageView v;
    if (vkCreateImageView(g_vk.dev, &vi, NULL, &v) != VK_SUCCESS) {
        static int nfail;
        if (nfail++ < 20) LOG("[vk] view failed: type %d fmt %d (image fmt %d) levels %u+%u layers %u+%u\n", type, fmt, b->format, lv0, nlv, ly0, nly);
        return VK_NULL_HANDLE;
    }
    ViewEnt *e = &view_tab[slot];
    if (e->b) { defer((Dead){.view = e->view}); vk_view_gen++; }  // evict (16 probes taken)
    *e = (ViewEnt){b, k1, k2, v};
    return v;
}

static VkImageViewType view_type_for(int textype) {
    switch (textype) {
    case TEXTYPE_1D: return VK_IMAGE_VIEW_TYPE_1D;
    case TEXTYPE_3D: return VK_IMAGE_VIEW_TYPE_3D;
    case TEXTYPE_CUBE: return VK_IMAGE_VIEW_TYPE_CUBE;
    case TEXTYPE_2D_ARRAY: return VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    case TEXTYPE_CUBE_ARRAY: return VK_IMAGE_VIEW_TYPE_CUBE_ARRAY;
    case TEXTYPE_1D_ARRAY: return VK_IMAGE_VIEW_TYPE_1D_ARRAY;
    default: return VK_IMAGE_VIEW_TYPE_2D;
    }
}

static const VkComponentMapping IDENTITY = {VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
                                            VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY};

// Format views of a VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT image must stay in the image format's compatibility class:
// ordinary colour formats of the same texel size, a compressed format only with its own class (BCn / ASTC block size:
// unorm, snorm and sRGB twins). Anything else is invalid usage (the Metal side aborted on it: a texture pool slot whose
// texture was finalized and the address reused by another format, runtime/nvn/objects.c).
static int vk_color_bytes(VkFormat f) {  // texel size of an ordinary colour format, 0 = not one
    switch (f) {
    case VK_FORMAT_R8_UNORM: case VK_FORMAT_R8_SNORM: case VK_FORMAT_R8_UINT: case VK_FORMAT_R8_SINT: case VK_FORMAT_R8_SRGB:
        return 1;
    case VK_FORMAT_R16_UNORM: case VK_FORMAT_R16_SNORM: case VK_FORMAT_R16_UINT: case VK_FORMAT_R16_SINT:
    case VK_FORMAT_R16_SFLOAT: case VK_FORMAT_R8G8_UNORM: case VK_FORMAT_R8G8_SNORM: case VK_FORMAT_R8G8_UINT:
    case VK_FORMAT_R8G8_SINT: case VK_FORMAT_R8G8_SRGB: case VK_FORMAT_R4G4B4A4_UNORM_PACK16: case VK_FORMAT_B4G4R4A4_UNORM_PACK16:
    case VK_FORMAT_R5G6B5_UNORM_PACK16: case VK_FORMAT_B5G6R5_UNORM_PACK16: case VK_FORMAT_R5G5B5A1_UNORM_PACK16:
    case VK_FORMAT_B5G5R5A1_UNORM_PACK16: case VK_FORMAT_A1R5G5B5_UNORM_PACK16:
        return 2;
    case VK_FORMAT_R32_UINT: case VK_FORMAT_R32_SINT: case VK_FORMAT_R32_SFLOAT: case VK_FORMAT_R16G16_UNORM:
    case VK_FORMAT_R16G16_SNORM: case VK_FORMAT_R16G16_UINT: case VK_FORMAT_R16G16_SINT: case VK_FORMAT_R16G16_SFLOAT:
    case VK_FORMAT_R8G8B8A8_UNORM: case VK_FORMAT_R8G8B8A8_SNORM: case VK_FORMAT_R8G8B8A8_UINT: case VK_FORMAT_R8G8B8A8_SINT:
    case VK_FORMAT_R8G8B8A8_SRGB: case VK_FORMAT_B8G8R8A8_UNORM: case VK_FORMAT_B8G8R8A8_SRGB:
    case VK_FORMAT_A8B8G8R8_UNORM_PACK32: case VK_FORMAT_A8B8G8R8_SRGB_PACK32: case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
    case VK_FORMAT_A2B10G10R10_UINT_PACK32: case VK_FORMAT_A2R10G10B10_UNORM_PACK32: case VK_FORMAT_B10G11R11_UFLOAT_PACK32:
    case VK_FORMAT_E5B9G9R9_UFLOAT_PACK32:
        return 4;
    case VK_FORMAT_R32G32_UINT: case VK_FORMAT_R32G32_SINT: case VK_FORMAT_R32G32_SFLOAT: case VK_FORMAT_R16G16B16A16_UNORM:
    case VK_FORMAT_R16G16B16A16_SNORM: case VK_FORMAT_R16G16B16A16_UINT: case VK_FORMAT_R16G16B16A16_SINT:
    case VK_FORMAT_R16G16B16A16_SFLOAT:
        return 8;
    case VK_FORMAT_R32G32B32A32_UINT: case VK_FORMAT_R32G32B32A32_SINT: case VK_FORMAT_R32G32B32A32_SFLOAT:
        return 16;
    default:
        return 0;
    }
}
static int vk_block_class(VkFormat f) {  // compressed formats: one id per compatibility class, 0 = not compressed
    if (f >= VK_FORMAT_BC1_RGB_UNORM_BLOCK && f <= VK_FORMAT_BC7_SRGB_BLOCK) return 1 + (f - VK_FORMAT_BC1_RGB_UNORM_BLOCK) / 2;
    if (f >= VK_FORMAT_ASTC_4x4_UNORM_BLOCK && f <= VK_FORMAT_ASTC_12x12_SRGB_BLOCK) return 100 + (f - VK_FORMAT_ASTC_4x4_UNORM_BLOCK) / 2;
    return 0;
}
static bool vk_view_compatible(VkFormat image, VkFormat view) {
    if (image == view) return true;
    int ib = vk_color_bytes(image), vb = vk_color_bytes(view);
    if (ib || vb) return ib == vb;
    int ic = vk_block_class(image);
    return ic && ic == vk_block_class(view);
}

// Attachment view: one level; every layer of the view's range (array targets) or every slice of that level (3D
// targets, as a 2D array). *layers (if given): the layer count, for VkRenderingInfo.layerCount.
VkImageView vk_render_view(NvnTexture *t, const NvnTextureView *v, bool has_view, uint32_t *layers) {
    TexBackend *b = vk_tex(t, true);
    if (!has_view) v = NULL;
    if (layers) *layers = 1;
    VkFormat fmt = b->format;
    if (v && (v->setmask & 4) && !(b->aspect & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT))) {
        VkFormat vf = fmt_of(v->format).vf;
        if (vk_format(t->format) == b->format) fmt = vf;  // (fallback images keep their own format)
    }
    uint32_t lv0 = v && (v->setmask & 1) ? v->base_level : 0;
    if (lv0 >= b->levels) lv0 = b->levels - 1;
    bool is3d = b->base_type == VK_IMAGE_VIEW_TYPE_3D;
    if (is3d && b->aspect != VK_IMAGE_ASPECT_COLOR_BIT) return VK_NULL_HANDLE;  // (2D array views: colour images only)
    uint32_t total = is3d ? (b->depth >> lv0 ? b->depth >> lv0 : 1) : b->layers;
    uint32_t ly0 = v && (v->setmask & 2) ? v->min_layer : 0;
    if (ly0 >= total) ly0 = total - 1;
    uint32_t nly = v && (v->setmask & 2) && v->num_layers ? v->num_layers : total - ly0;
    if (ly0 + nly > total) nly = total - ly0;
    if (layers) *layers = nly;
    VkImageViewType type = is3d || nly > 1 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
    return vk_image_view(b, type, fmt, lv0, 1, ly0, nly, IDENTITY, b->aspect);
}

// A scalable texture's scale as a whole number of mip levels: 1 at 2x, 2 at 4x (allocated and drawn at that scale on
// both axes); 0 at 1x and at any other scale (1.5x, 3x, Match display, Dynamic's part of the image).
uint32_t vk_pyramid_shift(const TexBackend *b) {
    if (!b || !b->scalable || b->ax != b->ay || b->sx != b->ax || b->sy != b->ay) return 0;
    return b->ax == 2.0f ? 1 : b->ax == 4.0f ? 2 : 0;
}

// The GPU culling's view of a depth pyramid drawn at 2x / 4x (exec.c texture_info, #412): the image's levels from
// log2(scale) on. Pokemon Z-A tests an object against the pyramid's level whose texels cover its size on screen. At 2x
// that level holds twice the texels, each covering a quarter of what the game's does - too small to take the farthest
// depth over the object's area - and low grass at mid range was culled as hidden (more of it at 3x and 4x, none at 1x).
// One level down the 2x pyramid has the game's size and coverage at every level, texel for texel; the shader reads it
// unscaled. NULL when there is no such view.
VkImageView vk_view_pyramid(NvnTexture *t, const NvnTextureView *v, bool has_view, int want_textype) {
    TexBackend *b = t ? (TexBackend *)t->backend : NULL;
    uint32_t k = vk_pyramid_shift(b);
    if (!k || b->levels <= k) return VK_NULL_HANDLE;
    NvnTextureView sv;
    if (has_view) sv = *v;
    else memset(&sv, 0, sizeof sv);
    if (!(sv.setmask & 1)) sv.base_level = 0, sv.num_levels = 0;
    sv.setmask |= 1;
    sv.base_level += k;
    return vk_view(t, &sv, true, false, want_textype);
}

// render: attachment view (vk_render_view). Otherwise a sampled view of type want_textype (TEXTYPE_*),
// with the NVN component swizzle, converting between compatible types the way renderer.m does.
VkImageView vk_view(NvnTexture *t, const NvnTextureView *v, bool has_view, bool render, int want_textype) {
    if (render) return vk_render_view(t, v, has_view, NULL);
    TexBackend *b = vk_tex(t, render);
    if (!has_view) v = NULL;
    VkFormat fmt = b->format;
    if (v && (v->setmask & 4) && !(b->aspect & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT))) {
        VkFormat vf = fmt_of(v->format).vf;
        if (vk_format(t->format) == b->format && vf != fmt) {  // (fallback images keep their own format)
            if (vk_view_compatible(fmt, vf)) fmt = vf;
            else {
                static int nlog;
                if (!nlog++)
                    LOG("[vk] texture %ux%u fmt %#x (vk %d) can't be viewed as nvn %#x (vk %d): its own format instead "
                        "(logged once)\n", t->width, t->height, t->format, b->format, v->format, vf);
            }
        }
    }
    uint32_t lv0 = v && (v->setmask & 1) ? v->base_level : 0;
    uint32_t nlv = v && (v->setmask & 1) && v->num_levels ? v->num_levels : b->levels - (lv0 < b->levels ? lv0 : 0);
    uint32_t ly0 = v && (v->setmask & 2) ? v->min_layer : 0;
    uint32_t nly = v && (v->setmask & 2) && v->num_layers ? v->num_layers : b->layers - (ly0 < b->layers ? ly0 : 0);
    if (b->text_k) lv0 = 0, nlv = b->levels;  // (its second level isn't the game's: text_upload)
    if (lv0 >= b->levels) lv0 = b->levels - 1;
    if (lv0 + nlv > b->levels) nlv = b->levels - lv0;
    if (ly0 >= b->layers) ly0 = b->layers - 1;
    if (ly0 + nly > b->layers) nly = b->layers - ly0;
    VkImageAspectFlags aspect = b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT ? VK_IMAGE_ASPECT_DEPTH_BIT : b->aspect;
    // NVN depth/stencil mode STENCIL (view, else texture): the stencil values (the shader declares a usampler)
    if ((b->aspect & VK_IMAGE_ASPECT_STENCIL_BIT) && (v && (v->setmask & 16) ? v->ds_mode : t->ds_mode) == 1)
        aspect = VK_IMAGE_ASPECT_STENCIL_BIT;
    VkComponentMapping sw = IDENTITY;
    if (!(b->aspect & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) && b->samples == 1) {
        const uint8_t *s = v && (v->setmask & 8) ? v->swizzle : t->swizzle;
        uint8_t c[4];
        for (int i = 0; i < 4; i++) c[i] = s[i] <= 5 ? s[i] : (uint8_t)(2 + i);
        if (c[0] || c[1] || c[2] || c[3]) {  // never set: identity
            if (fmt_of(t->format).alpha_one)
                for (int i = 0; i < 4; i++) if (c[i] == 5) c[i] = 1;
            // NVN swizzle 0 zero, 1 one, 2..5 r,g,b,a == VkComponentSwizzle - 1
            sw = (VkComponentMapping){(VkComponentSwizzle)(c[0] + 1), (VkComponentSwizzle)(c[1] + 1), (VkComponentSwizzle)(c[2] + 1),
                                      (VkComponentSwizzle)(c[3] + 1)};
        } else if (fmt_of(t->format).alpha_one) {
            sw.a = VK_COMPONENT_SWIZZLE_ONE;
        }
    }
    VkImageViewType want = view_type_for(want_textype);
    VkImageViewType have = b->base_type;
    if (b->samples > 1) return vk_dummy_view(want_textype);  // multisampled images can't be sampled as 2D
    if (want == have) {
        if (have == VK_IMAGE_VIEW_TYPE_CUBE) nly = 6;
        return vk_image_view(b, want, fmt, lv0, nlv, ly0, nly, sw, aspect);
    }
    if (want == VK_IMAGE_VIEW_TYPE_2D && (have == VK_IMAGE_VIEW_TYPE_2D_ARRAY || have == VK_IMAGE_VIEW_TYPE_CUBE))
        return vk_image_view(b, want, fmt, lv0, nlv, ly0, 1, sw, aspect);
    if (want == VK_IMAGE_VIEW_TYPE_2D_ARRAY && (have == VK_IMAGE_VIEW_TYPE_2D || have == VK_IMAGE_VIEW_TYPE_CUBE))
        return vk_image_view(b, want, fmt, lv0, nlv, ly0, have == VK_IMAGE_VIEW_TYPE_CUBE ? nly : 1, sw, aspect);
    if (want == VK_IMAGE_VIEW_TYPE_CUBE && have == VK_IMAGE_VIEW_TYPE_2D_ARRAY && b->layers >= 6 && b->width == b->height)
        return vk_image_view(b, want, fmt, lv0, nlv, ly0 + 6 <= b->layers ? ly0 : 0, 6, sw, aspect);
    if (want == VK_IMAGE_VIEW_TYPE_1D_ARRAY && have == VK_IMAGE_VIEW_TYPE_1D)
        return vk_image_view(b, want, fmt, lv0, nlv, 0, 1, sw, aspect);
    static int nlog;
    if (nlog++ < 30) LOG("[tex] type mismatch: want %d have %d (%ux%ux%u target %u fmt %#x layers %u)\n", want, have, t->width,
                         t->height, t->depth, t->target, t->format, b->layers);
    return vk_dummy_view(want_textype);
}

// Images shaders write by handle (exec.c store_begin): the shaders declare them all as r32ui, the one format every device
// can store to. The game's R32_UINT images are written themselves. Its R11G11B10F ones (often not storable, and as
// another format only with flags that cost their compression, or not at all on Direct3D 12) get an R32_UINT image beside
// them, with their texels copied over before and after: same bits, any driver.
static bool store_create(TexBackend *d, uint32_t w, uint32_t h, uint32_t layers) {
    VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = VK_FORMAT_R32_UINT,
                            .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = layers, .samples = VK_SAMPLE_COUNT_1_BIT,
                            .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                                                       VK_IMAGE_USAGE_TRANSFER_DST_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    VkImage im;
    VmaAllocation m;
    if (vmaCreateImage(g_vk.vma, &ci, &ai, &im, &m, NULL) != VK_SUCCESS) return false;
    *d = (TexBackend){.image = im, .mem = m, .format = ci.format, .base_type = VK_IMAGE_VIEW_TYPE_2D_ARRAY, .width = w, .height = h,
                      .depth = 1, .layers = layers, .levels = 1, .samples = 1, .aspect = VK_IMAGE_ASPECT_COLOR_BIT, .gpu_owned = true};
    vk_image_init_layout(vk_upload_cmd(), im, d->aspect);
    return true;
}

TexBackend *vk_store_image(NvnTexture *t) {
    TexBackend *b = vk_tex(t, false);  // (its contents from the CPU first, if it has any: a shader may write a part)
    if ((t->target != 1 && t->target != 4) || b->scalable || b->samples != 1 || b->hd || b->shadow_k > 1) return NULL;
    if (b->format == VK_FORMAT_R32_UINT) return b->view_usage ? b : NULL;
    if (b->format != VK_FORMAT_B10G11R11_UFLOAT_PACK32) return NULL;
    if (!b->store) {
        TexBackend *d = calloc(1, sizeof *d);
        if (!store_create(d, b->width, b->height, b->layers)) { free(d); return NULL; }
        b->store = d;
    }
    return b->store;
}

VkImageView vk_store_view(TexBackend *b) {
    static TexBackend none;
    if (!b) {
        if (!none.image && !store_create(&none, 1, 1, 1)) return VK_NULL_HANDLE;
        b = &none;
    }
    return vk_image_view(b, VK_IMAGE_VIEW_TYPE_2D_ARRAY, VK_FORMAT_R32_UINT, 0, 1, 0, b->layers, IDENTITY, VK_IMAGE_ASPECT_COLOR_BIT);
}

// 1x1 black textures for unbound slots, per type
VkImageView vk_dummy_view(int textype) {
    static TexBackend dummies[10];
    static VkImageView views[10];
    if (textype < 0 || textype >= 10) textype = TEXTYPE_2D;
    if (views[textype]) return views[textype];
    TexBackend *b = &dummies[textype];
    VkImageViewType vt = view_type_for(textype);
    bool cube = vt == VK_IMAGE_VIEW_TYPE_CUBE || vt == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY;
    VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .flags = cube ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0,
                            .imageType = vt == VK_IMAGE_VIEW_TYPE_3D ? VK_IMAGE_TYPE_3D
                                       : vt == VK_IMAGE_VIEW_TYPE_1D || vt == VK_IMAGE_VIEW_TYPE_1D_ARRAY ? VK_IMAGE_TYPE_1D : VK_IMAGE_TYPE_2D,
                            .format = VK_FORMAT_R8G8B8A8_UNORM, .extent = {1, 1, 1}, .mipLevels = 1, .arrayLayers = cube ? 6 : 1,
                            .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
                            .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    VK_CHECK(vmaCreateImage(g_vk.vma, &ci, &ai, &b->image, &b->mem, NULL));
    VkCommandBuffer cb = vk_upload_cmd();
    vk_image_init_layout(cb, b->image, VK_IMAGE_ASPECT_COLOR_BIT);
    float dv = ENV("LARECOMP_DUMMY_WHITE") ? 1.0f : 0.0f;  // (debug: white dummies)
    VkClearColorValue zero = {{dv, dv, dv, dv}};
    VkImageSubresourceRange all = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, cube ? 6 : 1};
    rec_CmdClearColorImage(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &all);
    b->format = VK_FORMAT_R8G8B8A8_UNORM;
    b->levels = 1;
    b->layers = cube ? 6 : 1;
    views[textype] = vk_image_view(b, vt, b->format, 0, 1, 0, cube ? 6 : 1, IDENTITY, VK_IMAGE_ASPECT_COLOR_BIT);
    return views[textype];
}

// Depth compare (sampler*Shadow) needs a view whose format has SAMPLED_IMAGE_DEPTH_COMPARISON: the RGBA8 dummy above
// has not (VUID-vkCmdDrawIndexed-None-06479). Shadow slots with nothing usable bound get a 1x1 depth image instead,
// cleared to 1.0: the farthest depth, so a less / less-equal compare reads it as lit (no shadow), as an empty shadow
// map would. D32_SFLOAT where it can be compared, else D16_UNORM. 3D (no shadow form) and 1D (depth 1D images are not
// required) types keep the colour dummy.
bool vk_format_depth_compare(VkFormat f) {
    static VkFormat fs[16];
    static int8_t ok[16];
    static int n;
    for (int i = 0; i < n; i++) if (fs[i] == f) return ok[i];
    VkFormatProperties3 p3 = {.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_3};
    VkFormatProperties2 p2 = {.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2, .pNext = &p3};
    vkGetPhysicalDeviceFormatProperties2(g_vk.phys, f, &p2);
    bool r = (p3.optimalTilingFeatures & VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_DEPTH_COMPARISON_BIT) != 0;
    if (n < 16) { fs[n] = f; ok[n++] = r; }
    return r;
}

// t's sampled image can be read with a depth compare (a depth image of a comparable format)
bool vk_tex_depth_compare(NvnTexture *t) {
    TexBackend *b = t ? (TexBackend *)t->backend : NULL;
    return b && (b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) && vk_format_depth_compare(b->format);
}

VkImageView vk_dummy_depth_view(int textype) {
    static TexBackend dummies[10];
    static VkImageView views[10];
    if (textype < 0 || textype >= 10) textype = TEXTYPE_2D;
    if (views[textype]) return views[textype];
    VkImageViewType vt = view_type_for(textype);
    if (vt != VK_IMAGE_VIEW_TYPE_2D && vt != VK_IMAGE_VIEW_TYPE_2D_ARRAY && vt != VK_IMAGE_VIEW_TYPE_CUBE &&
        vt != VK_IMAGE_VIEW_TYPE_CUBE_ARRAY)
        return vk_dummy_view(textype);
    static VkFormat df;
    if (!df) {
        df = vk_format_depth_compare(VK_FORMAT_D32_SFLOAT) ? VK_FORMAT_D32_SFLOAT : VK_FORMAT_D16_UNORM;
        LOG("[vk] shadow slot dummy: 1x1 %s cleared to 1.0\n", df == VK_FORMAT_D32_SFLOAT ? "D32_SFLOAT" : "D16_UNORM");
    }
    bool cube = vt == VK_IMAGE_VIEW_TYPE_CUBE || vt == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY;
    uint32_t layers = cube ? 6 : 1;
    TexBackend *b = &dummies[textype];
    VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .flags = cube ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0,
                            .imageType = VK_IMAGE_TYPE_2D, .format = df, .extent = {1, 1, 1}, .mipLevels = 1,
                            .arrayLayers = layers, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
                            .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    if (vmaCreateImage(g_vk.vma, &ci, &ai, &b->image, &b->mem, NULL) != VK_SUCCESS) {
        LOG("[vk] shadow slot dummy: depth image creation failed, the colour dummy instead\n");
        return views[textype] = vk_dummy_view(textype);
    }
    VkCommandBuffer cb = vk_upload_cmd();
    vk_image_init_layout(cb, b->image, VK_IMAGE_ASPECT_DEPTH_BIT);
    VkClearDepthStencilValue one = {1.0f, 0};
    VkImageSubresourceRange all = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, layers};
    rec_CmdClearDepthStencilImage(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, &one, 1, &all);
    VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                           .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                           .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
    rec_CmdPipelineBarrier2(cb, &di);
    b->format = df;
    b->levels = 1;
    b->layers = layers;
    b->aspect = VK_IMAGE_ASPECT_DEPTH_BIT;
    views[textype] = vk_image_view(b, vt, df, 0, 1, 0, layers, IDENTITY, VK_IMAGE_ASPECT_DEPTH_BIT);
    if (!views[textype]) views[textype] = vk_dummy_view(textype);
    return views[textype];
}

// Throwaway color attachment for passes that have none (exec.c begin_pass, Intel only): R8, at least w x h (the pass's
// render area: the attachments' level extent, which Dynamic resolution's sub-rect lies inside), never sampled; its
// contents are don't-care. One image per sample count, grown to the largest render area seen (the outgrown one is
// destroyed once the submissions that may use it are done), so changing render scales don't pile up images. Only the
// image is kept: its view comes from the view table on each use, like a game target's (a cached handle could be
// evicted from that table and destroyed under us). Called by the translating thread only (the render thread, or the
// game's GPU thread with LARECOMP_RENDER_THREAD=0), as vk_dummy_view and the view table are.
VkImageView vk_dummy_color_view(uint32_t w, uint32_t h, uint32_t samples) {
    static TexBackend imgs[5];  // samples 1, 2, 4, 8, 16
    int k = 0;
    while (k < 4 && (1u << k) < samples) k++;
    TexBackend *b = &imgs[k];
    if (!b->image || b->width < w || b->height < h || b->samples != samples) {
        if (b->width > w) w = b->width;
        if (b->height > h) h = b->height;
        VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
                                .format = VK_FORMAT_R8_UNORM, .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1,
                                .samples = (VkSampleCountFlagBits)samples, .tiling = VK_IMAGE_TILING_OPTIMAL,
                                .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        VkImage img;
        VmaAllocation mem;
        if (vmaCreateImage(g_vk.vma, &ci, &ai, &img, &mem, NULL) != VK_SUCCESS) return VK_NULL_HANDLE;
        if (b->image) { views_forget(b); defer((Dead){.img = b->image, .mem = b->mem}); }
        vk_image_init_layout(vk_upload_cmd(), img, VK_IMAGE_ASPECT_COLOR_BIT);
        *b = (TexBackend){.image = img, .mem = mem, .format = VK_FORMAT_R8_UNORM, .base_type = VK_IMAGE_VIEW_TYPE_2D,
                          .width = w, .height = h, .depth = 1, .layers = 1, .levels = 1, .samples = samples,
                          .aspect = VK_IMAGE_ASPECT_COLOR_BIT, .gpu_owned = true};
        LOG("[vk] placeholder color attachment %ux%u (samples %u) for passes without one\n", w, h, samples);
    }
    return vk_image_view(b, VK_IMAGE_VIEW_TYPE_2D, b->format, 0, 1, 0, 1, IDENTITY, VK_IMAGE_ASPECT_COLOR_BIT);
}

// ================================================================== samplers
static VkCompareOp compare_op(uint32_t f) {
    switch (f) {
    case 1: return VK_COMPARE_OP_NEVER;
    case 2: return VK_COMPARE_OP_LESS;
    case 3: return VK_COMPARE_OP_EQUAL;
    case 4: return VK_COMPARE_OP_LESS_OR_EQUAL;
    case 5: return VK_COMPARE_OP_GREATER;
    case 6: return VK_COMPARE_OP_NOT_EQUAL;
    case 7: return VK_COMPARE_OP_GREATER_OR_EQUAL;
    default: return VK_COMPARE_OP_ALWAYS;
    }
}

// Sampler settings that change while playing - F1's Texture filtering, the render scale - make every sampler again at
// its next use (NvnSamplerDesc.backend_gen), through a table by contents: the samplers made before stay alive for the
// work in flight, and come back when the settings do.
//  - Texture filtering High (g_settings.aniso16): 16x anisotropic, and linear between mip levels where the game asks
//    for the nearest level (trilinear: no visible bands where the ground's detail steps down).
//  - A frame drawn smaller than its place in the window (25-75%, Dynamic's lower steps, upscaled by FSR or bilinear):
//    the textures' mip bias by log2 of the ratio, in half steps down to -2, so their detail is the window's, as
//    upscalers ask. Only the game's material samplers (sample_bias_ok). LARECOMP_NO_LOD_BIAS=1: off.
static uint32_t samp_gen = 1;
static float samp_bias;  // (<= 0)
static bool samp_high;

// (render thread, each presented frame: device.c) ratio = the frame's lines per window line of its image
void vk_sampler_settings(double ratio) {
    static int off = -1;
    if (off < 0) off = ENV("LARECOMP_NO_LOD_BIAS") != NULL;
    float bias = off || !(ratio > 0 && ratio < 1) ? 0 : fmaxf(-2.0f, roundf((float)log2(ratio) * 2) / 2);
    if (bias == samp_bias && g_settings.aniso16 == samp_high) return;
    LOG("[vk] samplers: mip bias %.1f, texture filtering %s\n", bias, g_settings.aniso16 ? "high" : "game's");
    samp_bias = bias, samp_high = g_settings.aniso16;
    samp_gen++;
}

static bool sample_bias_ok(const NvnSamplerDesc *d);
static VkSampler sampler_make(const NvnSamplerDesc *d, float extra);
static VkSampler sampler_cached(const NvnSamplerDesc *d, float extra) {  // extra: the mip bias, for those sample_bias_ok lets have one
    typedef struct { NvnSamplerDesc k; float bias; bool high; VkSampler s; } Ent;
    static Ent tab[4096];
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    NvnSamplerDesc k;
    memset(&k, 0, sizeof k);
    memcpy(&k, d, offsetof(NvnSamplerDesc, backend));  // (the contents: not the cache fields, nor padding)
    uint64_t h = 0xcbf29ce484222325ull ^ (uint64_t)(extra * -2) ^ (uint64_t)samp_high << 4;
    for (size_t i = 0; i < offsetof(NvnSamplerDesc, backend); i++) { h ^= ((const uint8_t *)&k)[i]; h *= 0x100000001B3ull; }
    pthread_mutex_lock(&lock);
    VkSampler s = VK_NULL_HANDLE;
    for (uint32_t n = 0, i = (uint32_t)h & 4095; n < 4096 && !s; n++, i = (i + 1) & 4095) {
        if (!tab[i].s) tab[i] = (Ent){k, extra, samp_high, s = sampler_make(&k, extra)};
        else if (tab[i].bias == extra && tab[i].high == samp_high && !memcmp(&tab[i].k, &k, offsetof(NvnSamplerDesc, backend)))
            s = tab[i].s;
    }
    if (!s) s = sampler_make(&k, extra);  // shortcut: a full table makes uncached samplers (thousands - not seen); grow it then
    pthread_mutex_unlock(&lock);
    return s;
}

VkSampler vk_sampler(NvnSamplerDesc *d) {
    if (!d->backend || d->backend_gen != samp_gen) d->backend = (void *)sampler_cached(d, samp_bias), d->backend_gen = samp_gen;
    return (VkSampler)d->backend;
}

// The same without the upscaler's mip bias (exec.c drawn_over). Found again by the one with it: samplers are never destroyed,
// and one stands for its contents and settings (NvnSamplerDesc has no room for a second)
VkSampler vk_sampler_plain(NvnSamplerDesc *d) {
    VkSampler s = vk_sampler(d);
    if (samp_bias == 0 || !sample_bias_ok(d)) return s;
    static _Thread_local struct { VkSampler from, to; } memo[64];
    uint32_t i = (uint32_t)(((uint64_t)s * 0x9E3779B97F4A7C15ull) >> 58);
    if (memo[i].from != s) memo[i].to = sampler_cached(d, 0), memo[i].from = s;
    return memo[i].to;
}

// The game's own material textures: mipmapped, linearly filtered, tiled (repeat / mirrored repeat in u or v). Not the
// post effects', the depth pyramid's or the UI's, which clamp at their edges - the first two read chosen levels
// (textureLod), which a sampler's bias moves too. (Pokémon Z-A asks for no anisotropy anywhere: that can't tell them.)
static bool sample_bias_ok(const NvnSamplerDesc *d) {
    bool tiled = d->wrap[0] == 1 || d->wrap[0] == 6 || d->wrap[1] == 1 || d->wrap[1] == 6;
    return (d->min_filter == 3 || d->min_filter == 5) && tiled && !d->compare_mode && !d->reduction;
}

// Does it read only the texels next to a coordinate, and at the edge for one below 0 (exec.c reads_in_part)? Not one that
// repeats or mirrors, nor one with anisotropy: the game's own or sampler_make's
bool vk_sampler_local(const NvnSamplerDesc *d) {
    for (int i = 0; i < 2; i++) if (d->wrap[i] != 0 && d->wrap[i] != 7 && d->wrap[i] != 4 && d->wrap[i] != 5) return false;
    return d->max_aniso <= 1 && !(samp_high && (d->min_filter == 3 || d->min_filter == 5) && !d->compare_mode);
}

static VkSampler sampler_make(const NvnSamplerDesc *d, float extra) {
    VkSamplerCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    si.magFilter = d->mag_filter == 1 ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    uint32_t mf = d->min_filter;
    if (samp_high && mf == 3 && !d->compare_mode && !d->reduction) mf = 5;  // (High: trilinear)
    si.minFilter = (mf == 1 || mf == 3 || mf == 5) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    si.mipmapMode = mf == 4 || mf == 5 ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    VkSamplerAddressMode modes[3];
    bool border = false;
    for (int i = 0; i < 3; i++) {
        switch (d->wrap[i]) {
        case 0: case 7: modes[i] = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE; break;
        case 1: modes[i] = VK_SAMPLER_ADDRESS_MODE_REPEAT; break;
        case 2: case 3: modes[i] = VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE; break;
        case 4: case 5: modes[i] = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER; border = true; break;
        case 6: modes[i] = VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT; break;
        default: modes[i] = VK_SAMPLER_ADDRESS_MODE_REPEAT;
        }
    }
    si.addressModeU = modes[0]; si.addressModeV = modes[1]; si.addressModeW = modes[2];
    si.minLod = d->lod_min;
    si.maxLod = d->lod_max > 1000 ? VK_LOD_CLAMP_NONE : d->lod_max;
    if (mf <= 1) si.maxLod = si.minLod + 0.25f;  // not mipmapped: stay on the base level
    if (si.maxLod < si.minLod) si.maxLod = si.minLod;
    si.mipLodBias = d->lod_bias + (sample_bias_ok(d) ? extra : 0);
    if (d->max_aniso > 1) { si.anisotropyEnable = VK_TRUE; si.maxAnisotropy = fminf(d->max_aniso, 16); }
    // (setting aniso16: every mipmapped, linearly filtered sampler at 16x - ground and walls stay sharp at grazing
    // angles; the Switch games mostly ask for 1-4x to save bandwidth. Not shadow / depth-compare samplers.)
    if (samp_high && mf == 5 && !d->compare_mode && g_vk.props.limits.maxSamplerAnisotropy >= 16) {
        si.anisotropyEnable = VK_TRUE;
        si.maxAnisotropy = 16;
    }
    static float lodmin = -1;
    if (lodmin < 0) lodmin = ENV("LARECOMP_LOD_MIN") ? (float)atof(ENV("LARECOMP_LOD_MIN")) : 0;
    if (lodmin > 0 && mf > 1) si.minLod = fmaxf(si.minLod, lodmin);
    static int stest = -1;
    if (stest < 0) stest = ENV("LARECOMP_SAMPLER_TEST") != NULL;
    if (stest && mf > 1) { si.minLod = 0; si.maxLod = VK_LOD_CLAMP_NONE; si.anisotropyEnable = VK_TRUE; si.maxAnisotropy = 16; }
    if (d->compare_mode) {
        si.compareEnable = VK_TRUE;
        si.compareOp = ENV("LARECOMP_NO_SHADOW") ? VK_COMPARE_OP_ALWAYS : compare_op(d->compare_func);
    }
    VkSamplerCustomBorderColorCreateInfoEXT cb = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CUSTOM_BORDER_COLOR_CREATE_INFO_EXT};
    if (border) {
        const float *c = d->border;
        if (c[0] == 0 && c[1] == 0 && c[2] == 0 && c[3] == 0) si.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
        else if (c[0] == 0 && c[1] == 0 && c[2] == 0 && c[3] == 1) si.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
        else if (c[0] == 1 && c[1] == 1 && c[2] == 1 && c[3] == 1) si.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE;
        else if (g_vk.custom_border) {
            memcpy(cb.customBorderColor.float32, c, 16);
            si.borderColor = VK_BORDER_COLOR_FLOAT_CUSTOM_EXT;
            si.pNext = &cb;
        } else si.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
    }
    // NVN reduction filter (AVERAGE 0, MIN 1, MAX 2 == VkSamplerReductionMode): Pokémon Z-A builds its hierarchical-Z
    // pyramid with a MIN-filtered linear fetch (the farthest of 4 reversed depths) - averaged, the coarse levels came
    // out too near and its GPU culling hid small props (planters) at mid range.
    VkSamplerReductionModeCreateInfo rm = {.sType = VK_STRUCTURE_TYPE_SAMPLER_REDUCTION_MODE_CREATE_INFO};
    if (d->reduction == 1 || d->reduction == 2) {
        rm.reductionMode = d->reduction == 1 ? VK_SAMPLER_REDUCTION_MODE_MIN : VK_SAMPLER_REDUCTION_MODE_MAX;
        rm.pNext = si.pNext;
        si.pNext = &rm;
        static int logged;
        if (!logged++) LOG("[vk] sampler reduction filter %u (min filter %u)\n", d->reduction, d->min_filter);
    }
    VkSampler s;
    VK_CHECK(vkCreateSampler(g_vk.dev, &si, NULL, &s));
    if (ENV("LARECOMP_LOG_SAMPLERS")) {  // (diagnostics: the samplers made, and the mip bias each got)
        static int n;
        if (n++ < 400) LOG("[smp] min %u mag %u aniso %.0f bias %.2f lod %.1f-%.1f cmp %u red %u wrap %u%u -> extra %.1f\n",
                           d->min_filter, d->mag_filter, d->max_aniso, d->lod_bias, d->lod_min, d->lod_max, d->compare_mode,
                           d->reduction, d->wrap[0], d->wrap[1], sample_bias_ok(d) ? extra : 0);
    }
    return s;
}

// A sampler made of the game's with something changed: n, cached by contents
static VkSampler sampler_changed(const NvnSamplerDesc *n) {
    static NvnSamplerDesc tab[256];
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < offsetof(NvnSamplerDesc, backend); i++) { h ^= ((const uint8_t *)n)[i]; h *= 0x100000001B3ull; }
    pthread_mutex_lock(&lock);
    VkSampler s = VK_NULL_HANDLE;
    for (uint32_t k = 0, i = (uint32_t)h & 255; k < 256; k++, i = (i + 1) & 255) {
        if (!tab[i].backend) { tab[i] = *n; s = vk_sampler(&tab[i]); break; }
        if (!memcmp(&tab[i], n, offsetof(NvnSamplerDesc, backend))) { s = vk_sampler(&tab[i]); break; }
    }
    pthread_mutex_unlock(&lock);
    return s;
}

// The sampler for a texture with an integer format (exec.c texture_info): d with nearest filtering and no anisotropy -
// Vulkan can't filter integer formats linearly (Maxwell fetches them unfiltered).
VkSampler vk_sampler_nearest(const NvnSamplerDesc *d) {
    NvnSamplerDesc n = *d;
    n.backend = NULL;
    n.mag_filter = 0;
    n.min_filter = d->min_filter <= 1 ? 0 : 2;  // (mipmapped: nearest level, as linear between levels is filtering too)
    n.max_aniso = 0;
    if (n.mag_filter == d->mag_filter && n.min_filter == d->min_filter && d->max_aniso <= 1) return vk_sampler((NvnSamplerDesc *)d);
    VkSampler s = sampler_changed(&n);
    return s ? s : vk_default_sampler(false);  // (table full: hundreds of integer samplers - not seen)
}

// The sampler for a glyph cache's larger image (text_upload): the game's, which reads one level, moving on to the half
// size level as the letters are drawn smaller than 3/5 of the larger image. Nearer than that a texel still counts.
VkSampler vk_sampler_text(const NvnSamplerDesc *d) {
    if (d->min_filter != 1) return vk_sampler((NvnSamplerDesc *)d);
    NvnSamplerDesc n = *d;
    n.backend = NULL;
    n.min_filter = 5;  // (linear, linear between levels)
    n.lod_min = 0, n.lod_max = 1, n.lod_bias = -0.75f;
    VkSampler s = sampler_changed(&n);
    return s ? s : vk_sampler((NvnSamplerDesc *)d);
}

// The numeric type of a sampled view of t (the format vk_view picks): 0 float / normalized, 1 unsigned integer, 2
// signed integer. The shader declares a usampler / isampler for those (exec.c, ShaderKey.stencil_slots / sint_slots).
int vk_view_int_kind(NvnTexture *t, const NvnTextureView *v, bool has_view) {
    VkFormat fmt = vk_format(t->format);
    TexBackend *b = (TexBackend *)t->backend;
    if (b && b->aspect & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) return 0;  // (stencil: ds_mode)
    if (b && b->format != fmt) fmt = b->format;  // (fallback images keep their own format)
    else if (has_view && v && (v->setmask & 4)) fmt = fmt_of(v->format).vf;
    switch (fmt) {
    case VK_FORMAT_R8_UINT: case VK_FORMAT_R8G8_UINT: case VK_FORMAT_R8G8B8A8_UINT: case VK_FORMAT_B8G8R8A8_UINT:
    case VK_FORMAT_A8B8G8R8_UINT_PACK32: case VK_FORMAT_A2B10G10R10_UINT_PACK32: case VK_FORMAT_A2R10G10B10_UINT_PACK32:
    case VK_FORMAT_R16_UINT: case VK_FORMAT_R16G16_UINT: case VK_FORMAT_R16G16B16A16_UINT: case VK_FORMAT_R32_UINT:
    case VK_FORMAT_R32G32_UINT: case VK_FORMAT_R32G32B32_UINT: case VK_FORMAT_R32G32B32A32_UINT: case VK_FORMAT_S8_UINT:
        return 1;
    case VK_FORMAT_R8_SINT: case VK_FORMAT_R8G8_SINT: case VK_FORMAT_R8G8B8A8_SINT: case VK_FORMAT_B8G8R8A8_SINT:
    case VK_FORMAT_A8B8G8R8_SINT_PACK32: case VK_FORMAT_A2B10G10R10_SINT_PACK32: case VK_FORMAT_A2R10G10B10_SINT_PACK32:
    case VK_FORMAT_R16_SINT: case VK_FORMAT_R16G16_SINT: case VK_FORMAT_R16G16B16A16_SINT: case VK_FORMAT_R32_SINT:
    case VK_FORMAT_R32G32_SINT: case VK_FORMAT_R32G32B32_SINT: case VK_FORMAT_R32G32B32A32_SINT:
        return 2;
    default: return 0;
    }
}

VkSampler vk_default_sampler(bool linear) {
    static VkSampler s[2];
    if (!s[linear]) {
        VkSamplerCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
                                  .magFilter = linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST,
                                  .minFilter = linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST,
                                  .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                                  .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                                  .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .maxLod = 0.25f};
        VK_CHECK(vkCreateSampler(g_vk.dev, &si, NULL, &s[linear]));
    }
    return s[linear];
}

void backend_texture_view_format(NvnTexture *t, uint32_t format) { (void)t; (void)format; }  // (images are made mutable-format)
