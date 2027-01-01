// User settings (larecomp.ini next to the executable's working directory), edited from the in-game menu.
#pragma once
#include "cosmetic_colour.h"
#include <stdbool.h>
#include <stdint.h>
#include "ui_lang.h"

#define POPIN_RULES 2  // (cache/popin: tools/za/pop_in.py REVISION)
#define FOV_GAME 66  // (40 degrees up and down)
#ifdef __APPLE__
#define SHOW_FPS_MOST 1  // (nvn/limited.c: Vulkan only)
#else
#define SHOW_FPS_MOST 2
#endif
enum { VSYNC_FAST, VSYNC_ON, VSYNC_OFF };  // (mailbox, fifo, immediate presents; Fast is the default)
#define HUD_WIDTH_AUTO (-1)
// What F1 > HUD width comes to for a picture this wide against 16:9: Auto is all the way out when taller, else none
static inline int hud_width_for(int setting, float wide) {
    return setting != HUD_WIDTH_AUTO ? setting : wide < 0.99f ? 100 : 0;
}
enum { ASPECT_AUTO = 0, ASPECT_ORIGINAL = 1, ASPECT_4_3 = 2, ASPECT_16_10 = 3, ASPECT_21_9 = 4 };
enum { RES_MATCH = 0, /* 1..8 = 1x..8x */ RES_DYNAMIC = 9, RES_Q75 = 10, RES_Q25 = 11, RES_Q50 = 12, RES_X15 = 13,
       RES_PCT = 14 /* render_pct */ };
// (11 was 67% of the display: larecomp.ini "67%" now loads as RES_Q75)
enum { UPSCALE_BILINEAR = 0, UPSCALE_METALFX = 1 /* macOS */, UPSCALE_FSR1 = 2 /* Windows: AMD FSR 1 */,
       UPSCALE_DLSS = 3 /* Windows, Linux: NVIDIA DLSS (vulkan/dlaa.c), the scene at dlss_render% */ };
#ifdef __APPLE__
#define UPSCALE_SHARP UPSCALE_METALFX  // each OS's non-bilinear upscaler (the default)
#else
#define UPSCALE_SHARP UPSCALE_FSR1
#endif
enum { AA_OFF = 0, AA_SMAA = 1 };
enum { FLOOR_AUTO = 0, FLOOR_LOW, FLOOR_HIGH, FLOOR_FULL, FLOOR_N };  // (Underwater detail)
// Sharpening (AMD FSR 1's RCAS, runtime/nvn/vulkan/exec.c post_process): Auto = FSR's own after its upscale only
enum { SHARPEN_AUTO = 0, SHARPEN_OFF, SHARPEN_LOW, SHARPEN_MEDIUM, SHARPEN_HIGH, SHARPEN_N };
enum { PROMPTS_AUTO = 0, PROMPTS_NINTENDO = 1, PROMPTS_XBOX = 2, PROMPTS_PLAYSTATION = 3, PROMPTS_KEYBOARD = 4, PROMPTS_STEAMDECK = 5 };  // (keyboard: Pokémon Z-A's font glyphs, runtime/hle/pl.c)
enum { MOUSE_CAM_OFF = 0, MOUSE_CAM_HOLD = 1 /* right button held */, MOUSE_CAM_CAPTURED = 2 /* cursor held by the window */ };
// Which face button confirms in our own menus (runtime/ui/pad_nav.mm); the game's input is never affected
enum { MENU_CONFIRM_GAME = 0, MENU_CONFIRM_CONTROLLER = 1 };
// F1 > Rendering > Compatibility (Vulkan): GPU features some drivers fail with, each Auto / On / Off from the next start;
// the LARECOMP_* variable named in each still wins
enum { GPU_DYN_VERTEX = 0 /* LARECOMP_VK_DYN_VERTEX */, GPU_OVERLAP /* LARECOMP_GPU_OVERLAP */,
       GPU_STRAIGHT /* LARECOMP_SHADER_FLAT */, GPU_XFB_MIRROR /* LARECOMP_VK_XFB_MIRROR */,
       GPU_ROBUST2 /* LARECOMP_VK_ROBUST2 */, GPU_TEX_PREFETCH /* LARECOMP_TEX_PREFETCH */,
       GPU_SHADER_PREP /* LARECOMP_SHADER_PREP */, GPU_PAGES_OUTSIDE /* LARECOMP_VK_PAGES_OUTSIDE */, GPU_COMPAT_N };
// the GPU's PCI vendor (Vulkan: device.c, before any feature is decided; 0: not known) and a feature's state: its
// LARECOMP_* variable, else F1 > Compatibility, else on (robust access 2: off on AMD GPUs, #39)
extern unsigned g_gpu_vendor;
extern bool g_gpu_dozen;  // (vulkan/device.c) the device is Dozen: DirectX 12 underneath
extern bool g_gpu_radv;   // (vulkan/device.c) the driver is Mesa's RADV: AMD GPUs on Linux, the Steam Deck
bool gpu_feature_on(int feature, const char *env);
bool gpu_feature_auto(int feature);
// What a Compatibility option came to this session, told where it is decided: logged, and shown next to Auto in F1
void gpu_compat_note(int feature, bool on);
extern signed char g_gpu_compat_auto[];  // (per GPU_*: what Auto came to, 0 / 1; -1: not decided yet, or not on Auto)
enum { GPU_AUTO = 0, GPU_ON = 1, GPU_OFF = 2 };
enum { FG_ENGINE_AUTO, FG_ENGINE_DLSS, FG_ENGINE_BUILTIN };  // (Settings.fg_engine; auto: DLSS where it runs and makes as many)
enum { TAA_GAME = 0, TAA_FSR2 = 1, TAA_DLAA = 2, TAA_FSR3 = 3, TAA_FSR4 = 4, TAA_XESS = 5 /* Windows: Intel XeSS */ };  // (Settings.taa)
enum { TIMER_POS_LEFT = 0, TIMER_POS_RIGHT = 1 };  // the run timer's corner (bottom left / right)
enum { CHAOS_LETTERS_OFF = 0, CHAOS_LETTERS_EXPLORED = 1, CHAOS_LETTERS_MAP = 2 /* explored, all with the Map */ };
// System language served to the game (runtime/services/am.c GetDesiredLanguage, services/hid_set.c GetLanguageCode):
// the game picks its text language from it, as it would from the Switch's own system setting. LANG_AUTO follows the
// host locale ($LC_ALL / $LC_MESSAGES / $LANG); the rest are the codes of the languages the game has text for.
enum { LANG_AUTO = 0, N_LANGUAGES = 12 };
extern const char *const g_language_codes[N_LANGUAGES];  // what the game is told: "ja", "en-US", "es", ...
extern const char *const g_language_names[N_LANGUAGES];  // for the menu ("Auto", "Japanese", ..., "Spanish")

typedef struct {
    int aspect;          // ASPECT_*: auto = the window's own (wider/taller views), original = the game's 16:9, others; bars around it
    int hud_width;       // Pokémon Z-A not at 16:9: % of the extra space the HUD's sides move out by (0: the 16:9 box), or
                         // HUD_WIDTH_AUTO (ini: auto)
    bool hud_zero_old;   // the 0 is from before Auto existed, and no 2.0.2 game has been seen yet (settings_hud_game)
    bool fullscreen;
    bool fullscreen_wait;  // ... from the next PLAY on, the first since a first start switched it on (settings_fullscreen_start)
    // F1 > Output resolution and Render scale: the size drawn is the one times the other
    int res_w, res_h;    // Output resolution: a smaller size the display reports, or a usual one (settings_res_sizes), 0 x 0:
                         // Native. Kept while this display or shape doesn't have it (Native then: settings_res_box)
    int res_mode;        // Render scale, the one size, with upscaling and without: RES_MATCH (100%), RES_Q75/50/25,
                         // RES_PCT (render_pct). From an older file 1..4 and RES_X15 too, N x the Switch's 1080p whatever
                         // Output resolution is, until a row is changed (RES_DYNAMIC: a word of the ini's only)
    int render_pct;      // RES_PCT: percent of Output resolution's width and height
    bool res_auto;       // never chosen: the default for this GPU (settings_resolve_defaults); saved as "auto"
    int upscaler;        // UPSCALE_*: how a lower internal resolution reaches the window (MetalFX: macOS, FSR 1: Windows)
    bool upscaler_auto;  // never chosen: the default for this GPU (settings_resolve_defaults); saved as "auto"
    int antialias;       // AA_*: anti-aliasing of the game image before it is scaled to the window
    int sharpen;         // SHARPEN_*: sharpening of the image in the window (Vulkan)
    int taa;             // Pokémon Z-A: TAA_*: AMD FSR 2's, FSR 3.1's, NVIDIA DLAA's or Intel XeSS's temporal anti-aliasing in place of the
                         // game's own (vulkan/exec.c fsr2_copy, vulkan/fsr3.cpp, vulkan/dlaa.c, vulkan/xess.c)
    int taa_render;      // with it: the scene's share of the resolution in percent, 50-100 (F1: 67 / 59 / 50, FSR upscales it; 100: anti-aliasing only)
    int dlss_render;     // Upscaler NVIDIA DLSS: the scene's share of the internal resolution in percent, 33-99 (F1 DLSS mode:
                         // 67 Quality, 58 Balanced, 50 Performance, 33 Ultra Performance); DLSS replaces the temporal AA
    int xess_render;     // Temporal AA Intel XeSS: the same for it, 33-100, by its modes' names (vulkan/xess_rules.h; F1: 100 Native Anti-Aliasing,
                         // 77 Ultra Quality Plus, 67 Ultra Quality, 59 Quality, 50 Balanced, 43 Performance, 33 Ultra Performance)
    bool up_dynamic;     // F1 > Dynamic resolution (nvn/output_scale.c): the size follows the load, from Render scale's (with
                         // upscaling: its quality's) down to dyn_lowest. ini: resolution_dynamic; without upscaling
                         // `resolution = dynamic` says it
    int dyn_lowest;      // ... the least it goes down to, percent of Resolution per side, 33-100; 0: Auto
                         // (nvn/output_scale.c output_scale_lowest)
    int dlss_model;      // DLSS's and DLAA's model, NVIDIA's render preset: 0 the one DLSS picks for the mode, 6 F (DLSS 3), 11 K
                         // (DLSS 4), 12 L, 13 M (DLSS 4.5); ini: auto / f / k / l / m
    int gpu_compat[GPU_COMPAT_N];  // GPU_AUTO / GPU_ON / GPU_OFF per GPU_* feature (Compatibility)
    char gpu_name[256];  // Graphics card: the Vulkan device to run on, by name ("": Auto; vulkan/device.c pick_device)
    bool dx12;           // Graphics API (Windows): DirectX 12 through the shipped Dozen (Mesa's Vulkan on Direct3D 12,
                         // dx12/ next to the exe) instead of the GPU's Vulkan driver (vulkan/device.c ui_window_init)
    float volume;        // master volume, 1 = 100%
    bool reverb;         // room reverb effect
    bool movie_audio;
    int show_fps;  // 0 off, 1 the frame rate, 2 and what limits it (nvn/limited.c)
    bool mystery_gift;   // Pokémon Z-A: Mystery Gift from mystery_gift/ (bcat.c; nifm reports a connection: misc.c)
    bool fps60;  // Pokémon Z-A: its frame clock at 1/60 s per frame (runtime/hle/framepace.c)
    bool dof, bloom;  // Pokémon Z-A 2.0.2: the game's depth of field and bloom (false: off, runtime/hle/effects.c). At once
    int fov;       // Pokémon Z-A: the walking camera's horizontal field of view at 16:9, in degrees (60 to 110; FOV_GAME: the
                   // game's own cameras, runtime/hle/widescreen.c). At once
    bool aniso16;  // Texture filtering High: 16x anisotropic and trilinear on every mipmapped sampler (runtime/nvn/vulkan/textures.c)
    bool hdr;            // HDR output when Windows has the display in HDR mode (vulkan/device.c, exec.c vk_hdr_encode)
    int hdr_peak;        // HDR: the brightest highlights, nits
    int hdr_paper;       // HDR: white in the HUD and menus, and the scene below its highlights, nits ("paper white")
    int vsync;           // F1 > Display > V-Sync, VSYNC_* (vulkan/present_rules.h); the ini's present_mode
    int frame_generation; // vulkan/framegen.c: 0 off, 2 .. 4: frames shown for each of the game's
    int fg_engine;       // ... and what makes them, FG_ENGINE_*
    int reflex;          // NVIDIA Reflex (vulkan/reflex.c): 0 off, 1 on, 2 on + boost
    int anti_lag;        // AMD Anti-Lag 2 (vulkan/antilag.c): 0 off, 1 on
    int opmode;     // the mode the game is told it runs in, at once (runtime/services/am.c): 0 auto (docked), 1 docked (1080p), 2 handheld (720p)
    int gtao;            // ambient occlusion (GTAO): 0 off, 1 low, 2 medium, 3 high (vulkan/exec.c)
    int gtao_range;      // how far it reaches: 0 near, 1 wide (vulkan/exec.c gtao_wide)
    int gtao_strength;   // its strength, percent (25-100; 100 the default look)
    int ssgi;            // indirect light (screen-space GI): 0 off, 1 low, 2 medium, 3 high (vulkan/exec.c ssgi_apply)
    int ssgi_strength;   // its strength, percent (50-300; 100 one physical bounce)
    int motion_blur;     // motion blur: 0 off, 1 low, 2 medium, 3 high (vulkan/exec.c mblur_ms)
    bool detailed_clouds;  // the clouds with finer detail than the game's textures of them have (vulkan/exec.c sky_twin)
    bool contact_shadows;  // contact shadows: small sun shadows where things touch (vulkan/exec.c contact_before_lighting)
    bool water_ssr;      // water reflections (vulkan/exec.c water_apply)
    int water_mode;      // how they are found: 0 screen search, 1 mirrored picture (SSPR), 2 mirrored scene (planar)
    bool water_depth;    // water: deeper is darker and bluer (from its real depth), in the same pass
    bool water_caustics; // water: moving light patterns on the floor under it
    int water_floor;     // water: how sharp the floor under it is, FLOOR_* (vulkan/exec.c floor_before)
    bool water_vivid;    // water: a more turquoise, slightly glowing look (stylized; off: the game's colours)
    int tex_hd_cache_mb;    // HD pack images kept in memory once read (MB; 0: none): vulkan/textures.c hd_pending_process
    bool tex_hd, tex_dump;  // HD texture packs (textures/hd) on; dump the game's textures (textures/dump): vulkan/textures.c
    int shadow_res;    // 1-4: shadow maps drawn at that many times the game's size (vulkan/textures.c)
    bool soft_shadows; // the sun's shadows wider away from what casts them (vulkan/exec.c sun_twin)
    int shadow_sharp;  // 1-4: the game's shadow filter that many times narrower, up to shadow_res (vulkan/exec.c)
    bool dpad_move;      // the d-pad (and arrow keys) move Link like the stick
    bool rumble;         // controller vibration from the game (runtime/hle/input.c)
    int rumble_strength; // its intensity, percent (25 / 50 / 75 / 100)
    bool controller_light; // the controller's light bar shows Link's health (runtime/led.h, hle/input.c)
    bool bg_input;       // controllers keep working while the window isn't in front (SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS)
    bool move_360;       // analog movement in any direction (the game snaps the stick to 8): runtime/hle/qol.c
    bool battle_abxy_position;  // while a move is chosen (ZL held), the controller's A/B/X/Y go by position: runtime/hle/input.c
    bool xbox_attack_layout;    // opt-in battle pane presentation overlay; applied on next boot, never remaps input
    int mouse_camera;    // MOUSE_CAM_*: how the mouse turns the camera (runtime/hle/input.c)
    float mouse_sens;    // mouse camera speed, 1 = default
    bool mouse_direct;   // the mouse turns the camera itself instead of pushing the right stick: runtime/hle/mouse_cam.c
    int rstick_snap;     // degrees: a right stick this close to an axis is put on it (0 = off): runtime/hle/input.c
    int lstick_deadzone; // percent of the left stick's travel read as rest (0 = off, the stick goes raw): runtime/hle/input.c
    int rstick_deadzone; // percent of the right stick's travel read as rest (0 = off, the default): camera drift, #275
    int lstick_outer;    // percent of its travel from which the left stick reads as full (a pad's diagonals stop short)
    bool blur_removal;   // no tilt-shift blur at the top / bottom of the screen
    bool hide_hero_icon; // no Hero Mode icon on the HUD
    bool mirror_mode;    // the world mirrored left to right (Gameplay tab): renderers + runtime/hle/input.c
    int language;        // LANG_AUTO or an index into g_language_codes: the game's text language
    int prompts;         // PROMPTS_*: button glyphs (auto = follow the controller SDL reports): runtime/nvn/texpatch.c
    int menu_confirm;    // MENU_CONFIRM_*: game layout (the game's A confirms) or the controller's convention
    bool inv_keys;       // randomizer: show every dungeon's keys on the pause menu's Items page
    bool tracker;        // randomizer: check tracker on the pause menu's Map page
    int tracker_filters; // its filter bar (runtime/ui/tracker_overlay.mm bits), -1 = the defaults; no menu row
    int chaos_letters;   // CHAOS_LETTERS_*: room-shuffle doorway letters on the dungeon map
    bool aspect_asked;   // the start screen's one-time "authentic 16:9 or unlocked?" question was answered
    int video_rec;       // VREC_*: the recommended video settings (settings_video_recommend) - applied, to apply, to offer
    bool video_wait;     // ... applied before the game version was known (settings_video_game)
    bool video_note;     // ... the note in the game that they are there was shown (menu.mm video_note)
    bool menu_tip_seen;  // the start screen's one-time "how to open the menu" note was shown (first PLAY ever)
    bool onedrive_kept;  // the start screen's OneDrive warning (Windows) was answered with Keep here
    // cheats (runtime/ui/cheats.mm), applied every frame while a save is loaded
    bool cheat_hearts;   // health kept full
    bool cheat_ammo;     // bombs / arrows / magic powder kept full (for the bags Link owns)
    bool cheat_rupees;   // rupees kept at 999
    bool cheat_hookshot; // hookshot latches onto any surface (Gameplay tab; runtime/hle/hookshot.c; seeds made with it: always)
    bool no_buff_drops;  // no Guardian Acorns / Pieces of Power (Gameplay tab; runtime/hle/qol.c; seeds made with it: always)
    // difficulty (runtime/ui/difficulty.mm)
    float diff_damage;   // damage taken multiplier (1 = normal)
    float walk_speed;    // Link's walking speed multiplier (1 = normal; Gameplay tab, runtime/hle/qol.c)
    bool walk_speed_dungeons;  // walk speed also indoors: houses, caves, dungeons (Gameplay tab, under Walk speed)
    bool diff_ohko;      // any hit kills
    bool diff_hero;      // Hero Mode flag forced on in the loaded save (2x damage, no recovery hearts)
    // cosmetics (Cosmetics tab, runtime/ui/menu.mm), live, never part of a seed: colour rows of the shared palette
    // (runtime/cosmetic_colour.h; Default = the game's own, for the tunic also the seed's)
    CosColour tunic, hearts;  // runtime/nvn/texpatch.c (tunic map, heart tints)
    CosColour hair, shield;   // runtime/nvn/recolour_link.c
    CosColour skin;           // runtime/nvn/texpatch.c skin_apply
    CosColour leaves, grass;  // the overworld's foliage, runtime/nvn/recolour_seasons.c
    CosColour sand;           // the beaches, the desert, the sandy south (recolour_seasons.c)
    int enemy_colours;        // 0 Off, 1 Random per seed, 2 Random every load (runtime/nvn/recolour_enemies.c)
    int screen_filter;        // 0 Off, 1 Game Boy, 2 Game Boy Color, 3 Grayscale (runtime/nvn/screen_filter.h)
    // speedrun (Gameplay tab; runtime/hle/run_timer.c, runtime/livesplit.c)
    bool timer;            // the in-game run timer in the corner (game time: level loads don't count)
    int timer_pos;         // TIMER_POS_*: which bottom corner it sits in
    bool livesplit;        // drive LiveSplit (its Server component) over TCP: start, splits, game time
    char livesplit_host[64];  // host:port of the LiveSplit Server ("localhost:16834")
    char rando_seed[128];  // active randomizer seed (rando/<name>/), empty = vanilla
    char rando_options[48];  // the Randomizer tab's New seed options: a seed ID without its random part (empty = defaults)
    bool fps60_lock;  // with fps60: stays at 60 even when this PC can't hold it (slow motion below; runtime/hle/framepace.c)
    int fps_target;   // Pokémon Z-A 2.0.2: any frame rate, 30..1000 (= uncapped; runtime/hle/framepace.c za_fps_target). 0: 60 or 30, by fps60
    int background_fps;  // Pokémon Z-A: the most frames a second without the window's focus, 30 or 5. 0: no limit of its own, -1: not chosen, 30 on 2.0.2 and none on older versions (nvn/objects.c background_fps)
    bool frame_dt;    // Pokémon Z-A: the world's step from a wall-clock accumulator (runtime/hle/framepace.c
                      // rt_za_frame_dt) - the same game speed at any frame rate. Off: the game's own step (slow motion
                      // below 60 fps). On by default; LARECOMP_FRAME_DT=0 / 1 overrides it at load.
    bool smooth_anim; // Pokémon Z-A 2.0.2: distant characters animate every frame (runtime/hle/framepace.c
                      // rt_za_smooth_anim). On by default; LARECOMP_SMOOTH_ANIM=0 / 1 overrides it at load.
    bool first_step;  // Pokémon Z-A 2.0.2: the player's first step one tick sooner than the game's (runtime/hle/firststep.c)
    bool full_detail; // Pokémon Z-A: every model at its full detail at any distance (cache/maxlod, made from the
                      // player's game files by zaprompts --maxlod: runtime/ui/launcher.mm launcher_maxlod_kick;
                      // layered by runtime/services/fs.c, from the next start). 2.0.2: at once, without files
                      // (runtime/hle/detail.c). Off by default (GPU time). #190
    int draw_dist;    // Pokémon Z-A: the world's LOD / culling distances in percent (100: the game's; 150, 200, 300):
                      // cache/drawdist, made from the player's files by zaprompts --drawdist (runtime/ui/launcher.mm
                      // launcher_drawdist_kick), layered by runtime/services/fs.c, from the next start. 2.0.2: at once,
                      // without files (runtime/hle/distances.c). #190
    int appear_dist, load_dist;  // Pokémon Z-A: how near the player must be for people, Pokémon and items to appear, and
                      // for pieces of the world to load, in percent (100: the game's; 150, 200, 300: load's only for Lumiose's
                      // buildings, the rest stops at 200): cache/popin,
                      // made as cache/drawdist is (tools/za/pop_in.py), from the next start. 2.0.2: at once, as above
    int people_limit;  // Pokémon Z-A 2.0.2: how many people and Pokémon are shown at once (20: the game's; to 40 in steps of 5):
                      // runtime/hle/characters.c
    bool content_stones;  // Pokémon Z-A, F1 > Content: the Ranked Battle Mega Stones in the Mega Shard exchange, and
    bool content_trade;   // trade evolutions without a trade (cache/content, made from the player's files by zaprompts
                          // --content: runtime/ui/launcher.mm launcher_content_kick; layered by runtime/services/fs.c).
                          // Off by default; from the next start
    int ui_lang;      // UI_LANG_*: the start screen's language (runtime/ui/launcher.mm); auto = the system's
    // mods/ folders (runtime/services/fs.c layers them): '|' between names. order: first wins where two replace the
    // same file (folders not listed come after, by name); off: not loaded. Edited on the start screen's Mods page.
    char mods_order[1024];
    char mods_off[1024];
    // the mods whose code runs (exefs: subsdk programs, .pchtxt patches - runtime/codemods.c, runtime/gamebuild.c):
    // off unless listed, each turned on after a warning on the Mods page (LARECOMP_CODE_MODS=1: all of them)
    char mods_code_on[1024];
} Settings;


enum { N_ENEMY_COLOUR_MODES = 3, N_SCREEN_FILTERS = 4 };
extern const char *const g_screen_filters[N_SCREEN_FILTERS];  // (the menu's names)
extern const char *const g_enemy_colour_modes[N_ENEMY_COLOUR_MODES];  // (the menu's names)
enum { UI_LANG_AUTO = 0, UI_LANG_EN = 1, UI_LANG_PT = 2, UI_LANG_ZH = 3 };
// Our own screens (the start screen, the F1 menu) in Portuguese: ui_lang, or for auto the system's language.
// UI_TR("English", "Português") picks the line; Simplified Chinese (picked on the start screen, never by auto) looks the
// English up (runtime/ui_lang.h: when a CJK font was found, else English).
bool settings_ui_portuguese(void);
bool settings_ui_chinese(void);
#define UI_TR(en, pt) (settings_ui_portuguese() ? (pt) : ui_zh_ready() ? ui_zh(en) : (en))
#define UI_TRD(en) (ui_zh_ready() ? ui_zh(en) : (en))  // (English from elsewhere: N_ in a table, a function)
// name is one of list's '|'-separated entries
bool settings_list_has(const char *list, const char *name);
bool settings_mod_code_on(const char *name);  // mods/<name>'s code runs (Mods page; LARECOMP_CODE_MODS=1: all)

extern Settings g_settings;

void settings_load(void);
// Linux: AMD Anti-Lag 2's Mesa layer (25.3 to 26.2) was enabled at this start only with the option on (no LARECOMP_ANTI_LAG):
// switched in F1 there, it takes effect at the next start (menu.mm row_anti_lag)
bool settings_alag_by_option(void);
void settings_save(void);
// F1 > Underwater detail where the game draws that many lines, with another water option on or not: the floor's size as a
// part of the picture's (2: half, 1: all; 0: the game's own copy, a quarter). Once a frame
int settings_water_floor(int lines, bool others);
extern bool g_settings_fresh;  // no settings file at load: a first start (runtime/hle/bindings.c bind_pad_first_start)
// At device init: the defaults that depend on the GPU. integrated (Vulkan: an integrated GPU; never on macOS): plain
// bilinear upscaling instead of the sharp upscaler, whose pass at the window's size costs as much as the game's frame
// there (UHD 770: FSR 1 + SMAA 8 ms of GPU per frame at 1080p, 20 ms at 4K), and Dynamic resolution instead of Match
// display. A player's own choice is kept. Anti-aliasing is off by default everywhere. LARECOMP_INTEGRATED=0/1 (test):
// treat the GPU as dedicated / integrated.
void settings_resolve_defaults(bool integrated);
void settings_hud_game(bool is_202);  // the game's version, as far as known: an old HUD width 0 becomes Auto on 2.0.2

// Recommended video settings for this PC (settings.c settings_video_recommend, once the GPU device is set up): a profile
// from the GPU (type, video memory, model), the CPU's threads and the RAM; with the display's rate it sets the frame limit and
// texture filtering. For everyone Fullscreen, Aspect ratio Auto, Output resolution Native and Render scale 100%. It turns on
// neither upscaling nor frame generation; a player who uses an upscaler keeps it. larecomp.ini "video_recommended":
// auto (the release's file: applied at the first start), done (applied or declined: never touched again), none (the start
// screen offers it once; started without one, a note in the game says where they are). The key missing: none with a line
// of what it sets in the file (one from before the recommendation), else auto. "video_recommended_for": what was taken, and
// for which display. On another one that one's take the place of whatever of it is still set. A Steam Deck gets its own
// preset (VPROF_DECK), the same on every display: nothing is noted for that.
enum { VREC_AUTO = 0, VREC_ASK = 1, VREC_DONE = 2 };
enum { VPROF_LIGHT = 0, VPROF_MEDIUM, VPROF_HIGH, VPROF_ULTRA, VPROF_DECK, VPROF_N };
enum { DECK_NO = 0, DECK_LCD, DECK_OLED };
enum { VUP_OFF = 0, VUP_FSR2, VUP_FSR3, VUP_FSR4, VUP_DLSS, VUP_XESS };  // (F1 > Upscaling's choices, several settings each)
typedef struct {         // the PC, as the rules see it
    unsigned vendor;     // the GPU's PCI vendor
    const char *gpu;     // ... its name
    bool integrated;
    uint64_t vram;       // bytes
    int threads, ram_gb;
    int deck;            // DECK_*: a Steam Deck, by its model (settings_video_recommend fills it in)
    int w, h, hz;        // the display, in pixels (0: not known, taken as 1920x1080 at 60 Hz)
    int game;            // the game version: 1 2.0.2, -1 another one, 0 not known yet
} VideoPc;
typedef struct { int size, up, share, fps; } VideoChoice;  // F1's Resolution (RES_*), Upscaling (VUP_*), its quality in
                                                           // percent (100: Native AA, 0: Dynamic) and Frame limit
typedef struct {
    bool known;          // computed (the GPU device is set up)
    int profile;         // VPROF_*
    int fps;             // the frame limit
    int fps_any;         // ... with a game version that runs at any rate (settings_video_game)
    bool aniso16;
    int w, h, hz;        // the display's picture with Aspect ratio Auto (hz 0: not known)
    char gpu[96];        // the GPU's name, for the start screen's question
} VideoRec;
extern VideoRec g_video_rec;
const char *video_profile_name(int profile, bool pt);
void settings_video_pick(const VideoPc *pc, VideoRec *r);  // the rules alone (tools/test_video_recommend.py)
void settings_video_recommend(const VideoPc *gpu);         // threads and ram_gb filled in here
bool settings_fullscreen_start(bool start_screen);  // the window is made full screen (false: Fullscreen is off, or waits for PLAY)
bool settings_fullscreen_play(void);          // PLAY, or a start without the start screen: it waits no longer (saved). true: it did
void settings_video_game(bool any_rate);      // the game's version is known: 2.0.2 runs at any rate, older ones at 30 or 60
void settings_video_apply_recommended(void);  // the recommended values into g_settings (not saved)
// F1 > Aspect ratio changed: Output resolution keeps its lines in the new shape, where there is such a size
void settings_aspect_set(int aspect);
VideoChoice settings_video_now(bool any_rate);  // what g_settings has
// ... and what comes of it, with the saved size and quality where Dynamic moves them. dlss: DLSS runs, or starts with the
// game (else FSR or XeSS behind it does, if there is one); fsr: that one isn't off after errors
VideoChoice settings_video_drawn(bool any_rate, bool dlss, bool fsr);
bool settings_video_matches_recommended(bool any_rate);  // (the picture drawn in full screen, not the words)
bool settings_video_any_rate(void);           // the game version runs at any rate (settings_video_game; true: not known yet)
bool settings_video_full(void);               // Fullscreen is on, or on a Steam Deck the window has the whole screen anyway
bool settings_video_keeps(void);              // the player's upscaling stays as it is
bool settings_video_in_use(void);             // matches, Fullscreen, Aspect ratio and texture filtering too: F1's row
void settings_video_answered(bool used);      // the player used them or kept their own (not saved)
bool settings_video_unanswered(void);         // nobody was asked yet, and they aren't what is set
// The Steam Deck's own settings (F1 > Graphics preset, and what a Deck starts with at its first start): settings.c
bool settings_deck_model(void);    // this PC is a Steam Deck (LARECOMP_STEAM_DECK=0, 1 OLED, 2 LCD: test)
void settings_deck_apply(void);    // into g_settings (not saved)
bool settings_deck_matches(void);  // all of them are set
void settings_deck_enter(void);    // the menu's preset row: applied, what they replace remembered ...
void settings_deck_leave(void);    // ... and put back as the row moves on
const char *settings_res_name(int res_mode);
// The display's size in pixels and the sizes it reports (SDL_GetFullscreenDisplayModes), as often as they are looked at
#define MAX_DISPLAY_MODES 256
void settings_display(int w, int h, const int (*modes)[2], int n);
// The game's window in pixels, or the picture's box in it: the start screen's, which the game goes on in, then the game's.
// In full screen it is the display's size (0 x 0: not known, taken as that)
void settings_window(double w, double h);
// The picture in that window, as output_scale.c draws it: with upscaling (up) what the upscaler puts out. A Render scale
// (RES_*) with the player's Output resolution (stopped: vk_taa_up_stopped), and the recommended one, in full screen
enum { OUT_NATIVE, OUT_SET, OUT_FULLSCREEN };  // (Output resolution; the last: only there, this window is no larger)
typedef struct { double w, h; int pct, out; double out_w, out_h; } VideoSize;  // (pct: as F1 > Render scale says it)
VideoSize settings_video_size(int size, bool up, bool stopped);
VideoSize settings_video_rec_size(void);
// Resolution's sizes below Native for a picture of w x h (Native) on that display, largest first: of its shape, inside it,
// not under about half the display's height. Also the size set, where it is a usual one
int settings_res_sizes(int w, int h, int (*out)[2], int most);
// The chosen Resolution, if this display and shape have it, in a picture whose Native is w x h; else false (Native)
bool settings_res_box(double w, double h, int *bw, int *bh);
bool settings_native(int *w, int *h);  // Native on this display (false: not known)
// F1 > Aspect ratio lists it: Auto, or the display reports a size of that shape (all of them: it reports nothing)
bool settings_aspect_offered(int aspect);
// ... the row's ratios (ASPECT_*, in its order), the one in use among them however it got there; returns how many
int settings_aspect_rows(int out[5], int *cur);
// FSR or XeSS drawing smaller than the picture is what the settings ask for
bool settings_temporal_upscaling(void);
// Once, as soon as it is known whether DLSS runs (nvn/vulkan/device.c): an older file with DLSS chosen gets its one size
void settings_dlss_known(bool runs);
// The most lines a 3x or 4x of an older file comes to: 200% of the display's picture (0: the display is not known)
int settings_res_most_lines(void);
// The lines an older file's N x (1..4, RES_X15) is drawn at; up: with upscaling
int settings_fixed_lines(int mode, bool up, bool handheld);
int settings_render_pct(int mode);  // Render scale's percent for RES_MATCH, RES_Q*, RES_PCT (else 100)
void settings_render_set(int pct);  // ... and the other way (never "auto" again)
extern int g_default_upscaler;  // UPSCALE_*: what the menu shows as the default
extern int g_default_res_mode;  // RES_*: likewise
// An integrated GPU (as settings_resolve_defaults was told): the fixed 1x renders 1280x720 there, what the game itself
// picked on such a GPU (runtime/nvn/output_scale.c)
extern bool g_gpu_integrated;
// The language code to serve the game ("es", "en-US", ...): the setting, or the host locale for LANG_AUTO
const char *settings_language(void);
// That code's name for the menu ("Spanish")
const char *settings_language_name(void);
