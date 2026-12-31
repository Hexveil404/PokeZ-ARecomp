"""One clear for all layers of a shadow map (runtime/nvn/vulkan/exec.c, "one clear for all layers"): nothing the game's
commands read may differ from clearing each layer on its own. No GPU, no game data.

Records made-up command lists with the real recorder (runtime/nvn/cmdbuf.c): shadow map passes as Pokemon Z-A's, with
other commands, values, layers and orders mixed in, spread over lists that call and copy each other. A stand-in for the
renderer runs them with LARECOMP_SHADOW_CLEAR=0 and =1 and prints a hash of everything read and of every image."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parent.parent
execc = (ROOT / 'runtime/nvn/vulkan/exec.c').read_text(encoding='utf-8')
start = execc.index('typedef struct { const uint64_t *h; uint64_t i, n, next; bool loud; } ListAt;')
section = execc[start:execc.index('static bool heap_whole_userptr(void);', start)]
start = execc.index('static void pass_size(int *w, int *h) {')
scissor = execc[start:execc.index('static void apply_scissor(void) {', start)]

# what the stand-in below does as well, and where
for part in ('    clear_all_layers(cb, minw, minh);\n    ck_mark(cb, false, 0);\n    rec_CmdBeginRendering(cb, &ri);\n',
             '    if (pass_deep) depth_layers_drawn();\n',
             '    if (index < 0 && depth && depth_layers_cleared(dval, rect.extent.width == pass_w && rect.extent.height == pass_h)) return;\n',
             '                list_at[depth + 1] = (ListAt){h, i + 1, r->x[0], r->x[6], r->x[5] != 0};\n',
             '            rt_of(r, &st.rt);\n            rt_rec = p;\n',
             '        list_at[0] = (ListAt){handles, (uint64_t)i + 1, (uint64_t)n, 0, false};\n'):
    assert execc.count(part) == 1, f'exec.c: not there once: {part!r}'
assert execc.count('clear_rec = p, clear_rt = rt_rec, clear_deep = depth;') == 2
at = execc.find('static bool depth_can_stay(')
assert at < 0 or '->layers == 1' in execc[at:execc.index('\n}\n', at)], \
    'exec.c depth_can_stay: only for depth images of one layer, or a draw sees shadow map layers cleared early (cleared_ahead)'

harness = r'''
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include "rt.h"
#undef FATAL
#define FATAL(...) (printf(__VA_ARGS__), exit(1))
#include "nvn/cmdbuf.c"
void pw_draw_note(const void *rec, uint32_t op, uint64_t ibuf, const char *what) { (void)rec; (void)op; (void)ibuf; (void)what; }
void ib_note(CmdRec *r, bool at) { (void)r; (void)at; }
uint64_t renderer_present_count(void) { return 0; }
void backend_texture_view_format(NvnTexture *t, uint32_t f) { (void)t; (void)f; }

// ---- what the section uses of the renderer
typedef int VkCommandBuffer;
typedef struct { float depth; uint32_t stencil; } VkClearDepthStencilValue;
typedef struct { struct { int32_t x, y; } offset; struct { uint32_t width, height; } extent; } VkRect2D;
typedef struct { int aspect; uint32_t level, levels, layer, layers; } VkImageSubresourceRange;
enum { VK_IMAGE_ASPECT_COLOR_BIT = 1, VK_IMAGE_ASPECT_DEPTH_BIT = 2, VK_IMAGE_VIEW_TYPE_2D_ARRAY = 5, VK_IMAGE_LAYOUT_GENERAL = 1 };
typedef struct { int image, aspect, base_type; uint32_t width, height, layers, levels, samples; bool scalable, hd; uint8_t blank; float blank_val; } TexBackend;
typedef struct {
    NvnTexture *color[8]; NvnTextureView cview[8]; uint8_t has_cview[8]; int ncolor;
    NvnTexture *depth; NvnTextureView dview; uint8_t has_dview;
} RtState;
static struct { RtState rt; int32_t scissor[1][4]; } st;
static uint32_t pass_w, pass_h, pass_layers;
static float pass_sx = 1, pass_sy = 1, vp_sx = 1, vp_sy = 1, vp_ox, vp_oy;
static uint64_t at_once;
static void rec_CmdClearDepthStencilImage(VkCommandBuffer cb, int image, int layout, const VkClearDepthStencilValue *v, uint32_t n, const VkImageSubresourceRange *r);
static void vk_full_barrier(VkCommandBuffer cb) { (void)cb; at_once++; }
#undef LOG
#define LOG(...) ((void)0)
SECTION
PASS_SIZE_ON
// ---- the stand-in: images of 2 x 2 texels, all of one level
enum { SHADOW, IDS, SHADOW2, CUBE, DEPTH, SCENE, FLAT, NTEX, W = 2 };
static const uint8_t nlayers[NTEX] = {3, 3, 3, 6, 1, 1, 1};
static NvnTexture tex[NTEX];
static TexBackend back[NTEX];
static uint64_t px[NTEX][8][W * W], seen = 1;
static uint64_t bound;  // the texture draws and dispatches sample: its number * 4 + 0 (2D), 1 (array), 2 (cube)
static bool in_pass, rt_dirty = true, off;
static float scale = 1;  // what SCENE is drawn at: all of its image or a part (Dynamic, DLSS, FSR)

static uint64_t mix(uint64_t h, uint64_t v) { h = (h ^ v) * 0x9E3779B97F4A7C15ull; return h ^ h >> 29; }
static uint64_t bits(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static void rec_CmdClearDepthStencilImage(VkCommandBuffer cb, int image, int layout, const VkClearDepthStencilValue *v, uint32_t n, const VkImageSubresourceRange *r) {
    (void)cb; (void)layout; (void)n;
    assert(!r->layer && r->layers == nlayers[image] && (bits(v->depth) == bits(0) || bits(v->depth) == bits(1)));
    for (uint32_t l = 0; l < r->layers; l++) for (int i = 0; i < W * W; i++) px[image][l][i] = bits(v->depth);
}
static uint64_t layer_hash(int t, int l) {
    uint64_t h = (uint64_t)t;
    for (int i = 0; i < W * W; i++) h = mix(h, px[t][l][i]);
    return h;
}
// what a shader reads: of a bound target a copy of the first layer, or nothing (resolve_feedback, texture_info), but the
// image itself if its depth is bound with another level
static uint64_t sample(void) {
    int t = (int)(bound >> 2), kind = bound & 3;
    if (t >= NTEX || (kind == 2 && nlayers[t] < 6)) return 0;
    bool target = &tex[t] == st.rt.depth;
    if (st.rt.has_dview && (st.rt.dview.setmask & 1) && st.rt.dview.base_level) target = false;
    for (int i = 0; i < st.rt.ncolor; i++) target |= &tex[t] == st.rt.color[i];
    if (target && kind == 1) return 0;
    uint64_t h = 0;
    for (int l = 0; l < (kind ? nlayers[t] : 1); l++) h = mix(h, layer_hash(t, l));
    return h;
}
static uint32_t first_layer(const NvnTexture *t, const NvnTextureView *v, bool has, uint32_t *n) {
    uint32_t all = nlayers[t - tex], first = has && (v->setmask & 2) ? v->min_layer : 0;
    if (first >= all) first = all - 1;
    *n = has && (v->setmask & 2) && v->num_layers ? v->num_layers : all - first;
    if (first + *n > all) *n = all - first;
    return first;
}
static void begin_pass(void) {
    if (in_pass && !rt_dirty) return;
    in_pass = true, rt_dirty = false;
    pass_w = pass_h = W, pass_layers = 8;
    pass_sx = pass_sy = st.rt.ncolor && st.rt.color[0] == &tex[SCENE] ? scale : 1;
    uint32_t n;
    for (int i = 0; i < st.rt.ncolor; i++) if (st.rt.color[i]) {
        first_layer(st.rt.color[i], &st.rt.cview[i], st.rt.has_cview[i], &n);
        if (n < pass_layers) pass_layers = n;
    }
    if (st.rt.depth) {
        first_layer(st.rt.depth, &st.rt.dview, st.rt.has_dview, &n);
        if (n < pass_layers) pass_layers = n;
    }
    clear_all_layers(0, pass_w, pass_h);
    vp_sx = pass_sx, vp_sy = pass_sy, vp_ox = vp_oy = 0;
}
static bool inside(int i) {
    const VkRect2D r = scissor_rect();
    int x = i % W - r.offset.x, y = i / W - r.offset.y;
    return x >= 0 && x < (int)r.extent.width && y >= 0 && y < (int)r.extent.height;
}
static void write_target(NvnTexture *t, const NvnTextureView *v, bool has, bool clear, uint64_t what) {
    if (!t) return;
    uint32_t n, l0 = first_layer(t, v, has, &n);
    for (uint32_t l = l0; l < l0 + pass_layers; l++)
        for (int i = 0; i < W * W; i++) if (inside(i)) px[t - tex][l][i] = clear ? what : mix(px[t - tex][l][i], what);
}
static void clear(int index, bool depth, float val) {
    begin_pass();
    const VkRect2D rect = scissor_rect();
    if (!rect.extent.width || !rect.extent.height) return;
    if (index < 0 && depth && depth_layers_cleared(val, rect.extent.width == pass_w && rect.extent.height == pass_h)) return;
    if (index >= 0) write_target(st.rt.color[index], &st.rt.cview[index], st.rt.has_cview[index], true, bits(val));
    else if (depth) write_target(st.rt.depth, &st.rt.dview, st.rt.has_dview, true, bits(val));
}
static void draw(const CmdRec *r) {
    uint64_t h = sample();
    begin_pass();
    if (pass_deep) depth_layers_drawn();
    if (st.rt.depth) {  // (the depth test)
        uint32_t n, l0 = first_layer(st.rt.depth, &st.rt.dview, st.rt.has_dview, &n);
        for (uint32_t l = l0; l < l0 + pass_layers; l++) h = mix(h, layer_hash((int)(st.rt.depth - tex), (int)l));
    }
    seen = mix(seen, h);
    h = mix(h, r->x[1] + 1);
    for (int i = 0; i < st.rt.ncolor; i++) write_target(st.rt.color[i], &st.rt.cview[i], st.rt.has_cview[i], false, h);
    if (r->x[2] & 1) write_target(st.rt.depth, &st.rt.dview, st.rt.has_dview, false, h);  // (else: depth writes off)
}
static void run(uint64_t p, int depth) {  // exec_list
    uint64_t rt_rec = 0;
    for (;;) {
        const CmdRec *r = (const CmdRec *)(uintptr_t)p;
        switch (r->op) {
        case CMD_END: return;
        case CMD_JUMP: p = r->x[0]; continue;
        case CMD_CALL: {
            const uint64_t *h = (const uint64_t *)(const void *)r->extra;
            rt_rec = 0;
            for (uint64_t i = 0; i < r->x[0] && depth < 8; i++) {
                list_at[depth + 1] = (ListAt){h, i + 1, r->x[0], r->x[6], r->x[5] != 0};
                run(h[i], depth + 1);
            }
            break;
        }
        case CMD_SET_RENDER_TARGETS: {
            RtState prev = st.rt;
            rt_of(r, &st.rt);
            rt_rec = p;
            if (memcmp(&prev, &st.rt, sizeof prev)) rt_dirty = true;
            break;
        }
        case CMD_SET_SCISSORS: memcpy(st.scissor[0], r->extra, 16); break;
        case CMD_BIND_TEXTURES: memcpy(&bound, r->extra, 8); break;
        case CMD_SET_RENDER_ENABLE: off = !r->x[0]; break;
        case CMD_CLEAR_COLOR: {
            if (off) break;
            int index = (int)r->x[0];
            clear_rec = p, clear_rt = rt_rec, clear_deep = depth;
            if (index < st.rt.ncolor && st.rt.color[index]) clear(index, false, 0.5f);
            clear_rec = 0;
            break;
        }
        case CMD_CLEAR_DEPTH_STENCIL:
            if (off || !st.rt.depth) break;
            clear_rec = p, clear_rt = rt_rec, clear_deep = depth;
            clear(-1, r->x[0] != 0, r->f[0]);
            clear_rec = 0;
            break;
        case CMD_DRAW_ARRAYS: if (!off) draw(r); break;
        case CMD_DISPATCH: {
            in_pass = false;
            RtState rt = st.rt;
            memset(&st.rt, 0, sizeof st.rt);  // (no targets: read as they are)
            seen = mix(seen, sample());
            st.rt = rt;
            break;
        }
        case CMD_COPY_TEXTURE_TO_TEXTURE: {  // (from texture x[0] layer x[1] to texture x[2] layer x[3])
            in_pass = false;
            memcpy(px[r->x[2]][r->x[3]], px[r->x[0]][r->x[1]], sizeof px[0][0]);
            back[r->x[2]].blank = 0;  // (renderer_mark_gpu_owned)
            break;
        }
        default: assert(r->op == CMD_BARRIER || r->op == CMD_FENCE_SYNC || r->op == CMD_SET_LINE_WIDTH);
        }
        p += r->size;
    }
}

// ---- made-up commands
static uint64_t rng;
static uint32_t rnd(uint32_t n) { rng = rng * 6364136223846793005ull + 1442695040888963407ull; return (uint32_t)((rng >> 33) % n); }
static bool one_in(uint32_t n) { return !rnd(n); }
static Cpu cpu;
#define CALL(fn, ...) (memcpy(cpu.x, (uint64_t[8]){__VA_ARGS__}, 64), hle_##fn(&cpu), cpu.x[0])
#define P(p) ((uint64_t)(uintptr_t)(p))
enum { NCB = 6, ARENA = 1 << 22 };
static uint64_t cbs[NCB];      // the game's command buffers
static uint8_t *arena;
static uint32_t used;
static NvnPool pool;
static uint64_t pool_guest;
static void more_memory(uint64_t cb) {
    uint32_t n = 600 + rnd(4000);
    n &= ~7u;
    assert(used + n <= ARENA);
    CALL(nvnCommandBufferAddCommandMemory, cb, P(&pool_guest), used, n);
    used += n;
}
void guest_call(Cpu *c, uint64_t fn) { (void)fn; more_memory(c->x[0]); }

static uint64_t top[512];  // the submission's lists
static int ntop;
static struct { uint64_t kids[4]; int nkids; } lev[NCB];
static int deep;           // the command buffer being recorded: a list in each before it is open as well
static uint64_t CB(void) { return P(&cbs[deep]); }
static void begin(void) { if (one_in(2)) more_memory(CB()); CALL(nvnCommandBufferBeginRecording, CB()); lev[deep].nkids = 0; }
static void call_kids(void) {  // the lists made for this one: called, or copied into it
    if (!lev[deep].nkids) return;
    if (one_in(4)) CALL(nvnCommandBufferCopyCommands, CB(), (uint64_t)lev[deep].nkids, P(lev[deep].kids));
    else CALL(nvnCommandBufferCallCommands, CB(), (uint64_t)lev[deep].nkids, P(lev[deep].kids));
    lev[deep].nkids = 0;
}
static uint32_t split;     // one command in so many
static void other_list(void) {  // the commands go on in another list now and then
    uint32_t k = rnd(split);
    if (k == 0 && deep < NCB - 1) deep++, begin();
    else if (k == 1 || k == 2) {
        uint64_t h = CALL(nvnCommandBufferEndRecording, CB());
        if (!deep) { assert(ntop < 512); top[ntop++] = h; begin(); return; }
        lev[deep - 1].kids[lev[deep - 1].nkids++] = h;
        if (k == 1 && lev[deep - 1].nkids < 4) begin();
        else deep--, call_kids();
    }
}
static uint32_t level;     // the level the targets' views ask for (there is none but 0: vk_render_view takes that)
static void targets(int color, int depth, int layer, int n) {  // (layer < 0: no views)
    NvnTextureView v = {.setmask = level ? 3 : 2, .min_layer = (uint16_t)layer, .num_layers = (uint16_t)n, .base_level = level, .num_levels = level ? 1 : 0};
    uint64_t gc = color < 0 ? 0 : P(&tex[color]), gd = depth < 0 ? 0 : P(&tex[depth]), c = P(&gc), view = P(&v);
    CALL(nvnCommandBufferSetRenderTargets, CB(), color < 0 ? 0 : 1, P(&c), layer < 0 ? 0 : P(&view), depth < 0 ? 0 : P(&gd), layer < 0 ? 0 : view);
}
static void scissor(void) {
    static const int32_t s[4][4] = {{0, 0, W, W}, {-1, 0, 16384, 16384}, {0, 0, 1, W}, {1, 1, 1, 1}};
    int k = one_in(12) ? 2 + (int)rnd(2) : (int)rnd(2);
    CALL(nvnCommandBufferSetScissor, CB(), (uint64_t)s[k][0], (uint64_t)s[k][1], (uint64_t)s[k][2], (uint64_t)s[k][3]);
}
static void clear_depth(void) {
    *(float *)&cpu.v[0] = one_in(25) ? 1 : one_in(25) ? -0.0f : 0;
    CALL(nvnCommandBufferClearDepthStencil, CB(), !one_in(40), 0, 0);
}
static void plain(uint32_t op, uint64_t a, uint64_t b, uint64_t c, uint64_t d) { Snap s = {{CB(), a, b, c, d}, {0}}; record(&cpu, op, 0, &s); }
static void bind(void) { CALL(nvnCommandBufferBindTexture, CB(), 0, 0, rnd(NTEX) * 4 + rnd(3)); }
static void a_draw(void) { plain(CMD_DRAW_ARRAYS, 0, rnd(1000), !one_in(6), 0); }
static void something(void) {
    switch (rnd(16)) {
    case 0: case 1: bind(); a_draw(); break;
    case 2: bind(); plain(CMD_DISPATCH, 1, 1, 1, 0); break;
    case 3: { uint64_t a = rnd(NTEX), b = rnd(NTEX); plain(CMD_COPY_TEXTURE_TO_TEXTURE, a, rnd(nlayers[a]), b, rnd(nlayers[b])); break; }
    case 4: targets(SCENE, DEPTH, -1, 0); bind(); a_draw(); break;
    case 5: targets(one_in(2) ? IDS : one_in(3) ? SCENE : one_in(2) ? FLAT : -1, one_in(4) ? SHADOW2 : SHADOW, (int)rnd(4) - 1, (int)rnd(3)); break;
    case 6: scissor(); break;
    case 7: clear_depth(); break;
    case 8: plain(CMD_SET_RENDER_ENABLE, 0, 0, 0, 0); a_draw(); if (one_in(2)) clear_depth(); plain(CMD_SET_RENDER_ENABLE, 1, 0, 0, 0); break;
    case 9: plain(CMD_FENCE_SYNC, 0, 0, 0, 0); break;
    default: plain(one_in(2) ? CMD_BARRIER : CMD_SET_LINE_WIDTH, 0, 0, 0, 0);
    }
    other_list();
}
static void shadow_map(void) {
    static const uint8_t order[8][3] = {{0, 1, 2}, {0, 1, 2}, {0, 1, 2}, {0, 1, 2}, {0, 1, 2}, {1, 0, 2}, {2, 1, 0}, {0, 0, 1}};
    const uint8_t *o = order[rnd(8)];
    int depth = one_in(8) ? CUBE : one_in(8) ? SHADOW2 : SHADOW, n = one_in(3) ? 3 : 2;
    bool calm = one_in(2);  // nothing else in between
    int color = one_in(12) ? SCENE : one_in(12) ? FLAT : IDS, wide = one_in(12) ? 2 : 1;
    level = one_in(12);
    for (int k = 0; k < n; k++) {
        targets(color, depth, o[k], wide);
        other_list();
        plain(CMD_SET_LINE_WIDTH, 0, 0, 0, 0);
        scissor();
        if (!calm && one_in(6)) something();
        if (!one_in(4)) CALL(nvnCommandBufferClearColor, CB(), 0, P((float[4]){0}), 0xF);
        if (calm || !one_in(6)) clear_depth();
        for (uint32_t d = rnd(4); d; d--) { if (one_in(2)) bind(); a_draw(); other_list(); if (!calm && one_in(6)) something(); }
        if (!calm && one_in(8)) something();
        if (one_in(60)) { CALL(nvnCommandBufferBindTexture, CB(), 0, 0, (uint64_t)depth * 4 + 1); other_list(); plain(CMD_DISPATCH, 1, 1, 1, 0); other_list(); }  // (reads all layers between two passes)
    }
    level = 0;
}

int main(void) {
    setvbuf(stdout, NULL, _IOFBF, 1 << 16);
    arena = malloc(ARENA);
    pool.storage = P(arena), pool.size = ARENA, pool_guest = P(&pool);
    for (int i = 0; i < NCB; i++) { CALL(nvnCommandBufferInitialize, P(&cbs[i])); CALL(nvnCommandBufferSetMemoryCallback, P(&cbs[i]), 1); }
    for (int i = 0; i < NTEX; i++) {
        bool d = i != IDS && i != SCENE && i != FLAT;
        tex[i] = (NvnTexture){.width = W, .height = W, .backend = &back[i]};
        back[i] = (TexBackend){.image = i, .aspect = d ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT, .base_type = nlayers[i] > 1 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : 1,
                               .width = W, .height = W, .layers = nlayers[i], .levels = 1, .samples = 1, .scalable = i == SCENE, .blank = (uint8_t)((1u << nlayers[i]) - 1)};
    }
    uint64_t maps = 0;
    for (int batch = 0; batch < 300000; batch++) {
        rng = (uint64_t)batch * 0x9E3779B97F4A7C15ull + 7;
        for (int i = 0; i < 9; i++) rnd(2);
        used = 0, ntop = 0, deep = 0;
        for (int i = 0; i < NCB; i++) more_memory(P(&cbs[i]));
        for (int t = 0; t < NTEX; t++) if (one_in(4)) {  // the image is made anew, or written by the CPU (create_image, upload_texture)
            bool fresh = !one_in(5);
            back[t].blank = fresh ? (uint8_t)((1u << nlayers[t]) - 1) : 0, back[t].blank_val = 0;
            for (int l = 0; l < nlayers[t]; l++) for (int i = 0; i < W * W; i++) px[t][l][i] = fresh ? 0 : rnd(1000) + (1ull << 40);
        }
        split = one_in(2) ? 40 : 8;
        begin();
        for (uint32_t k = 1 + rnd(3); k; k--) {
            if (one_in(4)) for (uint32_t j = rnd(6); j; j--) something();
            maps++, shadow_map();
            if (one_in(2)) { targets(SCENE, DEPTH, -1, 0); CALL(nvnCommandBufferBindTexture, CB(), 0, 0, SHADOW * 4 + 1); a_draw(); }
        }
        while (deep) { lev[deep - 1].kids[lev[deep - 1].nkids++] = CALL(nvnCommandBufferEndRecording, CB()); deep--; call_kids(); }
        top[ntop++] = CALL(nvnCommandBufferEndRecording, CB());
        bool each = one_in(10);  // each list a submission of its own (backend_execute)
        for (int i = 0; i < ntop; i++) {
            list_at[0] = each ? (ListAt){0} : (ListAt){top, (uint64_t)i + 1, (uint64_t)ntop, 0, false};
            scale = mix((uint64_t)batch, (uint64_t)i / 4) & 1 ? 1 : 0.5f;
            run(top[i], 0);
        }
        // (a submission's end: every layer holds what it did, too, as long as its lists were known to belong together)
        for (int t = 0; t < NTEX; t++) for (int l = 0; l < nlayers[t]; l++) seen = mix(seen, layer_hash(t, l));
        printf("%d %016llx\n", batch, (unsigned long long)seen);
    }
    printf("maps %llu at once %llu\n", (unsigned long long)maps, (unsigned long long)at_once);
}
'''.replace('SECTION', section).replace('PASS_SIZE_ON', scissor)

with tempfile.TemporaryDirectory(prefix='pokeza-shadow-clear-') as tmp:
    src, exe = Path(tmp) / 'test.c', Path(tmp) / 'test'
    src.write_text(harness, encoding='utf-8')
    subprocess.run([*shlex.split(os.environ.get('CC', 'clang')), '-std=gnu11', '-O1', '-pthread', '-Wall', '-Wno-unused-function', f'-I{ROOT}/runtime',
                    str(src), '-o', str(exe), '-lm'], check=True)
    env = {k: v for k, v in os.environ.items() if not k.startswith('LARECOMP_')}
    each, once, direct = (subprocess.run([str(exe)], check=True, capture_output=True, text=True, env=env | way).stdout.split('\n')
                          for way in ({'LARECOMP_SHADOW_CLEAR': '0'}, {}, {'LARECOMP_NO_FEEDBACK': '1'}))
wrong = next((i for i, (a, b) in enumerate(zip(each[:-2], once)) if a != b), None)
assert wrong is None, f'a different read or image in submission {wrong}'
_, maps, _, _, n = once[-2].split()
assert direct == each, 'LARECOMP_NO_FEEDBACK (a draw reads its own targets): layers cleared early'
assert each[-2].endswith(' at once 0') and int(n) * 20 > int(maps), (each[-2], once[-2])
print(f'shadow maps cleared at once: {n} of {maps} in {len(once) - 2} submissions, nothing read differs')
