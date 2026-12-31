// Widescreen: the camera code's 16:9 aspect literal loads are patched (tools/patches.py) to call
// rt_aspect_site(); the renderer sets the wide factor (output aspect / 16:9) each frame.
#include "../game_addresses.h"
#include <string.h>
#include <math.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdlib.h>

#include "../hle.h"
#include "../settings.h"
#include "hud_groups.h"

#define BACKDROP_HASHES 0x71fe31bbf03c3515ull

static float g_wide = 1.0f;  // output aspect divided by 16:9 (1 = normal)

void widescreen_set_factor(float f) { g_wide = f; }
float widescreen_factor(void) { return g_wide; }
// F1 > HUD width as it applies now (Auto follows the picture's shape)
// (Auto is none before 2.0.2: the HUD parts' grouping was never checked there. A width set by hand counts everywhere)
int widescreen_hud_width(void) {
    const bool v202 = game_is_202();
    settings_hud_game(v202);
    return hud_width_for(g_settings.hud_width, v202 ? g_wide : 1);
}
// The window isn't 16:9: the layouts' answers matter (layouts.c)
bool widescreen_boxed(void) { return fabsf(g_wide - 1) > 0.01f; }

// Effects drawn as a mesh around the camera, sized to cover a 16:9 view: with the widened camera their outer edge
// shows (Mysterious Woods fog ring: a hard-edged oval at 32:9, a stray cloud piece at the far left). Their draws
// get a viewport widened by the widescreen factor (centred), so they cover the window as they cover 16:9.
// Identified by fragment shader hash (both backends hash the shader code the same way).
float widescreen_effect_stretch(uint64_t fs_hash) {
    static const uint64_t k[] = {
        0xffad3b2d795231a7ull,  // Mysterious Woods fog ring (Field 06C...; found 2026-10-09 by skipping shaders)
        0xd66b33b13b2eac29ull,  // Mysterious Woods haze layer
        0x1372d4fe34dd4bb4ull,  // Mysterious Woods light-shaft boxes (their sides: vertical streaks at the far left)
    };
    if (g_wide <= 1.0f) return 1.0f;
    for (size_t i = 0; i < sizeof k / sizeof k[0]; i++)
        if (k[i] == fs_hash) return g_wide;
    // dungeon darkness around the camera: a hard-edged dark oval once a room shows wider than 16:9 (boxed rooms
    // keep the original vignette)
    extern bool g_room_wide;
    if (fs_hash == 0xc42e882c08c5e5ebull && g_room_wide) return g_wide;
    return 1.0f;
}

// Effects over the whole screen drawn straight into the shown image, that are neither a layout pane nor read the scene: taken
// for a piece of the HUD they stayed in the 16:9 box, with a hard edge above and below (16:10) or at the sides (21:9). They
// fill the window instead, as they fill the screen at 16:9. By fragment shader hash (g_cur_fs_hash).
bool widescreen_effect_fills(uint64_t fs_hash) {
    static const uint64_t k[] = {  // Pokémon Z-A (particles)
        0x7f2ba605c4789f79ull,  // the red edge when the player is hurt
        0x5fb85ff849f3fdcdull,  // a trainer battle's opening: the white lines from the sides
        0x08d781ae828e8e19ull,  // the same: the black bars above and below
    };
    if (g_game_is_la) return false;
    for (size_t i = 0; i < sizeof k / sizeof k[0]; i++) if (k[i] == fs_hash) return true;
    return false;
}

// Untextured quads drawn with a full-screen viewport are taken for fades and flashes and fill the window
// (runtime/nvn/renderer.m), but a layout pane draws that way too, whatever its size: the speaker-less message box's
// dark band (622x46 behind the rounded box, "Wow! This looks pretty heavy!...") came out stretched to the window's
// width, two dark bars beside the box at 32:9 (user 2026-10-20). A layout (ui2d) draw's vertex uniforms hold the
// projection (floats 0-15), the pane's model-view rows (16-27) and its rect (132-135: width, height, left, top; y up).
static bool ortho(const float *u) { return u[15] == 1 && u[12] == 0 && u[13] == 0 && u[0] > 0; }  // (the projection's)
// (a layout seen by a camera, its panes a distance away and some of them tilted: the start page of Pokémon Z-A's Pokédex)
static bool seen(const float *u) { return !g_game_is_la && u[15] == 0 && u[14] < 0 && u[12] == 0 && u[13] == 0 && u[0] > 0; }
bool widescreen_ui_tilted(const float *u, uint64_t size) { return u && size == 560 && seen(u) && fabsf(u[24]) + fabsf(u[25]) > 0.001f; }
// The pane's bounds on the screen (-1..1 each way; false: not a layout draw).
bool widescreen_ui_pane_bounds(const float *u, uint64_t size, float lo[2], float hi[2]) {
    if (!u || size != 560 || !(ortho(u) || seen(u)) || u[5] == 0) return false;
    float w = u[132], h = u[133], l = u[134], t = u[135];
    if (!(w > 0) || !(h > 0) || !(w < 1e5f) || !(h < 1e5f)) return false;
    lo[0] = lo[1] = 1e9f, hi[0] = hi[1] = -1e9f;
    for (int i = 0; i < 4; i++) {
        float x = l + (i & 1 ? w : 0), y = t - (i & 2 ? h : 0);
        float X = u[16] * x + u[17] * y + u[19], Y = u[20] * x + u[21] * y + u[23], Z = u[24] * x + u[25] * y + u[27];
        float d = u[14] * Z + u[15];  // (1, or how far away it is)
        if (!(d > 0)) return false;
        float n[2] = {(u[0] * X + u[1] * Y + u[2] * Z + u[3]) / d, (u[4] * X + u[5] * Y + u[6] * Z + u[7]) / d};
        for (int k = 0; k < 2; k++) lo[k] = fminf(lo[k], n[k]), hi[k] = fmaxf(hi[k], n[k]);
    }
    return true;
}
#define PLACE_MARK 0.09375f  // (za_place)
static bool place_mark(float v) { return fabsf(v * 4 - floorf(v * 4) - PLACE_MARK * 4) < 0.004f; }
// F1 > HUD width: a layout's draw as a piece of the HUD (hud_groups.h), from its vertex uniforms and the number of images it
// has. False: neither a pane nor a text (a 128-byte transform, anchored at its text box: it counts with its origin).
bool widescreen_ui_piece(const float *u, uint64_t size, int images, HudPiece *p) {
    memset(p, 0, sizeof *p);
    if (widescreen_ui_pane_bounds(u, size, p->lo, p->hi)) {
        p->marks = place_mark(u[19]) + place_mark(u[23]);  // (drawn at a place in the world)
        p->cut = images > 1 && !(p->lo[0] <= -0.99f && p->hi[0] >= 0.99f && p->hi[0] - p->lo[0] <= 3.6f);  // (not a shade over the whole screen)
        return true;
    }
    if (!u || size != 128 || !ortho(u)) return false;
    p->marks = place_mark(u[3] * 960) + place_mark(u[7] * 540);
    for (int k = 0; k < 2; k++) p->lo[k] = p->hi[k] = u[4 * k + 3];
    return true;
}
// (a piece whose layout isn't known, by its own edges: layouts.c found no hook; axis 0: across, 1: up / down)
int widescreen_ui_own_side(const float *u, uint64_t size, int images, int axis, uint64_t frame) {  // (render thread)
    static HudRow row = {.left = -2, .right = 2};
    HudPiece p;
    if (!widescreen_ui_piece(u, size, images, &p)) return 0;
    int in_row = axis ? 0 : hud_row(&row, &p, frame), side = hud_alone(&p, axis);  // (hud_row hears of all of them)
    return side ? side : in_row;
}
// (the same: at a place in the world, which its marks in both directions say)
bool widescreen_ui_own_world(const float *u, uint64_t size) {
    HudPiece p;
    return widescreen_ui_piece(u, size, 1, &p) && p.marks == 2;
}
// true for bounds that don't cover the screen: a smaller pane (such a draw stays in the 16:9 box)
bool widescreen_ui_bounds_partial(const float lo[2], const float hi[2]) {
    return lo[0] > -0.99f || hi[0] < 0.99f || lo[1] > -0.99f || hi[1] < 0.99f;
}
bool widescreen_ui_pane_partial(const float *u, uint64_t size) {  // (the uniforms' pane: renderer.m)
    float lo[2], hi[2];
    return widescreen_ui_pane_bounds(u, size, lo, hi) && widescreen_ui_bounds_partial(lo, hi);
}

// Off in rooms that should keep 16:9 framing (interiors, dungeons) -- see widescreen_update.
static bool g_allowed = true;
static bool g_indoor;
// Pokémon Z-A's wider view and F1 > Field of view: its cameras' projection settings (kind, 0 a perspective one, +0x190,
// near, far, fovy in radians, aspect +0x1a0), changed as the camera's update (2.0.2 f_70018cff60) begins, which makes the
// projection from them; the culling (f_70000b3210) and what the shaders are told (f_70018c0820) read the same ones. The
// screen's cameras say 16:9: theirs becomes the window's. Other shapes (render-to-texture cameras) are left alone. The
// game writes a camera's settings when they change, not every frame: ours are told from its own by their value, and its
// own are kept here for the next change of the window or the option.
// (It was hooked at f_70018b4260 before, a cache of texture samplers, whose keys never said 16:9: the picture was
// stretched to the window.) Needs game code with entry pads (built with code mods): without them the window stays 16:9
// with bars (widescreen_allowed_for).
static GuestFn za_view_body;
typedef struct { uint64_t cam; float fovy, aspect, set_fovy, set_aspect; unsigned used; } ZaCam;
typedef struct { float set, own; unsigned used; } ZaSet;
enum { ZA_CAMS = 64, ZA_SETS = 256 };
static ZaCam za_cams[ZA_CAMS];
static ZaSet za_fovys[ZA_SETS], za_aspects[ZA_SETS];
static unsigned za_tick;  // (in each table the one not used for the longest gives its place up)
static pthread_mutex_t za_cams_lock = PTHREAD_MUTEX_INITIALIZER;
static ZaCam *za_cam(uint64_t cam) {
    ZaCam *old = za_cams;
    for (ZaCam *e = za_cams; e < za_cams + ZA_CAMS; e++) {
        if (e->used && e->cam == cam) { e->used = ++za_tick; return e; }
        if (e->used < old->used) old = e;
    }
    *old = (ZaCam){.cam = cam, .set_fovy = -1, .set_aspect = -1, .used = ++za_tick};
    return old;
}
// (the game also copies one camera's angle and shape into another, f_70000ad6c0, f_7001231920, f_7001232840: ours are
// known by their value wherever they turn up, or they would be widened a second time)
static float za_own(ZaSet *t, float v) {
    for (int i = 0; i < ZA_SETS; i++) if (t[i].used && t[i].set == v) { t[i].used = ++za_tick; return t[i].own; }
    return v;
}
static void za_note(ZaSet *t, float set, float own) {
    if (set == own) return;
    ZaSet *at = t;
    for (int i = 0; i < ZA_SETS; i++) {
        if (t[i].used && t[i].set == set) { at = &t[i]; break; }
        if (t[i].used < at->used) at = &t[i];
    }
    *at = (ZaSet){set, own, ++za_tick};
}
static void za_view_update(Cpu *c) {
    uint64_t cam = c->x[0];
    float *fovy = (float *)(uintptr_t)(cam + 0x19c), *aspect = (float *)(uintptr_t)(cam + 0x1a0);
    if (*(const uint32_t *)(uintptr_t)(cam + 0x190) == 0) {
        pthread_mutex_lock(&za_cams_lock);
        ZaCam *e = za_cam(cam);
        bool changed = *fovy != e->set_fovy || *aspect != e->set_aspect;
        if (*fovy != e->set_fovy) e->fovy = za_own(za_fovys, *fovy);
        if (*aspect != e->set_aspect) e->aspect = za_own(za_aspects, *aspect);
        float f = e->fovy, a = e->aspect;
        if (a == 16.0f / 9.0f) {
            a *= g_wide;
            if (g_wide < 1.0f && f > 0.02f && f < 2.8f) f = 2 * atanf(tanf(f / 2) / g_wide);  // (taller: as wide as at 16:9, more above and below)
            if (g_settings.fov != FOV_GAME && f > 0.02f && f < 2.8f)  // (the walking camera's 66 becomes that, the others scale with it)
                f = 2 * atanf(tanf(f / 2) * tanf((float)g_settings.fov * (3.14159265f / 360)) / (0.36397f * 16 / 9));  // (tan 20 x 16 / 9)
        }
        if (changed && ENV("LARECOMP_LOG_FOV"))
            LOG("[fov] camera %llx: fovy %g (the game's %g) -> %g, aspect %g (%g) -> %g\n", (unsigned long long)cam, *fovy,
                e->fovy, f, *aspect, e->aspect, a);
        za_note(za_fovys, f, e->fovy), za_note(za_aspects, a, e->aspect);
        *fovy = e->set_fovy = f, *aspect = e->set_aspect = a;
        pthread_mutex_unlock(&za_cams_lock);
    }
    za_view_body(c);
}
// Where a place in the world is on the screen, for everything drawn over it (quest markers, name tags, prompts, the
// target): 2.0.2 f_70001ec8e0(world position) -> x8: its pixel of 1920x1080, +0x10: the same from the middle, +0x20: on
// screen. Worked out with the camera above, so 1920 x 1080 is the whole window, while the HUD is laid out in a 16:9 box
// in its middle: places are moved out by as much as the window is bigger than the box. With F1 > HUD position moving the
// HUD's corners out, what is drawn at a place must not go with them: it is told by the place's fraction of a unit, which
// the layout's pieces keep (they sit whole and quarter units from it).
static GuestFn za_place_body;
static void za_place(Cpu *c) {
    float *o = (float *)(uintptr_t)c->x[8];
    za_place_body(c);
    float w = g_wide;
    if (w > 1.0f) o[0] = 960 + (o[0] - 960) * w, o[4] *= w;
    else if (w < 1.0f && w > 0) o[1] = 540 + (o[1] - 540) / w, o[5] /= w;
    if (w != 1.0f) for (int i = 4; i < 6; i++) o[i] = floorf(o[i] * 4) / 4 + PLACE_MARK;
}

static bool za_view_tried, za_layout_tried, za_names;  // (za_names: a layout's name is known to be at +0x30)
static uint64_t za_layout_at;
RT_ON_RESET(za_view_reset) {  // (codehooks_reset: the pads)
    za_view_body = za_place_body = NULL; za_view_tried = za_layout_tried = za_names = false; za_layout_at = 0;
    memset(za_cams, 0, sizeof za_cams), memset(za_fovys, 0, sizeof za_fovys), memset(za_aspects, 0, sizeof za_aspects);
}

// The functions, found by their first instructions (any game version; they must be there once): 0 if not (another build's
// code: nothing hooked, the window stays 16:9)
static void za_view_find(uint64_t at[3]) {
    enum { N = 11 };
    static const uint32_t code[3][N] = {
        {0xd10243ff, 0xa9057bfd, 0xf90033f7, 0xa90757f6, 0xa9084ff4, 0x910143fd, 0xf9407408, 0xaa0003f3, 0xb4000308, 0xf9401d14, 0xf9417668},
        {0xd10243ff, 0xa9047bfd, 0xa90567fa, 0xa9065ff8, 0xa90757f6, 0xa9084ff4, 0x910103fd, 0x6f00e400, 0xaa0803f4, 0x3900811f, 0xad000100},
        {0xf9400c08, 0xb40002c8, 0xa9bd7bfd, 0xf9000bf5, 0xa9024ff4, 0x910003fd, 0xaa0003f5, 0xaa0103f3, 0xaa0103e0, 0xaa1503e1, 0xaa0203f4}};  // (a layout's Draw)
    const Module *m = &g_modules[0];
    const uint32_t *t = (const uint32_t *)(uintptr_t)(m->base + m->text_off);
    uint64_t n = m->text_size / 4;
    int found[3] = {0, 0, 0};
    for (uint64_t i = 0; i + N <= n; i++)
        if (t[i] == code[0][0] || t[i] == code[2][0])  // (the first two begin with the same)
            for (int k = 0; k < 3; k++)
                if (!memcmp(t + i, code[k], sizeof code[k])) at[k] = m->base + m->text_off + i * 4, found[k]++;
    for (int k = 0; k < 3; k++) if (found[k] != 1) at[k] = 0;
}

static bool wide_wanted(void) { return g_allowed && g_settings.aspect != ASPECT_ORIGINAL && !ENV("LARECOMP_NO_WIDESCREEN"); }

// (once per boot, and only with the wide view wanted - F1 > Aspect ratio other than 16:9 - or another field of view: the search reads all of main's
// code, ~50 MB, on the present thread, and the hook stays in the game's camera code until the next boot; Original 16:9
// after it puts the keys back to 16:9)
static void za_view_hook(void) {
    if (g_game_is_la || za_view_body || za_view_tried || (!wide_wanted() && g_settings.fov == FOV_GAME)) return;
    za_view_tried = true;
    uint64_t at[3] = {0, 0, 0};
    za_view_find(at);
    extern bool codehooks_entry_body(uint64_t addr, GuestFn to, GuestFn *body);
    if (at[0] && at[1] && codehooks_entry_body(at[1], za_place, &za_place_body)) codehooks_entry_body(at[0], za_view_update, &za_view_body);
    za_layout_at = at[2];
    static const uint8_t v202[8] = {0xB1, 0xF1, 0x2F, 0xD9, 0x19, 0xEA, 0xE8, 0x6A};
    za_names = !memcmp(g_main_build_id, v202, sizeof v202);
    LOG("[widescreen] Pokémon Z-A camera at %llx, places on the screen at %llx: %s\n", (unsigned long long)at[0],
        (unsigned long long)at[1], za_view_body ? "hooked" : "not hooked (16:9)");
}
bool widescreen_names(void) { return za_names; }
// The call that records a layout (layouts.c), only once the window isn't 16:9
static void za_layout_hook(void) {
    if (za_layout_tried || !za_view_body || !widescreen_boxed()) return;
    za_layout_tried = true;
    extern bool layouts_hook(uint64_t at);
    LOG("[widescreen] Pokémon Z-A layouts at %llx: %s\n", (unsigned long long)za_layout_at,
        layouts_hook(za_layout_at) ? "hooked" : "not hooked, F1 > HUD width moves each piece by its own edges");
}

// (Link's Awakening: its widescreen hooks. Pokémon Z-A: only with its camera hook on - without it a filled window was the
// 16:9 picture stretched, #176 -, and not in an upright window)
bool widescreen_allowed_for(double w, double h) {
    return (g_game_is_la || (za_view_body && (w >= h || g_settings.aspect != ASPECT_AUTO))) && wide_wanted();
}

// Pokémon Z-A: its camera was looked for and can't be changed (another build's code): F1 > Field of view says so
bool widescreen_no_camera(void) { return za_view_tried && !za_view_body; }

void widescreen_set_allowed(bool on) { g_allowed = on; }

// Interiors and dungeons use cameras that never load the patched overworld aspect (site 0). Count
// site-0 loads per presented frame; frames without any are framed 16:9 (pillar/letterboxed).
static volatile uint64_t g_site0_frame = ~0ull;
static int g_indoor_streak, g_outdoor_streak;

RT_ON_RESET(widescreen_reset) { g_indoor = false; g_indoor_streak = g_outdoor_streak = 0; }

void widescreen_frame_end(uint64_t frame) {
    za_view_hook();
    za_layout_hook();
    extern void effects_frame(void);
    effects_frame();
    extern void characters_frame(void);
    characters_frame();
    extern void distances_frame(void);
    distances_frame();
    extern void timelines_frame(void);  // runtime/hle/timelines.c
    timelines_frame();
    extern void shots_frame(void);  // runtime/hle/shots.c
    shots_frame();
    extern void first_step_frame(void);  // runtime/hle/firststep.c
    first_step_frame();
    extern void deadends_frame(void);  // runtime/hle/deadends.c
    deadends_frame();
    extern void scripts_frame(void);  // runtime/hle/scripts.c
    scripts_frame();
    extern void detail_frame(void);  // runtime/hle/detail.c
    detail_frame();
    extern void cutscene_scale_frame(void);  // runtime/hle/cutscene_scale.c
    cutscene_scale_frame();
    extern void ground_frame(void);  // runtime/hle/ground.c
    ground_frame();
    extern void party_record_frame(void);  // runtime/hle/party_record.c
    party_record_frame();
    extern void mouse_cam_frame(void);  // runtime/hle/mouse_cam.c
    mouse_cam_frame();
    extern void am_mode_frame(void);  // runtime/services/am.c
    am_mode_frame();
    bool saw = g_site0_frame == frame;
    if (saw) { g_outdoor_streak++; g_indoor_streak = 0; }
    else { g_indoor_streak++; g_outdoor_streak = 0; }
    bool was = g_indoor;
    if (!g_indoor && g_indoor_streak >= 3) g_indoor = true;
    if (g_indoor && g_outdoor_streak >= 1) g_indoor = false;
    if (was != g_indoor && ENV("LARECOMP_LOG_INDOOR"))
        LOG("[widescreen] %s at frame %llu\n", g_indoor ? "interior (16:9 framing)" : "overworld (wide)", (unsigned long long)frame);
}

float rt_aspect_site(int site) {
    if (site == 0) { extern uint64_t renderer_present_count(void); g_site0_frame = renderer_present_count(); }
    static long mask = -2;
    if (mask == -2) mask = getenv("LARECOMP_ASPECT_SITES") ? strtol(getenv("LARECOMP_ASPECT_SITES"), NULL, 0) : -1;
    float base = 16.0f / 9.0f;
    if (mask != -1 && !(mask & (1L << site))) return base;
    return base * g_wide;  // the output's aspect (wider or narrower than 16:9)
}

// Culling aspect: the game's own value (camera field), widened like the camera.
float rt_cull_aspect(float orig) {
    static float last = -1;
    if (orig != last && ENV("LARECOMP_LOG_CULL")) { LOG("[widescreen] culling aspect field %f\n", orig); last = orig; }
    return rt_aspect_site(6) * (orig > 0.1f && orig < 10.0f ? orig / (16.0f / 9.0f) : 1.0f);
}

// Sky and sea pieces past the north edge (tools/patches.py SKYSEA_BOX_SITES): a piece shows while Link is within
// its reach plus half a 16:9 view (7.5). A wider view reaches further: half its extra width, doubled for the far
// (top) edge of the perspective view, where the sky is.
float rt_skysea_margin(void) {
    return g_wide > 1.0f ? 15.0f * (g_wide - 1.0f) : 0.0f;
}

// Vertical field of view: unchanged for wide outputs; for tall ones (factor < 1) widened so the
// horizontal view stays what the game shows at 16:9.
float rt_fovy(float orig) {
    static float last = -1;
    if (orig != last && ENV("LARECOMP_LOG_CULL")) { LOG("[widescreen] fovy field %f\n", orig); last = orig; }
    if (g_wide >= 1.0f || !(orig > 0)) return orig;
    bool degrees = orig > 3.2f;  // radians otherwise
    float half = (degrees ? orig * (float)M_PI / 180.0f : orig) * 0.5f;
    float wide = 2.0f * atanf(tanf(half) / g_wide);
    return degrees ? wide * 180.0f / (float)M_PI : wide;
}

// Interiors: the indoor shadow setup runs while an interior is rendered (tools/patches.py).
static uint64_t g_indoor_frame;
float rt_indoor_aspect(void) {
    extern uint64_t renderer_present_count(void);
    uint64_t f = renderer_present_count();
    if (ENV("LARECOMP_LOG_INDOOR") && f / 60 != g_indoor_frame / 60) LOG("[widescreen] indoor at frame %llu\n", (unsigned long long)f);
    g_indoor_frame = f;
    return 16.0f / 9.0f;
}

void romfs_file_read_hook(const char *path) { (void)path; }

// Interior backdrop (16:9 quad covering the overworld behind rooms), identified by shader code hash.
static uint64_t g_backdrop_hash = 0;  // set below once known
static uint64_t g_backdrop_frame = ~0ull;
void widescreen_backdrop_seen(uint64_t hash) {
    static const uint64_t known[] = {BACKDROP_HASHES};
    for (unsigned i = 0; i < sizeof known / sizeof known[0]; i++)
        if (known[i] && hash == known[i]) { extern uint64_t renderer_exec_frame(void); g_backdrop_frame = renderer_exec_frame(); }
    (void)g_backdrop_hash;
}
// Interiors and dungeons only render their 16:9 centre. Besides the backdrop detection, the game's current level
// decides: in play and not on the overworld ("Field") -> boxed. That also covers fades and loading frames, where
// no backdrop is drawn and the sides would show stale pixels.
static bool level_is_interior(void) {
    extern int game_in_play(void);
    if (!game_in_play()) return false;
    uint64_t ps = LD64(GA(PLAYER_STATUS_PTR));  // PlayerStatus*: current level name at +0
    if (!ps) return false;
    const char *lv = (const char *)(uintptr_t)ps;
    return lv[0] && strcmp(lv, "Field") != 0;
}

bool widescreen_frame_boxed(uint64_t frame) {
    static bool last;
    static uint64_t interior_until;  // keep boxing briefly after leaving: the first (dark) frames still show stale sides
    if (!g_game_is_la) return false;  // (Link's Awakening's rooms and title; Pokémon Z-A: not in play is all it knows)
    bool in = level_is_interior();
    if (in) interior_until = frame + 8;
    // title / file select (not in play): 16:9 screens; the title's logo glow is drawn too large in the wide image
    // (a blurred copy in the left bar, user 2026-10-09)
    extern int game_in_play(void);
    bool b = g_backdrop_frame == frame || in || frame < interior_until || !game_in_play();
    if (b != last && ENV("LARECOMP_LOG_INDOOR")) LOG("[widescreen] boxed %d at frame %llu\n", b, (unsigned long long)frame);
    last = b;
    return b;
}

// Rooms wider than one screen (multi-cell dungeon rooms, caves, side-view passages) show what the wide camera sees as
// far as the 16:9 view ever reaches on each side, at its scroll limit there (the whole end wall, its doors and the
// dark past it), instead of the 16:9 box; past that, black. Single-screen rooms stay boxed (the 16:9 view doesn't
// scroll there).
// The current camera zone (the level's zone record: id, AABB min at +0x10, max at +0x20, camera params at +0x30)
// is reached through [[sdk+0xcf9e38]+0x680] (found 2026-10-09 by pointer scans, LARECOMP_FIND_FLOATS_PATH);
// the camera's view-projection comes from the scene UBO (vertex slot 5: view, projection, view-projection).
static float g_vp[16];  // rows
bool g_room_wide;  // the last presented frame showed a room wider than 16:9
static uint64_t g_vp_frame = ~0ull;
void widescreen_scene_ubo(const float *u, uint64_t size) {
    // (the frame being translated, as the present that crops it numbers it: with the render thread on, the game
    // thread's counter is already a frame ahead here, and every room read as "no scene camera" - boxed 16:9)
    extern uint64_t renderer_exec_frame(void);
    uint64_t f = renderer_exec_frame();
    if (size != 320 || g_vp_frame == f) return;  // (the frame's first scene draw)
    if (u[12] != 0 || u[13] != 0 || u[14] != 0 || u[15] != 1 || u[30] != -1 || u[31] != 0) return;  // perspective
    memcpy(g_vp, u + 32, sizeof g_vp);
    g_vp_frame = f;
}

static bool heap_ptr(uint64_t p) { return p >= HEAP_BASE && p + 0x40 <= HEAP_BASE + HEAP_MAX && !(p & 7); }

// The world point seen at ndc (x, y) of the scene camera (g_vp): on the floor (y 0) for top-down rooms, on the plane
// z = zc for side views.
static bool view_point(float x, float y, bool side, float zc, float p[3]) {
    const float *r0 = g_vp, *r1 = g_vp + 4, *r3 = g_vp + 12;
    // (r0 - x r3) . p = 0, (r1 - y r3) . p = 0 with p = (x, 0, z, 1) or (x, y, zc, 1)
    float q0[4], q1[4];
    for (int i = 0; i < 4; i++) q0[i] = r0[i] - x * r3[i], q1[i] = r1[i] - y * r3[i];
    int j = side ? 1 : 2, k = side ? 2 : 1;  // (j: the unknown besides x; k: the fixed coordinate)
    float kv = side ? zc : 0;
    float a = q0[0], b = q0[j], e = -(q0[k] * kv + q0[3]), d = q1[0], f = q1[j], g = -(q1[k] * kv + q1[3]);
    float det = a * f - b * d;
    if (fabsf(det) < 1e-6f) return false;
    p[0] = (e * f - b * g) / det, p[j] = (a * g - e * d) / det, p[k] = kv;
    return true;
}

// Current camera zone's box; false when there is none (title, overworld, loading).
static bool current_zone(float lo[3], float hi[3], uint32_t *id) {
    if (!g_game_is_la) return false;
    uint64_t o = LD64(GA(SDK_SYSTEM_OBJECT));
    if (!heap_ptr(o)) return false;
    uint64_t z = LD64(o + 0x680);
    if (!heap_ptr(z)) return false;
    const float *f = (const float *)(uintptr_t)(z + 0x10);
    for (int i = 0; i < 3; i++) {
        lo[i] = f[i], hi[i] = f[4 + i];
        if (!(hi[i] > lo[i]) || hi[i] - lo[i] > 2000) return false;
    }
    *id = *(const uint32_t *)(uintptr_t)z;
    return true;
}

// The current camera zone record (a dungeon room, an interior), 0 when there is none (overworld, title, loading).
// (Frame pacing: runtime/nvn/pace.c - a room change is a new scene.)
uint64_t game_camera_zone(void) {
    float lo[3], hi[3];
    uint32_t id;
    return current_zone(lo, hi, &id) ? LD64(LD64(GA(SDK_SYSTEM_OBJECT)) + 0x680) : 0;
}

// Horizontal crop (uv of the wide image): ROOM_CROP for a room wider than one screen (u0..u1), ROOM_BOX for a
// single-screen room (16:9 box), ROOM_FULL when the zone doesn't match the camera (no box: the game's camera clamps
// for the wide view, so a 16:9 box around a stale zone's centre cut Link out - user 2026-10-09), ROOM_KEEP when
// there's no recent scene camera (keep the last choice; after half a second without one, e.g. menus: box).
enum { ROOM_KEEP, ROOM_BOX, ROOM_CROP, ROOM_FULL };
static int room_crop(uint64_t frame, double shape, float *u0, float *u1) {
    float lo[3], hi[3];
    uint32_t id;
    if (ENV("LARECOMP_NO_ROOM_WIDE")) return ROOM_BOX;
    if (g_vp_frame > frame || g_vp_frame + 4 < frame) return g_vp_frame + 30 < frame ? ROOM_BOX : ROOM_KEEP;  // (menus: no scene)
    if (!current_zone(lo, hi, &id)) return ROOM_FULL;
    const float *r0 = g_vp, *r3 = g_vp + 12;
    bool side = hi[2] - lo[2] < 6.0f;  // side-view zones are thin in z (the camera looks along z)
    // the point under the screen centre (ndc 0, 0): on the floor (y 0) for top-down rooms, on the zone's centre
    // plane for side views
    float c[3];
    if (!view_point(0, 0, side, (lo[2] + hi[2]) / 2, c)) return ROOM_KEEP;
    int r;
    bool wide = hi[0] - lo[0] >= 16.0f;  // (cells are 15)
    if (c[0] < lo[0] - 1 || c[0] > hi[0] + 1) r = ROOM_FULL;  // camera outside the zone: stale zone
    else if (!wide) r = fabsf(c[0] - (lo[0] + hi[0]) / 2) < 1.0f ? ROOM_BOX : ROOM_FULL;  // centred or stale
    else {
        // The 16:9 game camera's scroll range in this zone: it stops where the bottom corner of its view on the floor
        // is one tile (1.5) past the zone's edge (Key Cavern 03B-03C at 16:9 and 21:9, Ukuku Prairie cave 02C), in
        // side views where its edge meets the zone's (Bottle Grotto 05D); a zone narrower than that keeps it at the
        // centre. The wide camera is clamped the same way for its own wider view, so it scrolls less (or not at all).
        float zc = (lo[2] + hi[2]) / 2, pb[3], pb0[3], pm[3];
        if (!view_point(1, -1, side, zc, pb) || !view_point(0, -1, side, zc, pb0) || !view_point(1, 0, side, zc, pm))
            return ROOM_KEEP;
        float bottom16 = (pb[0] - pb0[0]) / g_wide, mid16 = (pm[0] - c[0]) / g_wide;  // half widths of a 16:9 view
        float mid = (lo[0] + hi[0]) / 2;
        float margin = side ? 0.0f : 1.5f;
        float cmin = fminf(mid, lo[0] - margin + bottom16), cmax = fmaxf(mid, hi[0] + margin - bottom16);
        // Shown: as far as the 16:9 view ever reaches on each side (at the scroll limit: the whole wall, its doors and
        // the dark past it), taken on the screen's middle row, never less than the 16:9 box. A room the wide view
        // holds whole shows black on both sides.
        float ndc[2];
        r = ROOM_CROP;
        for (int e = 0; e < 2; e++) {
            float x = e ? cmax + mid16 : cmin - mid16;
            float w = r3[0] * x + r3[1] * c[1] + r3[2] * c[2] + r3[3];
            if (!(w > 0.01f)) return ROOM_KEEP;
            ndc[e] = (r0[0] * x + r0[1] * c[1] + r0[2] * c[2] + r0[3]) / w;
        }
        float b0 = (float)((1.0 - 1.0 / shape) / 2), b1 = 1.0f - b0;
        *u0 = fminf(b0, fmaxf(0.0f, (ndc[0] + 1) / 2));
        *u1 = fmaxf(b1, fminf(1.0f, (ndc[1] + 1) / 2));
        if (ENV("LARECOMP_LOG_ROOMCAM") && frame % 30 == 0)
            LOG("[roomcam] f%llu zone %u x %.2f..%.2f, camera x %.2f, 16:9 camera range %.2f..%.2f -> shown x %.2f..%.2f "
                "(u %.3f..%.3f)\n", (unsigned long long)frame, id, lo[0], hi[0], c[0], cmin, cmax, cmin - mid16,
                cmax + mid16, *u0, *u1);
    }
    static uint32_t last_id = ~0u;
    static int last_r = -1;
    if ((id != last_id || r != last_r) && ENV("LARECOMP_LOG_INDOOR"))
        LOG("[widescreen] zone %u x %.1f..%.1f z %.1f..%.1f%s, camera x %.1f: %s at frame %llu\n", id, lo[0], hi[0], lo[2],
            hi[2], side ? " (side view)" : "", c[0], r == ROOM_CROP ? "crop" : r == ROOM_BOX ? "box" : "full (stale zone)",
            (unsigned long long)frame);
    last_id = id, last_r = r;
    return r;
}

// Presented part of the image (crop: uv origin and size) and its place in the window: interiors and dungeons show
// their 16:9 centre (taller outputs: the 16:9 band), rooms wider than one screen what 16:9 shows of them (room_crop).
void widescreen_present_crop(uint64_t frame, double shape, float crop[4], double *vx, double *vy, double *vw, double *vh) {
    static uint64_t last;  // (last wide boxed frame: room changes slide the edges instead of jumping)
    static float cu0, cu1;
    crop[0] = crop[1] = 0, crop[2] = crop[3] = 1;
    g_room_wide = false;
    if (shape == 1.0 && ENV("LARECOMP_LOG_ROOMCAM")) {  // (LARECOMP_LOG_ROOMCAM: the camera and crop every 30 frames,
        float a, b;                                     // at 16:9 too, to check the scroll range against the game's)
        extern int game_in_play(void);
        if (game_in_play()) room_crop(frame, shape, &a, &b);
    }
    if (shape == 1.0 || !widescreen_frame_boxed(frame)) return;
    if (shape < 1.0) {
        crop[1] = (float)((1.0 - shape) / 2); crop[3] = (float)shape;
        double nh = *vh * shape; *vy += (*vh - nh) / 2; *vh = nh;
        return;
    }
    static int mode = ROOM_BOX;
    float u0 = 0, u1 = 1;
    static float k0, k1;  // (ROOM_KEEP: the last target)
    extern int game_in_play(void);
    int m = game_in_play() ? room_crop(frame, shape, &u0, &u1) : ROOM_BOX;
    if (m == ROOM_KEEP) m = mode, u0 = k0, u1 = k1;
    if (m == ROOM_BOX) u0 = (float)((1.0 - 1.0 / shape) / 2), u1 = 1.0f - u0;
    if (m == ROOM_FULL) u0 = 0, u1 = 1;
    mode = m, k0 = u0, k1 = u1;
    g_room_wide = m != ROOM_BOX;
    if (frame <= last + 2 && frame > last) {
        const float step = 0.03f;  // of the image width per frame
        cu0 += fmaxf(-step, fminf(step, u0 - cu0));
        cu1 += fmaxf(-step, fminf(step, u1 - cu1));
    } else {
        cu0 = u0, cu1 = u1;
    }
    last = frame;
    crop[0] = cu0, crop[2] = cu1 - cu0;
    *vx += *vw * cu0, *vw *= cu1 - cu0;
}

// Current level name for logs ("-" when not in play).
const char *game_level_name(void) {
    if (!g_game_is_la) return "-";  // (Link's Awakening's player status: no level name for another game)
    extern int game_in_play(void);
    uint64_t ps = LD64(GA(PLAYER_STATUS_PTR));
    return game_in_play() && ps && *(const char *)(uintptr_t)ps ? (const char *)(uintptr_t)ps : "-";
}
