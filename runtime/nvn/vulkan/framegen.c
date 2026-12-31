// Frame generation: the made frames. See vk_framegen.h; fg_present.c shows them.
//
// Between the game's last picture and the new one, both before their HUD (exec.c's snapshots, made for HDR first), an
// engine makes the frames in between; then the new picture's HUD is laid over them, unmoved. Two engines: NVIDIA's DLSS Frame
// Generation (dlaa.c vk_dlssg_record), which also gets the scene's depth and motion, where the card and its file allow it, and
// the built-in one, the motion search of mkw-recomp and SkyboundTotk (framegen_glsl.h, with their notices): the luma of both pictures at
// full size, a quarter and a sixteenth; one vector per 32x32 pixels at the coarsest, refined twice to one per 16x16 with
// a fraction of a pixel, a 3x3 median after each (above about 1080 lines on a picture of a half or a third of the size);
// then each pixel takes both pictures along the vector around it that they agree on best. The search sees pictures only,
// and fine repeating patterns can follow the wrong copy of themselves: paving did, in scattered patches, and at the edge
// where the picture enters the screen nothing could be found. So the game's own motion (exec.c fsr2_copy, as the upscalers
// get it: the camera's and the characters') is tried first where the scene has it, and the search's vectors only where that
// doesn't fit; a place only one of the two pictures has, as beside a character in front of it, is taken from that one. That
// motion is also carried to the made frame, the nearest first: what comes in front of a pixel there keeps its outline whole.
//
// The last picture is a copy of our own: the game blackens the image it will draw next before it presents this one, so by
// now the other of its two images holds nothing any more, and neither does its snapshot.
//
//   LARECOMP_FG_TEST=copy         the made frames are the new picture itself (tests the presenter)
//   LARECOMP_FG_TEST=hud          the HUD goes through the engine like the rest (what laying it over is worth)
//   LARECOMP_FG_TEST=dlsshud      DLSS gets the picture with the HUD and the one without, and keeps the HUD in place itself
//   LARECOMP_FG_DUMP=<frame>[,..] the last picture, the made ones and the new one of that frame as PNG, build/frames/
//   LARECOMP_FG_SEARCH=1, 2, 3    the picture's pixels per pixel of the search (by its size otherwise)
//   LARECOMP_FG_MOTION=0          the built-in engine without the game's own motion
//   LARECOMP_FG_LAMBDA, _BIAS     the search's cost per pixel away from its start, and of no motion at all
#include "vk_framegen.h"

#include <SDL3/SDL.h>
#include <math.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "../../platform.h"
#include "../../settings.h"
#include "../nvn.h"
#include "framegen_glsl.h"
#include "record.h"
#include "shaders.h"
#include "vk.h"
#include "vk_dlaa.h"

TexBackend *vk_scene_before_hud(const TexBackend *shown, uint64_t frame);  // (exec.c)
bool vk_camera_cut(uint64_t frame);
void renderer_save_texture_tex(TexBackend *b, const char *path);

// (in the order of init's table)
enum { P_LUMA, P_COARSE, P_FINE, P_FULL, P_MEDIAN, P_SPREAD, P_PICK, P_SYNTH, P_HUD, P_DEPTH, P_MOTION, P_CARRY, P_NEAR, P_N };
enum { N_IN = 7 };                 // the pictures a pass can read: bindings 0 to 4, 6 and 7 (5: the one it writes)
static struct {
    VkDescriptorSetLayout dsl;
    VkPipelineLayout layout;
    VkPipeline pipe[P_N];
    float lambda, bias;
    // by turns the last picture's and the new one's: the picture with its HUD, without, its luma levels
    TexBackend pic[2], scene[2], luma[2][3];
    int cur;
    TexBackend pick;               // for each 2x2 pixels of the search: the vector that fits a made frame there
    TexBackend flow[6], gen[FG_MAX - 1], bare[FG_MAX - 1];  // the vectors; the made frames; them without the HUD (HDR)
    TexBackend depth, motion[2];   // (vk_fg_motion; the last frame's motion and this one's, mo.at)
    TexBackend carry, near;        // for each 8x8 of motion's pixels: the nearest that comes there in a made frame (fg_carry)
    VkQueryPool qp;
    uint32_t q_i;
    double gpu_ms;                 // the running mean of a frame's making
} F;

static struct {                    // the game's last picture (F.pic and so on [F.cur ^ 1], once vk_fg_make has turned them)
    bool have, scene, luma;        // scene: there was one without its HUD; luma: its levels are made
    bool bare;                     // F.bare holds the frames made from it
    uint64_t frame;
    float sx, sy;
    int crop[4];                   // the part of it that is the picture (Console mode: 1280x720 of 1920x1080, or all)
} last;

// ================================================================== what the GPU must have
bool vk_fg_gpu_ok(void) {
    static int ok = -1;
    if (ok >= 0) return ok;
    if (!g_vk.phys) return true;   // (not asked yet)
    VkPhysicalDeviceFeatures f;
    vkGetPhysicalDeviceFeatures(g_vk.phys, &f);
    ok = f.shaderStorageImageExtendedFormats != 0;
    static const VkFormat need[] = {VK_FORMAT_R16_SFLOAT, VK_FORMAT_R16G16_SFLOAT, VK_FORMAT_R8G8B8A8_UNORM};
    for (int i = 0; i < 3; i++) {
        VkFormatProperties p;
        vkGetPhysicalDeviceFormatProperties(g_vk.phys, need[i], &p);
        if (!(p.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT)) ok = 0;
    }
    if (!ok) LOG("[framegen] not available: this GPU can't write the image formats it needs\n");
    return ok;
}

// ---- the HUD's panes that move. The new picture's HUD is laid over the made frames as it is, so a speech bubble or a name over
// somebody's head stood still in every made frame while the world moved on behind it: it shook. The game's layouts are drawn pane
// by pane, each with its place (exec.c vk_fg_hud_pane): a pane that is there in both frames, as large and somewhere else, is
// put where it was in between. Only one that already moved much like that the frame before: a menu's highlight jumps from one
// row to the next. LARECOMP_FG_HUD_MOVE=0: off, 2: logged
enum { HUD_PANES = 256, HUD_RECTS = 7 };  // (as many as fit into the 128 bytes of push constants any device has)
typedef struct { int32_t a[4]; uint32_t r[HUD_RECTS][4]; } HudPush;  // (r: x0 | y0 << 16, x1 | y1 << 16, the way back, x | y << 16, 1 moves / 2 stays)
typedef struct { uint64_t what; float at[4], d[2]; bool cut, had; } HudPane;  // (d: from the last frame, where it had one)
typedef struct { float at[4], d[2]; } HudMove;
static struct { HudPane p[2][HUD_PANES]; int n[2], cur; uint64_t frame[2]; HudMove move[HUD_RECTS]; int moves; float stay[HUD_RECTS][4]; int stays; } hud;
void vk_fg_hud_pane(uint64_t frame, uint64_t what, const float at[4], bool cut) {
    if (hud.frame[hud.cur] != frame) hud.cur ^= 1, hud.frame[hud.cur] = frame, hud.n[hud.cur] = 0;
    if (hud.n[hud.cur] == HUD_PANES || !(at[2] > at[0] && at[3] > at[1])) return;
    HudPane *p = &hud.p[hud.cur][hud.n[hud.cur]++];
    *p = (HudPane){.what = what, .at = {at[0], at[1], at[2], at[3]}, .cut = cut};
}
static bool overlap(const float a[4], const float b[4], float by) { return a[0] - by < b[2] && b[0] - by < a[2] && a[1] - by < b[3] && b[1] - by < a[3]; }
static bool holds(const float a[4], const float b[4]) { return a[0] <= b[0] && a[1] <= b[1] && a[2] >= b[2] && a[3] >= b[3]; }
static float apart(const HudPane *a, const HudPane *b) { return fabsf(a->at[0] - b->at[0]) + fabsf(a->at[1] - b->at[1]); }
// Where pane c was in the last frame: the nearest of its kind that is as large; NULL also where two could be it (a list's
// rows, all alike, that scroll by half a row)
static const HudPane *hud_was(const HudPane *c, const HudPane *l, int nl, float px) {
    const HudPane *at = NULL, *next = NULL;
    for (int k = 0; k < nl; k++) {
        const HudPane *o = &l[k];
        if (o->cut || o->what != c->what || fabsf((c->at[2] - c->at[0]) - (o->at[2] - o->at[0])) > px ||
            fabsf((c->at[3] - c->at[1]) - (o->at[3] - o->at[1])) > px) continue;
        if (!at || apart(c, o) < apart(c, at)) next = at, at = o;
        else if (!next || apart(c, o) < apart(c, next)) next = o;
    }
    return at && next && apart(c, next) < 2 * apart(c, at) && apart(at, next) > 8 * px ? NULL : at;
}
// What moved from the last frame to this one, in a picture of w x h: panes that moved alike and touch are one (a bubble, its
// tail, its picture)
static void hud_find(uint64_t frame, bool usable, uint32_t w, uint32_t h) {
    static int on = -1;
    if (on < 0) on = ENV("LARECOMP_FG_HUD_MOVE") ? atoi(ENV("LARECOMP_FG_HUD_MOVE")) : 1;
    hud.moves = hud.stays = 0;
    if (!on || hud.frame[hud.cur] != frame || hud.frame[hud.cur ^ 1] + 1 != frame) return;
    HudPane *c = hud.p[hud.cur];
    const HudPane *l = hud.p[hud.cur ^ 1];
    const int nc = hud.n[hud.cur], nl = hud.n[hud.cur ^ 1];
    const float px = fmaxf(1, (float)h / 1080), third = (float)w * (float)h / 3;
    static bool stays[HUD_PANES];
    for (int i = 0; i < nc; i++) {
        // (cut off at a window of its own, as the map in the corner: that window stays where it is)
        stays[i] = c[i].cut;
        const HudPane *was = c[i].cut ? NULL : hud_was(&c[i], l, nl, px);
        if (!was) continue;
        const float *a = c[i].at, dx = a[0] - was->at[0], dy = a[1] - was->at[1];
        c[i].had = true, c[i].d[0] = dx, c[i].d[1] = dy;
        if (fabsf(dx) < 0.75f * px && fabsf(dy) < 0.75f * px) { stays[i] = true; continue; }
        if (!usable || !was->had || hypotf(dx, dy) > 200 * px || hypotf(dx - was->d[0], dy - was->d[1]) > 0.5f * hypotf(dx, dy) + 2 * px) continue;
        if ((a[2] - a[0]) * (a[3] - a[1]) > third) continue;  // (a whole menu that slides in, or something masked)
        int m = -1;
        for (int k = 0; k < hud.moves; k++)
            if (fabsf(hud.move[k].d[0] - dx) < px && fabsf(hud.move[k].d[1] - dy) < px && overlap(hud.move[k].at, a, 4 * px)) { m = k; break; }
        if (m >= 0) {
            float *u = hud.move[m].at;
            u[0] = fminf(u[0], a[0]), u[1] = fminf(u[1], a[1]), u[2] = fmaxf(u[2], a[2]), u[3] = fmaxf(u[3], a[3]);
        } else if (a[2] - a[0] >= 4 * px && a[3] - a[1] >= 4 * px && hud.moves < HUD_RECTS) {
            HudMove *n = &hud.move[hud.moves++];
            memcpy(n->at, a, sizeof n->at), n->d[0] = dx, n->d[1] = dy;
        }
    }
    // (what stands still and is in the way stays whole: the map in the corner with a name passing behind it. Not what a
    // moving one lies on altogether)
    for (int i = 0; i < nc && hud.moves && hud.moves + hud.stays < HUD_RECTS; i++) {
        bool in_way = false, under = false;
        for (int k = 0; k < hud.moves && stays[i]; k++) {
            const HudMove *m = &hud.move[k];
            if (holds(c[i].at, m->at)) under = true;
            else if (!holds(m->at, c[i].at) && overlap(m->at, c[i].at, fmaxf(fabsf(m->d[0]), fabsf(m->d[1])))) in_way = true;
        }
        if (in_way && !under) memcpy(hud.stay[hud.stays++], c[i].at, sizeof hud.stay[0]);
    }
    if (on > 1 && hud.moves) {
        LOG("[framegen] frame %llu: %d panes, %d that move, %d in their way:", (unsigned long long)frame, nc, hud.moves, hud.stays);
        for (int k = 0; k < hud.moves; k++) LOG(" (%.1f %.1f %.1f %.1f by %.2f %.2f)", hud.move[k].at[0], hud.move[k].at[1], hud.move[k].at[2], hud.move[k].at[3], hud.move[k].d[0], hud.move[k].d[1]);
        LOG("\n");
    }
}
static uint32_t two(float x, float y) { return (uint32_t)(uint16_t)(int16_t)lroundf(x) | (uint32_t)(uint16_t)(int16_t)lroundf(y) << 16; }
static void hud_rect(uint32_t r[4], const float at[4], float by) {  // (by: a pixel more for smoothed edges)
    r[0] = two(fmaxf(at[0] - by, 0), fmaxf(at[1] - by, 0)), r[1] = two(fminf(at[2] + by, 32000), fminf(at[3] + by, 32000));
}
static void hud_moves(HudPush *p, float t) {  // t: when the made frame is, from the last picture (0) to the new one (1)
    int n = 0;
    for (int k = 0; k < hud.moves; k++, n++) hud_rect(p->r[n], hud.move[k].at, 1), p->r[n][2] = two(hud.move[k].d[0] * (1 - t), hud.move[k].d[1] * (1 - t)), p->r[n][3] = 1;
    for (int k = 0; k < hud.stays; k++, n++) hud_rect(p->r[n], hud.stay[k], 0), p->r[n][3] = 2;
}

// The programs are built once, off the render thread (#592: 13 GLSL programs and their pipelines, built the first time frame
// generation was turned on, held a frame for 1.1 s on an Arc B580): vk_fg_prepare starts it when the device is up; until it is
// done vk_fg_want says off, so turning it on never waits for it. Pipelines are never destroyed (the device lives as long as the
// process, which ends without vkDestroyDevice: device.c), so there is nothing to tear down under the job; shaderc's compiler
// is per thread and the pipeline cache is internally synchronized, as for the shader build threads.
static _Atomic int built;  // 0: not yet, 1: ready, -1: failed
static bool build(void) {
    VkDescriptorSetLayoutBinding b[N_IN + 1];
    for (uint32_t i = 0; i <= N_IN; i++)
        b[i] = (VkDescriptorSetLayoutBinding){i, i != 5 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1,
                                              VK_SHADER_STAGE_COMPUTE_BIT, NULL};
    VkDescriptorSetLayoutCreateInfo di = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = N_IN + 1, .pBindings = b};
    VK_CHECK(vkCreateDescriptorSetLayout(g_vk.dev, &di, NULL, &F.dsl));
    VkPushConstantRange pr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(HudPush) > 32 ? sizeof(HudPush) : 32};  // (the HUD's rects; the others' a + part)
    VkPipelineLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &F.dsl,
                                     .pushConstantRangeCount = 1, .pPushConstantRanges = &pr};
    VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &li, NULL, &F.layout));
    // the search's levels {CELL, HALF, RADIUS, START, STEP, SUBPIX, SPARSE}, as mkw-recomp has them: 8x8 patches at a
    // sixteenth, +-8 texels (128 pixels) from zero; at a quarter, +-3 around that; at full size every second pixel of the
    // 16x16 block, +-2 around that, with the fraction
    static const int level[3][7] = {{2, 4, 8, 0, 1, 0, 0}, {4, 4, 3, 1, 1, 0, 1}, {16, 4, 2, 1, 2, 1, 0}};
    static const struct { const char *name, *src; const int *spec; } sh[P_N] = {
        {"fg_luma.comp", fg_luma_glsl, NULL}, {"fg_flow.comp", fg_flow_glsl, level[0]}, {"fg_flow.comp", fg_flow_glsl, level[1]},
        {"fg_flow.comp", fg_flow_glsl, level[2]}, {"fg_median.comp", fg_median_glsl, NULL}, {"fg_spread.comp", fg_spread_glsl, NULL},
        {"fg_pick.comp", fg_pick_glsl, NULL}, {"fg_synth.comp", fg_synth_glsl, NULL},
        {"fg_hud.comp", fg_hud_glsl, NULL}, {"fg_depth.comp", fg_depth_glsl, NULL},
        {"fg_motion.comp", fg_motion_glsl, NULL}, {"fg_carry.comp", fg_carry_glsl, NULL}, {"fg_near.comp", fg_near_glsl, NULL}};
    VkSpecializationMapEntry me[7];
    for (uint32_t i = 0; i < 7; i++) me[i] = (VkSpecializationMapEntry){i, i * 4, 4};
    for (int i = 0; i < P_N; i++) {
        VkShaderModule m = vk_compile_glsl(sh[i].src, STAGE_COMPUTE, sh[i].name);
        if (!m) return false;
        VkSpecializationInfo sp = {7, me, 28, sh[i].spec};
        VkComputePipelineCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, .layout = F.layout,
                                          .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                                    .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = m, .pName = "main",
                                                    .pSpecializationInfo = sh[i].spec ? &sp : NULL}};
        VkResult r = vkCreateComputePipelines(g_vk.dev, g_vk.pcache, 1, &ci, NULL, &F.pipe[i]);
        vkDestroyShaderModule(g_vk.dev, m, NULL);
        if (r != VK_SUCCESS) { LOG("[framegen] pipeline %s: %d\n", sh[i].name, r); return false; }
    }
    if (g_vk.ts_bits) {
        VkQueryPoolCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = 16};
        if (vkCreateQueryPool(g_vk.dev, &qi, NULL, &F.qp) != VK_SUCCESS) F.qp = VK_NULL_HANDLE;
    }
    F.lambda = ENV("LARECOMP_FG_LAMBDA") ? (float)atof(ENV("LARECOMP_FG_LAMBDA")) : 0.0001f;
    F.bias = ENV("LARECOMP_FG_BIAS") ? (float)atof(ENV("LARECOMP_FG_BIAS")) : 0.003f;
    return true;
}
static void build_now(void) {
    uint64_t t0 = plat_now_ns();
    bool ok = build();
    if (ok) LOG("[framegen] programs ready in %.0f ms\n", (plat_now_ns() - t0) / 1e6);
    else LOG("[framegen] programs couldn't be built: frame generation stays off\n");
    atomic_store_explicit(&built, ok ? 1 : -1, memory_order_release);
}
static int SDLCALL build_job(void *unused) { (void)unused; build_now(); return 0; }
void vk_fg_prepare(void) {
    static bool started;
    if (started) return;
    started = true;
    int s = vk_fg_state();  // (the display's rate can change, what the GPU can do can't)
    if (s == FG_DX12 || s == FG_GPU) return;
    SDL_Thread *t = SDL_CreateThread(build_job, "framegen build", NULL);
    if (t) SDL_DetachThread(t);
    else build_now();
}
int vk_fg_programs(void) { return atomic_load_explicit(&built, memory_order_acquire); }
static bool init(void) { return vk_fg_programs() == 1; }

// this frame's vk_fg_motion; its depth is F.depth. had: and the last one's; part: how much of F.motion's images each fills
static struct { VkFgMotion m; float vp[16]; bool have, had; int at; float part[4]; } mo;

// ================================================================== images, passes
static bool image_for(TexBackend *d, VkFormat f, uint32_t w, uint32_t h, VkImageUsageFlags usage) {
    if (d->image && d->width == w && d->height == h && d->format == f) return true;
    if (d->image) {
        vk_views_forget(d);
        vk_defer_image(d->image, d->mem);
    }
    memset(d, 0, sizeof *d);
    VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = f, .extent = {w, h, 1},
                            .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
                            .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | usage};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    if (vmaCreateImage(g_vk.vma, &ci, &ai, &d->image, &d->mem, NULL) != VK_SUCCESS) {
        static int n;
        if (n++ < 3) LOG("[framegen] no memory for an image of %ux%u\n", w, h);
        d->image = VK_NULL_HANDLE, d->mem = VK_NULL_HANDLE;
        return false;
    }
    d->format = f, d->width = w, d->height = h, d->depth = d->layers = d->levels = d->samples = 1;
    d->aspect = VK_IMAGE_ASPECT_COLOR_BIT, d->base_type = VK_IMAGE_VIEW_TYPE_2D;
    vk_image_init_layout(vk_cmd(), d->image, d->aspect);
    return true;
}

static bool image(TexBackend *d, VkFormat f, uint32_t w, uint32_t h) { return image_for(d, f, w, h, VK_IMAGE_USAGE_STORAGE_BIT); }

static VkFormat raw(VkFormat f) {  // (the bytes as they are: exec.c raw_view)
    return f == VK_FORMAT_R8G8B8A8_SRGB ? VK_FORMAT_R8G8B8A8_UNORM : f == VK_FORMAT_B8G8R8A8_SRGB ? VK_FORMAT_B8G8R8A8_UNORM : f;
}
static VkImageView view(TexBackend *b) {
    static const VkComponentMapping id = {0};
    return vk_image_view(b, VK_IMAGE_VIEW_TYPE_2D, raw(b->format), 0, 1, 0, 1, id, VK_IMAGE_ASPECT_COLOR_BIT);
}

static bool keep(VkCommandBuffer cb, TexBackend *from, TexBackend *to) {  // to: a copy of from
    if (!image_for(to, raw(from->format), from->width, from->height, VK_IMAGE_USAGE_TRANSFER_DST_BIT)) return false;
    VkImageCopy c = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                     .extent = {from->width, from->height, 1}};
    rec_CmdCopyImage(cb, from->image, VK_IMAGE_LAYOUT_GENERAL, to->image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
    return true;
}

// One pass over out's pixels, or its top-left pw x ph; in: the pictures it reads (0: not read)
void vk_gpuprof_mark(VkCommandBuffer cb, const char *what);  // (exec.c, LARECOMP_GPUPROF_AT)
static void pass_part(VkCommandBuffer cb, int p, const VkImageView in[N_IN], TexBackend *out, uint32_t pw, uint32_t ph, const void *pc) {
    static const char *const what[P_N] = {[P_LUMA] = "frame generation: luma", [P_COARSE] = "frame generation: coarse search",
                                          [P_FINE] = "frame generation: search", [P_FULL] = "frame generation: fine search",
                                          [P_MEDIAN] = "frame generation: median", [P_SPREAD] = "frame generation: spread",
                                          [P_PICK] = "frame generation: the vectors that fit",
                                          [P_SYNTH] = "frame generation: the made picture", [P_HUD] = "frame generation: the HUD over it",
                                          [P_DEPTH] = "frame generation: depth", [P_MOTION] = "frame generation: the game's motion",
                                          [P_CARRY] = "frame generation: the motion carried on", [P_NEAR] = "frame generation: the nearest of it"};
    vk_gpuprof_mark(cb, what[p]);
    VkDescriptorSet set = vk_alloc_set(F.dsl);
    VkSampler lin = vk_default_sampler(p != P_NEAR);  // (whole numbers, as in F.carry, can't be filtered)
    VkDescriptorImageInfo ii[N_IN + 1];
    VkWriteDescriptorSet w[N_IN + 1];
    for (uint32_t i = 0; i <= N_IN; i++) {
        const uint32_t k = i < 5 ? i : i - 1;
        ii[i] = (VkDescriptorImageInfo){i != 5 ? lin : VK_NULL_HANDLE, i == 5 ? view(out) : in[k] ? in[k] : in[0], VK_IMAGE_LAYOUT_GENERAL};
        w[i] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = i, .descriptorCount = 1,
                                      .descriptorType = i != 5 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                                      .pImageInfo = &ii[i]};
    }
    rec_UpdateDescriptorSets(N_IN + 1, w);
    rec_CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, F.pipe[p]);
    rec_CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, F.layout, 0, 1, &set, 0, NULL);
    if (p == P_HUD) rec_CmdPushConstants(cb, F.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(HudPush), pc);
    else {
        rec_CmdPushConstants(cb, F.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, 16, pc);
        rec_CmdPushConstants(cb, F.layout, VK_SHADER_STAGE_COMPUTE_BIT, 16, 16, mo.part);  // (the shaders' part)
    }
    rec_CmdDispatch(cb, (pw + 7) / 8, (ph + 7) / 8, 1);
    vk_full_barrier(cb);
}
static void pass_views(VkCommandBuffer cb, int p, const VkImageView in[N_IN], TexBackend *out, const void *pc) {
    pass_part(cb, p, in, out, out->width, out->height, pc);
}
static void pass(VkCommandBuffer cb, int p, TexBackend *const in[N_IN], TexBackend *out, const void *pc) {
    VkImageView v[N_IN];
    for (int i = 0; i < N_IN; i++) v[i] = in[i] ? view(in[i]) : VK_NULL_HANDLE;
    pass_views(cb, p, v, out, pc);
}

static void luma_levels(VkCommandBuffer cb, TexBackend *scene, int s, TexBackend l[3]) {  // s: scene's pixels per texel of l[0]
    static const int level[4] = {0, 4, 0, 0};
    const int colour[4] = {1, s, 0, 0};
    pass(cb, P_LUMA, (TexBackend *[N_IN]){scene}, &l[0], colour);
    pass(cb, P_LUMA, (TexBackend *[N_IN]){&l[0]}, &l[1], level);
    pass(cb, P_LUMA, (TexBackend *[N_IN]){&l[1]}, &l[2], level);
}

// ================================================================== the engines
// a -> b: the scenes of the last picture and the new one, w x h (without their HUD where the game's frame has such a
// picture, which is then laid over what the engine makes); out: count frames evenly between them, RGBA8. a NULL: nothing to
// make, b doesn't belong to what came before; an engine that keeps the last picture itself takes it in
typedef struct {
    uint64_t frame;                // b's; an engine that keeps something of a looks whether it was there for the one before
    TexBackend *a, *b;
    TexBackend *shown;             // b with its HUD, for an engine that is to keep that in place itself (else NULL)
    uint32_t w, h;
    int count;
    TexBackend *out[FG_MAX - 1];
} FgJob;

static bool only_engine(const char *name) { return !ENV("LARECOMP_FG_ENGINE") || !strcmp(ENV("LARECOMP_FG_ENGINE"), name); }
bool vk_fg_dlss(int n) {
    return n > 1 && g_settings.fg_engine != FG_ENGINE_BUILTIN && n - 1 <= vk_dlssg_most() && only_engine("dlss");
}
bool vk_fg_wants_motion(void) {
    static int on = -1;
    if (on < 0) on = !ENV("LARECOMP_FG_MOTION") || atoi(ENV("LARECOMP_FG_MOTION"));
    return vk_fg_dlss(vk_fg_n()) || (on && vk_fg_n() > 1);
}

void vk_fg_motion(const VkFgMotion *m) {
    // (Dynamic resolution: the last frame may have been drawn at another size, in images as large as these)
    const bool had = mo.have && mo.m.frame + 1 == m->frame && mo.m.iw == m->iw && mo.m.ih == m->ih && ((mo.m.w == m->w && mo.m.h == m->h) || m->dynamic);
    const float part[4] = {(float)m->w, (float)m->h, had ? (float)mo.m.w : (float)m->w, had ? (float)mo.m.h : (float)m->h};
    mo.have = false, mo.at ^= 1;
    if (!init() || !image(&F.depth, VK_FORMAT_R32_SFLOAT, m->iw, m->ih) || !image(&F.motion[mo.at], VK_FORMAT_R16G16B16A16_SFLOAT, m->iw, m->ih)) return;
    memcpy(mo.part, part, sizeof mo.part);
    static const int none[4] = {0};
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    if (vk_fg_dlss(vk_fg_n())) pass_part(cb, P_DEPTH, (VkImageView[N_IN]){m->depth}, &F.depth, m->w, m->h, none);
    const float to[4] = {(float)m->ow / (float)m->w * (had ? 1 : -1), (float)m->oh / (float)m->h, m->jx, m->jy};
    pass_part(cb, P_MOTION, (VkImageView[N_IN]){view(m->mv), m->depth, had ? view(&F.motion[mo.at ^ 1]) : VK_NULL_HANDLE}, &F.motion[mo.at], m->w, m->h, to);
    mo.m = *m, memcpy(mo.vp, m->vp, sizeof mo.vp), mo.m.vp = mo.vp;
    mo.have = true, mo.had = had;
}

static VkNgxPic ngx(TexBackend *b) { return (VkNgxPic){b->image, view(b)}; }
static bool dlss_make(VkCommandBuffer cb, const FgJob *j) {
    const VkFgMotion *m = &mo.m;
    // (the scene must fill the picture: with Dynamic resolution or in handheld mode it is a part of a larger image)
    if (!vk_fg_dlss(j->count + 1) || !mo.have || m->frame != j->frame || m->ow != j->w || m->oh != j->h ||
        raw(j->b->format) != VK_FORMAT_R8G8B8A8_UNORM)
        return false;
    VkDlssgFrame f = {.frame = j->frame, .shown = ngx(j->shown ? j->shown : j->b), .depth = ngx(&F.depth), .mv = ngx(m->mv_dlss), .count = j->count,
                      .w = j->w, .h = j->h, .rw = m->w, .rh = m->h, .iw = m->iw, .ih = m->ih, .dynamic = m->dynamic, .vp = m->vp, .to_prev = m->to_prev, .to_cur = m->to_cur, .jx = m->jx, .jy = m->jy,
                      .reset = m->reset || !j->a};
    if (j->shown) f.hudless = ngx(j->b);
    for (int k = 0; k < j->count; k++) f.out[k] = ngx(j->out[k]);
    VkCommandBuffer sec = vk_fg_cmd();
    int r = vk_dlssg_record(sec, &f);
    VK_CHECK(vkEndCommandBuffer(sec));
    if (r < 0) return false;           // (sec isn't run)
    vk_full_barrier(cb);
    rec_CmdExecuteCommands(cb, 1, &sec);
    vk_full_barrier(cb);
    if (r > 0) last.luma = false;      // (flow_make's levels are of an older picture now)
    return r > 0;
}

static bool flow_make(VkCommandBuffer cb, const FgJob *j) {
    if (!j->a) return last.luma = false;
    // the search on at most about 1080 lines: it reaches as far across a 4K picture then, and takes a quarter of the time
    int s = j->h > 2700 ? 3 : j->h > 1350 ? 2 : 1;
    if (ENV("LARECOMP_FG_SEARCH")) s = atoi(ENV("LARECOMP_FG_SEARCH")) > 1 ? atoi(ENV("LARECOMP_FG_SEARCH")) : 1;
    uint32_t w = (j->w + (uint32_t)s - 1) / (uint32_t)s, h = (j->h + (uint32_t)s - 1) / (uint32_t)s, qw = (w + 3) / 4, qh = (h + 3) / 4, gw = (w + 15) / 16, gh = (h + 15) / 16;
    TexBackend *A = F.luma[F.cur ^ 1], *B = F.luma[F.cur], *v = F.flow;
    bool had = last.luma && A[0].image && A[0].width == w && A[0].height == h, ok = true;
    for (int k = 0; k < 2; k++) {
        TexBackend *l = k ? A : B;
        ok = ok && image(&l[0], VK_FORMAT_R16_SFLOAT, w, h) && image(&l[1], VK_FORMAT_R16_SFLOAT, qw, qh) &&
             image(&l[2], VK_FORMAT_R16_SFLOAT, gw, gh);
    }
    for (int i = 0; i < 6; i++) ok = ok && image(&v[i], VK_FORMAT_R16G16_SFLOAT, i < 2 ? (gw + 1) / 2 : gw, i < 2 ? (gh + 1) / 2 : gh);
    ok = ok && image(&F.pick, VK_FORMAT_R16G16_SFLOAT, (w + 1) / 2, (h + 1) / 2);
    last.luma = false;
    if (!ok) return false;
    if (!had) luma_levels(cb, j->a, s, A);
    luma_levels(cb, j->b, s, B);
    const float at16[4] = {16, F.lambda, F.bias}, at4[4] = {4, F.lambda, F.bias}, at1[4] = {1, F.lambda, F.bias}, none[4] = {0};
    pass(cb, P_COARSE, (TexBackend *[N_IN]){&A[2], &B[2]}, &v[0], at16);
    pass(cb, P_MEDIAN, (TexBackend *[N_IN]){&v[0]}, &v[1], none);
    pass(cb, P_FINE, (TexBackend *[N_IN]){&A[1], &B[1], &v[1]}, &v[2], at4);
    pass(cb, P_MEDIAN, (TexBackend *[N_IN]){&v[2]}, &v[3], none);
    for (int i = 0; i < 4; i++) {  // (v[3] to v[2] and back, twice)
        const float pc[4] = {4, 0.001f, (float)(8 >> i)};
        pass(cb, P_SPREAD, (TexBackend *[N_IN]){&A[1], &B[1], &v[3 - i % 2]}, &v[2 + i % 2], pc);
    }
    pass(cb, P_FULL, (TexBackend *[N_IN]){&A[0], &B[0], &v[3]}, &v[4], at1);
    pass(cb, P_MEDIAN, (TexBackend *[N_IN]){&v[4]}, &v[5], none);
    // (the game's own motion, if it is this frame's and fills the picture)
    TexBackend *own = mo.have && mo.m.frame == j->frame && mo.m.ow == j->w && mo.m.oh == j->h && !mo.m.reset ? &F.motion[mo.at] : NULL;
    // (fg_carry numbers its blocks, four to a cell, with 21 bits: larger ones above 7680x4320)
    uint32_t wide = 1;
    while (own && (uint64_t)((mo.m.w + 8 * wide - 1) / (8 * wide)) * ((mo.m.h + 8 * wide - 1) / (8 * wide)) * 4 > 1u << 21) wide *= 2;
    if (own && (!image_for(&F.carry, VK_FORMAT_R32_UINT, (mo.m.iw + 7) / 8, (mo.m.ih + 7) / 8, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT) ||
                !image(&F.near, VK_FORMAT_R16G16B16A16_SFLOAT, (mo.m.iw + 7) / 8, (mo.m.ih + 7) / 8)))
        own = NULL;
    const uint32_t cx = (mo.m.w + 7) / 8, cy = (mo.m.h + 7) / 8;
    for (int k = 0; k < j->count; k++) {
        // (0.12 and 0.08: the fewest wrong pixels against real frames; at 0.01 the paving again found stones that fit
        // better by chance, at 0.25 what the vectors don't know, as shadows, stayed behind)
        const float pc[4] = {(float)(k + 1) / (float)(j->count + 1), own ? 0.12f : 0, 0.08f, (float)s};
        // (which of the 20 vectors around fit is found at a few points, and each pixel tries those of the points next to it:
        // all 20 at every pixel, 18 reads each, were 5 ms at 4K with the camera turning)
        pass(cb, P_PICK, (TexBackend *[N_IN]){j->a, j->b, &v[5], NULL, own}, &F.pick, pc);
        if (own) {
            static const VkClearColorValue zero = {{0}};
            static const VkImageSubresourceRange all = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            rec_CmdClearColorImage(cb, F.carry.image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &all);
            vk_full_barrier(cb);
            const float to[4] = {pc[0], (float)wide};
            pass_part(cb, P_CARRY, (VkImageView[N_IN]){view(own), view(j->b)}, &F.carry, (cx + wide - 1) / wide, (cy + wide - 1) / wide, to);
            pass_part(cb, P_NEAR, (VkImageView[N_IN]){view(own), view(&F.carry)}, &F.near, cx, cy, to);
        }
        const float pc2[4] = {pc[0], pc[1], own && !mo.had ? -pc[2] : pc[2], pc[3]};
        pass(cb, P_SYNTH, (TexBackend *[N_IN]){j->a, j->b, &v[5], &F.pick, own, own ? &F.near : NULL, own && mo.had ? &F.motion[mo.at ^ 1] : NULL},
             j->out[k], pc2);
    }
    last.luma = true;  // (B is the next frame's A)
    return true;
}

// The first that can make a frame's in-between frames makes them: DLSS returns false where it can't, and for the first
// picture after a cut, so the motion search makes the frame after that one.
//   LARECOMP_FG_ENGINE=dlss, motion   only that one
static const struct { const char *name; int is; bool (*make)(VkCommandBuffer cb, const FgJob *j); } engines[] = {
    {"dlss", FG_ENGINE_DLSS, dlss_make}, {"motion", FG_ENGINE_BUILTIN, flow_make}};
static int now_is, other;              // the engine of the last frames; how many of another came since
int vk_fg_engine_now(void) { return now_is; }
static bool engine(VkCommandBuffer cb, const FgJob *j) {
    for (size_t i = 0; i < sizeof engines / sizeof *engines; i++) {
        if (!only_engine(engines[i].name) || !engines[i].make(cb, j)) continue;
        other = engines[i].is == now_is ? 0 : other + 1;
        if (!now_is || other > 5) {    // (not for the one after a cut)
            now_is = engines[i].is, other = 0;
            LOG("[framegen] engine: %s\n", engines[i].name);
        }
        return true;
    }
    return false;
}

// ================================================================== a frame
static void dump(uint64_t frame, int count, TexBackend *a, TexBackend *made[], TexBackend *b) {
    static const char *e;
    static bool asked;
    if (!asked) asked = true, e = ENV("LARECOMP_FG_DUMP");
    for (const char *p = e; p && *p; p = strchr(p, ',') ? strchr(p, ',') + 1 : NULL) {
        if (strtoull(p, NULL, 10) != frame) continue;
        char path[128];
        snprintf(path, sizeof path, "build/frames/fg_%llu_0_last.png", (unsigned long long)frame);
        renderer_save_texture_tex(a, path);
        for (int k = 0; k < count; k++) {
            snprintf(path, sizeof path, "build/frames/fg_%llu_%d_made.png", (unsigned long long)frame, k + 1);
            renderer_save_texture_tex(made[k], path);
        }
        snprintf(path, sizeof path, "build/frames/fg_%llu_%d_new.png", (unsigned long long)frame, count + 1);
        renderer_save_texture_tex(b, path);
        return;
    }
}

static void gpu_time_begin(VkCommandBuffer cb) {
    if (!F.qp) return;
    uint32_t q = F.q_i % 8 * 2;
    uint64_t t[2];
    if (F.q_i >= 8 && vkGetQueryPoolResults(g_vk.dev, F.qp, q, 2, sizeof t, t, 8, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS && t[1] > t[0]) {
        double ms = (double)(t[1] - t[0]) * g_vk.props.limits.timestampPeriod / 1e6;
        F.gpu_ms += (ms - F.gpu_ms) * (F.gpu_ms > 0 ? 0.05 : 1);
    }
    rec_CmdResetQueryPool(cb, F.qp, q, 2);
    rec_CmdWriteTimestamp2(cb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, F.qp, q);
}
static void gpu_time_end(VkCommandBuffer cb) {
    if (F.qp) rec_CmdWriteTimestamp2(cb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, F.qp, F.q_i++ % 8 * 2 + 1);
}
double vk_fg_gpu_ms(void) { return F.gpu_ms; }

TexBackend *vk_fg_scene_of(const TexBackend *shown) {
    for (int k = 0; k < FG_MAX - 1; k++) if (shown == &F.gen[k]) return last.bare ? &F.bare[k] : NULL;
    return NULL;
}

int vk_fg_make(NvnTexture *t, uint64_t frame, int n, TexBackend *made[FG_MAX - 1]) {
    static int test = -1;
    if (test < 0) test = !ENV("LARECOMP_FG_TEST") ? 0 : !strcmp(ENV("LARECOMP_FG_TEST"), "copy") ? 1 : !strcmp(ENV("LARECOMP_FG_TEST"), "hud") ? 2 :
                         !strcmp(ENV("LARECOMP_FG_TEST"), "dlsshud") ? 3 : 0;
    TexBackend *b = t->backend;
    if (n < 2 || !b || !b->image || b->aspect != VK_IMAGE_ASPECT_COLOR_BIT || b->samples > 1 || !init()) return 0;
    if (test == 1) {
        for (int k = 0; k < n - 1; k++) made[k] = b;
        return n - 1;
    }
    TexBackend *scene = test == 2 ? NULL : vk_scene_before_hud(b, frame);
    F.cur ^= 1;
    TexBackend *lp = &F.pic[F.cur ^ 1], *ls = last.scene ? &F.scene[F.cur ^ 1] : lp;
    // The last picture must be of the frame just before, the same size and drawn at the same scale; both or neither without
    // their HUD; and the camera must not have jumped
    bool usable = last.have && last.frame + 1 == frame && last.scene == (scene != NULL) && last.sx == b->sx && last.sy == b->sy &&
                  !memcmp(last.crop, t->crop, sizeof last.crop) &&
                  lp->width == b->width && lp->height == b->height && lp->format == raw(b->format) && !vk_camera_cut(frame);
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    gpu_time_begin(cb);
    int count = 0;
    last.bare = false;
    hud_find(frame, usable && scene, b->width, b->height);
    if (usable || vk_fg_dlss(n)) {
        FgJob j = {frame, usable ? ls : NULL, scene ? scene : b, test == 3 && scene ? b : NULL, b->width, b->height, n - 1, {0}};
        bool ok = true;
        for (int k = 0; k < n - 1; k++) {
            ok = ok && image(&F.gen[k], VK_FORMAT_R8G8B8A8_UNORM, j.w, j.h);
            j.out[k] = &F.gen[k];
        }
        if (ok && engine(cb, &j)) {
            for (int k = 0; k < n - 1; k++) {
                made[k] = &F.gen[k];
                if (scene && !(test == 3 && !other && now_is == FG_ENGINE_DLSS)) {
                    // (into the same picture: only the HUD's pixels are written, a few percent of 8 million at 4K)
                    HudPush pc = {.a = {0, 1, (int)j.w, (int)j.h}};
                    hud_moves(&pc, (float)(k + 1) / (float)n);
                    if (g_vk.hdr) {
                        vk_gpuprof_mark(cb, "frame generation: the made picture kept without the HUD");
                        last.bare = keep(cb, &F.gen[k], &F.bare[k]) && (!k || last.bare);
                        vk_full_barrier(cb);
                    }
                    pass(cb, P_HUD, (TexBackend *[N_IN]){b, scene, lp, ls}, &F.gen[k], &pc);
                }
                // (vk_present_draw: the part of the image that is drawn, as the game's)
                made[k]->scalable = b->scalable, made[k]->sx = b->sx, made[k]->sy = b->sy, made[k]->ax = b->ax, made[k]->ay = b->ay;
            }
            count = n - 1;
        }
    } else last.luma = false;
    last.have = keep(cb, b, &F.pic[F.cur]) && (!scene || keep(cb, scene, &F.scene[F.cur]));
    vk_full_barrier(cb);
    gpu_time_end(cb);
    if (count) dump(frame, count, lp, made, b);
    static bool said;
    if (count && !said) {
        said = true;
        LOG("[framegen] %ux%u pictures, %s\n", b->width, b->height, scene ? "the HUD laid over the made frames" :
            "HUD included: no picture without it");
    }
    last.scene = scene != NULL, last.frame = frame, last.sx = b->sx, last.sy = b->sy;
    memcpy(last.crop, t->crop, sizeof last.crop);
    return count;
}
