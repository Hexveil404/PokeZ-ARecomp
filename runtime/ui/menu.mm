// In-game overlay menu built with Dear ImGui (Metal renderer on macOS, Vulkan elsewhere; input fed from SDL events).
//
// Threads: SDL events arrive on the main thread and are queued; the menu is laid out and drawn on the
// render thread inside backend_present, after the game image, into the same drawable.
#ifdef __APPLE__
#import <Metal/Metal.h>
#endif
#include <SDL3/SDL.h>
#include <math.h>
#include <pthread.h>
#include <algorithm>
#include <atomic>
#include <string>
#include <vector>

#include "imgui.h"
#include "option_rows.h"
#include "frame_rates.h"
#include "imgui_internal.h"  // (NavCursorVisible)
#include "osk.h"
#include "pad_nav.h"
#include "video_recommend.h"
extern "C" void launcher_maxlod_kick(void);  // runtime/ui/launcher.mm: F1 > Full-detail models (#190)
extern "C" int launcher_maxlod_state(void);
extern "C" bool widescreen_no_camera(void);  // runtime/hle/widescreen.c
extern "C" float widescreen_factor(void);  // the same
extern "C" bool g_maxlod_on;  // runtime/services/fs.c
extern "C" void launcher_drawdist_kick(void);  // F1 > Draw distance (#190)
extern "C" int launcher_game_202(void);    // the start screen's chosen game is 2.0.2: 1, another: 0, none yet: -1
extern "C" int launcher_drawdist_state(void);
extern "C" int mystery_gift_support(void);  // runtime/hle/mystery_gift.c: 1 this game version can, 0 it cannot, -1 no game loaded
extern "C" int g_drawdist_pct;
extern "C" bool detail_live(void);  // runtime/hle/detail.c: Full-detail models acts at once
extern "C" bool distances_live(void);  // runtime/hle/distances.c: the three distances act at once
extern "C" bool effects_supported(void);  // runtime/hle/effects.c
extern "C" bool launcher_game_la(void);   // runtime/ui/launcher.mm: the start screen's chosen game is Link's Awakening
extern "C" void launcher_popin_kick(void);  // F1 > People & Pokémon distance, City detail distance
extern "C" int launcher_popin_state(void);
extern "C" int g_popin_appear, g_popin_load;
extern "C" int vk_clouds_known(void);  // the same for the clouds: vulkan/exec.c sky_twin
extern "C" int vk_soft_known(void);  // vulkan/exec.c: -1 this game's shader isn't one we know
extern "C" void launcher_content_kick(void);  // F1 > Content
extern "C" int launcher_content_state(void);
extern "C" bool g_content_on;
void hdpack_rows(bool in_game);  // runtime/ui/launcher_hdpack.h: the HD texture pack made on this PC
#ifdef __APPLE__
#include "imgui_impl_metal.h"
#else
#include "imgui_impl_vulkan.h"
extern "C" bool vk_imgui_backend_init(void);  // runtime/nvn/vulkan/imgui_glue.cpp
extern "C" void vk_imgui_fonts_reload(void);
// runtime/nvn/vulkan/device.c: the command buffer ImGui records into (a secondary one the recorder thread executes in
// the window image's commands, or that buffer itself after the recorder caught up), then handed back
extern "C" void *vk_overlay_begin(void *window_cmd);
extern "C" void vk_overlay_end(void *window_cmd, void *cmd);
#include "../nvn/vulkan/vk_framegen.h"  // (vk_fg_state, vk_fg_rates: frame generation)
#include "../nvn/vulkan/vk_antilag.h"  // (vk_alag_state: AMD Anti-Lag 2)
#include "../nvn/vulkan/vk_reflex.h"  // (vk_rfx_state: NVIDIA Reflex)
extern "C" unsigned vk_present_modes(bool in_game);  // device.c: V-Sync's choices
extern "C" int vk_present_runs(bool in_game);  // ... and the one that runs
extern "C" bool vk_fast_waits(void);  // ... Fast as On, for frame generation on a display with a fixed refresh rate
extern "C" double vk_display_hz(void);
extern "C" double vk_fg_game_rate(double hz, bool waits);  // fg_present.c
extern "C" int vk_hdr_state(void);  // device.c: 0 the display isn't in HDR mode, 1 it is, 2 HDR output on
extern "C" int vk_gpu_names(const char **names, int max);  // device.c: the Vulkan 1.2 GPUs (the Graphics card row)
#endif

extern "C" {
#include "../nvn/limited.h"
#include "../hle.h"
#include "../game_addresses.h"
#include "../settings.h"
#ifndef __APPLE__
#include "../nvn/vulkan/present_rules.h"
#endif
#include "../bugrec.h"
extern int g_game_is_la;  // runtime/kernel.c: Link's Awakening (its own tabs: randomizer, warp, cheats...)
#include "menu.h"
void input_reset(void);
void save_editor_draw(float scale);  // save_editor.mm
extern "C" int game_in_play(void);  // hle/warp.c
void save_editor_on_open(void);
void rando_tab_draw(float scale);
bool warp_tab_draw(float scale);  // warp_tab.mm: true when a warp started
extern "C" void cheats_draw(float scale);  // cheats.mm
extern "C" int settings_on_steam_deck(void);  // settings.c
extern "C" void difficulty_draw(float scale);  // difficulty.mm
void controls_tab_draw(float scale);  // controls_ui.mm
bool controls_ui_took_back(void);
bool rando_tab_took_back(void);  // rando_tab.mm: B went back from the Triforce hunt's count
#include "../input_bind.h"
#include "../paths.h"
#include "../platform.h"
extern "C" bool vk_dlaa_wanted(void);  // (runtime/nvn/vulkan/dlaa.c: F1 > Temporal anti-aliasing DLAA)
extern "C" bool vk_dlaa_available(void);
extern "C" bool vk_dlaa_stopped(void);    // (errors in a row: off until the settings change)
extern "C" bool vk_taa_smooths(void);
extern "C" bool vk_taa_up_stopped(void);  // (exec.c: upscaling, the same)
extern "C" float vk_camera_moved(void);   // (exec.c: video_note)
extern "C" bool vk_fsr3_available(void);
extern "C" bool vk_fsr4_provider(void);
extern "C" bool vk_fsr4_available(void);
#ifdef _WIN32
#include "../dll_check.h"
#endif
#ifndef __APPLE__
#include "../nvn/vulkan/vk_dlaa.h"  // (vk_dlaa_why)
#endif
#ifdef _WIN32
#include "../nvn/vulkan/vk_fsr2.h"  // (vk_fsr3_state)
#include "../nvn/vulkan/vk_xess.h"  // (vk_xess_why)
extern "C" int vk_dx12_state(void);  // (vulkan/device.c: 1 runs, -1 its files weren't there at the start, 0 Vulkan)
#endif
}
#include "../nvn/vulkan/xess_rules.h"  // (every system: menu_video.h has the modes' names and sizes)

#define TR(en, pt) UI_TR(en, pt)  // (runtime/settings.h: English, or Portuguese as the start screen's PT | EN)

// ------------------------------------------------------------------ state shared with the main thread
static std::atomic<bool> g_open{false};
static std::atomic<bool> g_text_busy{false};  // a text field / the on-screen keyboard has the keys (render thread: ui_text_busy)
static std::atomic<bool> g_want_fullscreen_apply{false};
void menu_fullscreen_apply(void) { g_settings.fullscreen_wait = false, g_want_fullscreen_apply.store(true); }
static bool test_window(void) { return getenv("LARECOMP_WINDOW") || getenv("LARECOMP_HIDDEN"); }  // (they stay windows, unless asked)
void menu_fullscreen_play(void) {
    if (!settings_fullscreen_play()) return;
    LOG("[menu] first PLAY: full screen from here on%s\n", test_window() ? " (not a test's window)" : "");
    if (!test_window()) g_want_fullscreen_apply.store(true);
}

struct QEvent {
    enum { KEY, ANALOG, MOUSE_POS, MOUSE_BUTTON, WHEEL, TEXT, RELEASE } kind;
    ImGuiKey key;
    bool down;
    float value, x, y;
    int button;
    char text[32];
};
static pthread_mutex_t q_lock = PTHREAD_MUTEX_INITIALIZER;
static std::vector<QEvent> q_events;
static float g_pixel_density = 1;

static void push(const QEvent &e) {
    pthread_mutex_lock(&q_lock);
    q_events.push_back(e);
    pthread_mutex_unlock(&q_lock);
}
// As the menu or the name entry comes up: nothing is held. They get no input while closed, so a stick or key let go of
// then stayed down for ImGui, and the next time F1 opened its cursor ran on by itself.
static void push_release() { QEvent q = {}; q.kind = QEvent::RELEASE; push(q); }

// A line at the bottom of the screen for a few seconds, from any thread (runtime/hle/framepace.c: 60 fps turned off)
static char g_notice_text[256];
static std::atomic<uint64_t> g_notice_until{0};
extern "C" void menu_notice(const char *text, int seconds) {
    pthread_mutex_lock(&q_lock);
    snprintf(g_notice_text, sizeof g_notice_text, "%s", text);
    pthread_mutex_unlock(&q_lock);
    g_notice_until = SDL_GetTicks() + (uint64_t)seconds * 1000;
}

bool menu_is_open(void) { return g_open.load(); }
static void set_open(bool open);

// Options read only when the game starts (their rows say "from the next start"): in game, a change to them stays
// pending until the player applies it - F1 shows it at the top with Apply / Discard, closing F1 with one pending asks,
// and once applied F1 says a restart is needed. (On the start screen they all apply at Play: nothing pending there.)
// The values when F1 opened (or when last applied) are the ones this session runs with or will start with.
struct RestartSnap {
    int gpu_compat[GPU_COMPAT_N];
    char gpu_name[256];
    int video_rec, language, draw_dist, appear_dist, load_dist, anti_lag;
    bool dx12, full_detail;
};
// AMD Anti-Lag 2 through Mesa's layer on Linux (25.3 to 26.2): loaded at the start only with the option on (settings.c), so a
// change waits for a restart there; elsewhere it applies at once
static bool alag_restart(void) {
#ifndef __APPLE__
    return settings_alag_by_option() && vk_alag_state() == ALAG_OLD_DRIVER;
#else
    return false;
#endif
}
static RestartSnap g_rs;      // (taken when F1 opens in game, and on Apply)
static bool g_rs_taken;       // (F1 opened in game this session)
static bool g_rs_applied;     // (something was applied: a restart is needed)
static bool g_rs_ask;         // (closing with changes pending: the question, next frame)
static void rs_take(RestartSnap *r) {
    memset(r, 0, sizeof *r);
    memcpy(r->gpu_compat, g_settings.gpu_compat, sizeof r->gpu_compat);
    memcpy(r->gpu_name, g_settings.gpu_name, sizeof r->gpu_name);
    r->video_rec = g_settings.video_rec;
    r->language = g_settings.language, r->dx12 = g_settings.dx12;
    if (!detail_live()) r->full_detail = g_settings.full_detail;  // (else it acts at once: nothing pending)
    if (alag_restart()) r->anti_lag = g_settings.anti_lag;
    if (distances_live()) return;  // (these act at once: nothing pending, nothing to put back)
    r->draw_dist = g_settings.draw_dist;
    r->appear_dist = g_settings.appear_dist, r->load_dist = g_settings.load_dist;
}
static void rs_put(const RestartSnap *r) {
    memcpy(g_settings.gpu_compat, r->gpu_compat, sizeof r->gpu_compat);
    memcpy(g_settings.gpu_name, r->gpu_name, sizeof r->gpu_name);
    g_settings.video_rec = r->video_rec;
    g_settings.language = r->language, g_settings.dx12 = r->dx12;
    if (!detail_live()) g_settings.full_detail = r->full_detail;
    if (alag_restart()) g_settings.anti_lag = r->anti_lag;
    if (distances_live()) return;
    g_settings.draw_dist = r->draw_dist;
    g_settings.appear_dist = r->appear_dist, g_settings.load_dist = r->load_dist;
}
static bool rs_pending(void) {
    if (!g_rs_taken) return false;
    RestartSnap now;
    rs_take(&now);
    return memcmp(&now, &g_rs, sizeof now) != 0;
}
static void rs_apply(void) {
    rs_take(&g_rs);
    g_rs_applied = true;
    settings_save();
    LOG("[menu] options for the next start applied (a restart is needed)\n");
    menu_notice(TR("Saved. Restart the game to use these changes.",
                   "Salvo. Reinicie o jogo para usar essas mudanças."), 6);
}
static void rs_discard(void) {
    // (before 2.0.2 the Steam Deck preset's distances and models go back: the resolution, frame limit... it brought too)
    if ((!distances_live() && (g_rs.appear_dist != g_settings.appear_dist || g_rs.draw_dist != g_settings.draw_dist ||
                               g_rs.load_dist != g_settings.load_dist)) ||
        (!detail_live() && g_rs.full_detail != g_settings.full_detail)) settings_deck_leave();
    rs_put(&g_rs);
    settings_save();
}

// ---- the video settings recommended for this PC: F1 > Display's first row and its window (video_recommend.mm)
static bool g_video_ask;  // (the row was pressed: the window opens next frame)
static double video_native(double *w, double *h);  // (menu_video.h)
static void row_recommended(void) {
#ifndef __APPLE__
    if (!g_video_rec.known) opt_disable_next();
    const bool used = settings_video_in_use();
    // (a Steam Deck's sets the graphics options too: settings.c deck_values)
    if (opt_action(TR("Recommended settings", "Configurações recomendadas"), used ? TR("In use", "Em uso") : TR("Custom", "Personalizado"),
                   settings_deck_model() ?
                   TR("Fullscreen, Aspect ratio Auto, Output resolution Native, Render scale 100%, and the Steam Deck graphics preset with its "
                      "Frame limit, measured on one. Upscaling is turned off. A window shows them next to yours before anything changes. You can still "
                      "change each of them afterwards.",
                      "Tela cheia, Proporção Auto, Resolução de saída Nativa, Escala de renderização em 100%, e a predefinição gráfica Steam "
                      "Deck com o seu Limite de quadros, medida em um. O upscaling é desligado. Uma janela mostra tudo ao lado do que você usa antes de mudar algo. "
                      "Depois ainda dá para mudar cada opção.") :
                   TR("Fullscreen, Aspect ratio Auto, Output resolution Native, Render scale 100%, and the Frame limit and Texture filtering "
                      "that suit this PC's graphics card, processor and display. Upscaling stays as you set it. A window shows them next to yours "
                      "before anything changes. You can still change each of them afterwards.",
                      "Tela cheia, Proporção Auto, Resolução de saída Nativa, Escala de renderização em 100%, e o Limite de quadros e a "
                      "Filtragem de texturas certos para a placa de vídeo, o processador e a tela deste PC. O upscaling fica como você deixou. Uma janela "
                      "mostra tudo ao lado do que você usa antes de mudar algo. Depois ainda dá para mudar cada opção."), true, !used))
        g_video_ask = true;
#endif
}
static void recommended_window(float scale, bool in_game) {
#ifndef __APPLE__
    if (g_video_ask) g_video_ask = false, ImGui::OpenPopup(VIDEO_WINDOW);
    // (its layout is the start screen's, at 720 lines and with bigger text)
    const int did = video_window(scale * 1.2f, 1, false, in_game);
    if ((did == VIDEO_USED || did == VIDEO_KEPT) && g_rs_taken)  // (the answer needs no restart. Another graphics card's does)
        g_rs.video_rec = strcmp(g_rs.gpu_name, g_settings.gpu_name) ? VREC_DONE : g_settings.video_rec;
#else
    (void)scale, (void)in_game;
#endif
}
// Started without the start screen (RecompLauncher, a shortcut: --play), nobody asked about them. One note in the game says
// where they are, once and never again. Not over a loading screen, a scene's text or a dialog: the player has been
// walking for two seconds, the left stick held and the scene's camera going along
static void video_note(bool busy) {
#ifndef __APPLE__
    extern int32_t g_stick_lx, g_stick_ly;  // (runtime/hle/input.c)
    static uint64_t since;
    static float way;
    if (g_settings.video_rec != VREC_ASK || g_settings.video_note || g_game_is_la) return;
    const float step = vk_camera_moved();  // (metres; more in one frame: a cut)
    if (busy || step < 0 || step > 1.5f || hypotf((float)g_stick_lx, (float)g_stick_ly) < 16000) { since = 0; return; }
    const uint64_t now = SDL_GetTicks();
    if (!since) since = now, way = 0;
    way += step;
    if (now - since < 2000 || way < 2) return;
    since = 0;
    if (!settings_video_unanswered()) return;
    g_settings.video_note = true;
    settings_save();
    LOG("[menu] the recommended video settings' note shown\n");
    menu_notice(TR("Settings recommended for this PC: F1 > Display", "Configurações recomendadas para este PC: F1 > Tela"), 8);
#else
    (void)busy;
#endif
}
extern "C" void menu_test_open(void) {
    set_open(true);
    if (getenv("LARECOMP_MENU_TAB")) { extern int g_tab_request_ext; g_tab_request_ext = atoi(getenv("LARECOMP_MENU_TAB")); }
}

void menu_tabs_focus(bool first_tab);
#ifdef _WIN32
static std::atomic<int> g_menu_opens{0};  // (dll_error: looked again)
#endif
static void set_open(bool open) {
    if (open == g_open.load()) return;
    if (!open && rs_pending()) { g_rs_ask = true; return; }  // (F1 stays open: the question first)
    if (open && !g_rs_taken) rs_take(&g_rs), g_rs_taken = true;
    if (open && getenv("LARECOMP_TEST_RESTART_CHANGE"))  // (test: an option for the next start changed as F1 opens)
        g_settings.dx12 = !g_rs.dx12;
    g_open.store(open);
#ifdef _WIN32
    if (open) g_menu_opens++, vk_fsr3_look_again(), vk_xess_look_again();  // (the DLLs looked for again)
#endif
    input_reset();  // nothing held while the menu had focus leaks into the game
    bind_capture_cancel();
    if (open) {
        push_release();
        save_editor_on_open();
        static bool opened;  // the controller's cursor: the first tab (Controls) the first time this session, later the
        menu_tabs_focus(!opened);  // selected one
        opened = true;
    }
    else { settings_save(); osk_cancel(); g_text_busy = false; }
}

static ImGuiKey key_from_scancode(SDL_Scancode sc) {
    switch (sc) {
    case SDL_SCANCODE_UP: return ImGuiKey_UpArrow;
    case SDL_SCANCODE_DOWN: return ImGuiKey_DownArrow;
    case SDL_SCANCODE_LEFT: return ImGuiKey_LeftArrow;
    case SDL_SCANCODE_RIGHT: return ImGuiKey_RightArrow;
    case SDL_SCANCODE_RETURN: return ImGuiKey_Enter;
    case SDL_SCANCODE_KP_ENTER: return ImGuiKey_KeypadEnter;
    case SDL_SCANCODE_ESCAPE: return ImGuiKey_Escape;
    case SDL_SCANCODE_SPACE: return ImGuiKey_Space;
    case SDL_SCANCODE_TAB: return ImGuiKey_Tab;
    case SDL_SCANCODE_BACKSPACE: return ImGuiKey_Backspace;
    case SDL_SCANCODE_DELETE: return ImGuiKey_Delete;
    case SDL_SCANCODE_HOME: return ImGuiKey_Home;
    case SDL_SCANCODE_END: return ImGuiKey_End;
    case SDL_SCANCODE_PAGEUP: return ImGuiKey_PageUp;
    case SDL_SCANCODE_PAGEDOWN: return ImGuiKey_PageDown;
    case SDL_SCANCODE_LSHIFT: return ImGuiKey_LeftShift;
    case SDL_SCANCODE_RSHIFT: return ImGuiKey_RightShift;
    case SDL_SCANCODE_LCTRL: return ImGuiKey_LeftCtrl;
    case SDL_SCANCODE_RCTRL: return ImGuiKey_RightCtrl;
    case SDL_SCANCODE_LGUI: return ImGuiKey_LeftSuper;
    case SDL_SCANCODE_RGUI: return ImGuiKey_RightSuper;
    case SDL_SCANCODE_A: return ImGuiKey_A;
    case SDL_SCANCODE_C: return ImGuiKey_C;
    case SDL_SCANCODE_V: return ImGuiKey_V;
    case SDL_SCANCODE_X: return ImGuiKey_X;
    case SDL_SCANCODE_Z: return ImGuiKey_Z;
    case SDL_SCANCODE_Q: return ImGuiKey_Q;  // previous tab
    case SDL_SCANCODE_E: return ImGuiKey_E;  // next tab
    default: return ImGuiKey_None;
    }
}


// ---- software keyboard (runtime/hle/swkbd.c: the game's name entry etc.) --------------------------------------
// The game thread waits in menu_keyboard_run (re-presenting the last frame); this dialog takes the text: typed
// directly when the player last used a keyboard, an on-screen keyboard (d-pad + confirm, back deletes, Start / + OK; buttons as in pad_nav.h) when
// they last used a controller.
static std::atomic<int> g_kbd{0};  // 1 open, 2 confirmed, 3 cancelled
static std::atomic<unsigned> g_kbd_sequence{0};
static std::atomic<bool> g_last_pad{false};
static char g_kbd_text[96];
static int g_kbd_max = 8;
static int g_kbd_min = 1;
// (DevTools, runtime/ui/devtools.mm - weak: absent from a build without it)
extern "C" __attribute__((weak)) bool devtools_open(void);
extern "C" __attribute__((weak)) void devtools_toggle(void);
extern "C" __attribute__((weak)) void devtools_frame(void);
extern "C" __attribute__((weak)) void devtools_draw(float w, float h, float scale);
extern "C" __attribute__((weak)) bool devtools_typing(void);  // (a text field of it has the keyboard)
static bool dt_open() { return devtools_open && devtools_open(); }
// The game gets no keys / buttons: the menu, the name entry, or typing in DevTools (its IDE layout leaves the game
// playable in its box otherwise)
static bool capturing() { return g_open.load() || g_kbd.load() == 1 || (dt_open() && devtools_typing && devtools_typing()); }
// The game's name limit counts characters as the console's keyboard does, in UTF-16 units (a character past U+FFFF
// takes two); the text is UTF-8. Cuts s after max_units of them, only between characters (a character left incomplete
// - a cut inside it, or bytes that are no character - goes too, with the rest), and returns how many units are left.
static int kbd_cut(char *s, int max_units) {
    int units = 0;
    for (unsigned char *p = (unsigned char *)s; *p;) {
        int n = *p < 0x80 ? 1 : *p >= 0xc2 && *p <= 0xdf ? 2 : *p >= 0xe0 && *p <= 0xef ? 3 : *p >= 0xf0 && *p <= 0xf4 ? 4 : 0;
        int i = 1;
        while (i < n && (p[i] & 0xc0) == 0x80) i++;
        if (i == n && n > 2 && ((*p == 0xe0 && p[1] < 0xa0) || (*p == 0xed && p[1] > 0x9f) || (*p == 0xf0 && p[1] < 0x90) ||
                                (*p == 0xf4 && p[1] > 0x8f)))
            n = 0;  // (overlong, a surrogate or past U+10FFFF: the game's UTF-8 conversion refuses those too)
        int u = n == 4 ? 2 : 1;
        if (!n || i < n || units + u > max_units) { *p = 0; break; }
        units += u, p += n;
    }
    return units;
}
// The game gets no input while this is true (runtime/hle/input.c): menu or name entry up.
extern "C" bool menu_input_captured(void) { return capturing(); }
// The cursor is needed on screen (runtime/hle/input.c: the mouse camera lets it go): those, and DevTools' panels
extern "C" bool menu_cursor_needed(void) { return capturing() || dt_open(); }

bool menu_handle_event(const SDL_Event *e) {
    static bool back_down, start_down;
    if (g_open.load() && bind_capture_event(e)) return true;  // Controls tab waiting for a new binding: it takes the press
    if (e->type == SDL_EVENT_KEY_DOWN) g_last_pad = false;
    if (e->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN) g_last_pad = true;
    const bool keyboard_open = g_kbd.load() == 1;
    // Queue the keyboard actions with text input so the dialog validates the edited value.
    bool typing = keyboard_open || (g_open.load() && g_text_busy.load());
    switch (e->type) {
    case SDL_EVENT_KEY_DOWN:
        if (!e->key.repeat && e->key.scancode == SDL_SCANCODE_F10 && devtools_toggle && getenv("LARECOMP_DEVTOOLS")) { devtools_toggle(); return true; }
        if (!e->key.repeat && (e->key.scancode == SDL_SCANCODE_F1 ||
                               (e->key.scancode == SDL_SCANCODE_ESCAPE && !keyboard_open && !g_open.load()))) {
            if (!typing) set_open(!g_open.load());  // (Esc with the menu open goes to ImGui below: it cancels a field)
            return true;
        }
        if (!e->key.repeat && (e->key.scancode == SDL_SCANCODE_F11 ||
                               (!keyboard_open && e->key.scancode == SDL_SCANCODE_RETURN && (e->key.mod & (SDL_KMOD_ALT | SDL_KMOD_GUI))) ||
                               (e->key.scancode == SDL_SCANCODE_F && (e->key.mod & SDL_KMOD_GUI) && (e->key.mod & SDL_KMOD_CTRL)))) {
            g_settings.fullscreen = !g_settings.fullscreen;
            menu_fullscreen_apply();
            settings_save();
            return true;
        }
        /* fallthrough */
    case SDL_EVENT_KEY_UP: {
        if (!capturing()) return false;
        bool down = e->type == SDL_EVENT_KEY_DOWN;
        if (!keyboard_open && down && e->key.scancode == SDL_SCANCODE_ESCAPE) {  // Esc: back out of popups, else close
            QEvent q = {};
            q.kind = QEvent::KEY; q.key = ImGuiKey_Escape; q.down = true; push(q);
            q.down = false; push(q);
            return true;
        }
        ImGuiKey k = key_from_scancode(e->key.scancode);
        if (keyboard_open && down && e->key.repeat &&
            (k == ImGuiKey_Enter || k == ImGuiKey_KeypadEnter || k == ImGuiKey_Escape))
            return true;
        if (k != ImGuiKey_None) { QEvent q = {}; q.kind = QEvent::KEY; q.key = k; q.down = down; push(q); }
        return true;
    }
    case SDL_EVENT_TEXT_INPUT:
        if (!capturing()) return false;
        { QEvent q = {}; q.kind = QEvent::TEXT; strlcpy(q.text, e->text.text, sizeof q.text); push(q); }
        return true;
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN: case SDL_EVENT_GAMEPAD_BUTTON_UP: {
        bool down = e->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN;
        if (e->gbutton.button == SDL_GAMEPAD_BUTTON_BACK) back_down = down;
        if (e->gbutton.button == SDL_GAMEPAD_BUTTON_START) start_down = down;
        if (down && !typing && ((back_down && start_down) || e->gbutton.button == SDL_GAMEPAD_BUTTON_GUIDE)) {
            set_open(!g_open.load());
            return true;
        }
        if (!capturing()) return false;
        static bool clicked;  // (the right stick pressed: the pointer's click)
        const bool active = ui_pad_pointer_active();
        ui_pad_pointer_event(e);
        if (e->gbutton.button == SDL_GAMEPAD_BUTTON_RIGHT_STICK && (down ? active : clicked)) {
            QEvent q = {};
            q.kind = QEvent::MOUSE_BUTTON; q.button = 0; q.down = clicked = down; push(q);
            return true;
        }
        ImGuiKey k = ui_pad_key(e->gbutton.which, e->gbutton.button, down);  // (confirm / back: pad_nav.h)
        if (k != ImGuiKey_None) { QEvent q = {}; q.kind = QEvent::KEY; q.key = k; q.down = down; push(q); }
        return true;
    }
    case SDL_EVENT_GAMEPAD_AXIS_MOTION: {
        if (!capturing()) return false;
        if (ui_pad_pointer_event(e)) return true;
        float v = e->gaxis.value / 32767.0f;
        QEvent q = {};
        q.kind = QEvent::ANALOG;
        switch (e->gaxis.axis) {
        case SDL_GAMEPAD_AXIS_LEFTX:
            q.key = ImGuiKey_GamepadLStickLeft; q.value = v < -0.3f ? -v : 0; push(q);
            q.key = ImGuiKey_GamepadLStickRight; q.value = v > 0.3f ? v : 0; push(q);
            break;
        case SDL_GAMEPAD_AXIS_LEFTY:
            q.key = ImGuiKey_GamepadLStickUp; q.value = v < -0.3f ? -v : 0; push(q);
            q.key = ImGuiKey_GamepadLStickDown; q.value = v > 0.3f ? v : 0; push(q);
            break;
        case SDL_GAMEPAD_AXIS_LEFT_TRIGGER: q.key = ImGuiKey_GamepadL2; q.value = v; push(q); break;
        case SDL_GAMEPAD_AXIS_RIGHT_TRIGGER: q.key = ImGuiKey_GamepadR2; q.value = v; push(q); break;
        default: break;
        }
        return true;
    }
    case SDL_EVENT_MOUSE_MOTION:
        if (!capturing() && !dt_open()) return false;  // (DevTools: its panels, and the game below)
        { QEvent q = {}; q.kind = QEvent::MOUSE_POS; q.x = e->motion.x * g_pixel_density; q.y = e->motion.y * g_pixel_density; push(q); }
        return capturing();  // (DevTools only: the game gets it too)
    case SDL_EVENT_MOUSE_BUTTON_DOWN: case SDL_EVENT_MOUSE_BUTTON_UP:
        if (!capturing() && !dt_open()) return false;  // (DevTools: its panels, and the game below)
        {
            QEvent q = {};
            q.kind = QEvent::MOUSE_BUTTON;
            q.button = e->button.button == SDL_BUTTON_LEFT ? 0 : e->button.button == SDL_BUTTON_RIGHT ? 1 : 2;
            q.down = e->type == SDL_EVENT_MOUSE_BUTTON_DOWN;
            push(q);
        }
        return capturing();
    case SDL_EVENT_MOUSE_WHEEL:
        if (!capturing() && !dt_open()) return false;  // (DevTools: its panels, and the game below)
        { QEvent q = {}; q.kind = QEvent::WHEEL; q.x = e->wheel.x; q.y = e->wheel.y; push(q); }
        return capturing();
    default:
        return false;
    }
}

extern "C" uint32_t g_window_resize_request;  // (test scripts: runtime/hle/input.c "resize")
bool g_in_launcher;  // (launcher.mm: its loop is running, the pointer is its own)
void menu_apply_window_requests(void *win) {
    SDL_Window *w = (SDL_Window *)win;
    g_pixel_density = SDL_GetWindowPixelDensity(w);
    if (!g_in_launcher) ui_pad_pointer_tick(w, capturing());
    static bool text_input;
    bool want_text = capturing();
    // A focus loss (an overlay, a click on another window) stops SDL's text input by itself. Re-arm it when the
    // window has the focus again: the open/closed transition alone left the field unable to take typed text.
    if (want_text && !SDL_TextInputActive(w)) SDL_StartTextInput(w);
    else if (!want_text && text_input) SDL_StopTextInput(w);
    text_input = want_text;
    static bool dt_was, dt_maxed;  // DevTools' IDE layout wants room: maximized while open, as it was after
    if (dt_open() != dt_was) {
        dt_was = dt_open();
        bool full = SDL_GetWindowFlags(w) & (SDL_WINDOW_MAXIMIZED | SDL_WINDOW_FULLSCREEN);
        if (dt_was && !full) { SDL_MaximizeWindow(w); dt_maxed = true; }
        else if (!dt_was && dt_maxed) { SDL_RestoreWindow(w); dt_maxed = false; }
    }
    static bool first = true;
    if (first ? !test_window() : g_want_fullscreen_apply.exchange(false)) {
        const bool full = g_settings.fullscreen && !g_settings.fullscreen_wait;
        if (!first) LOG("[menu] full screen %s\n", full ? "on" : "off");
        SDL_SetWindowFullscreen(w, full);
    }
    first = false;
    if (uint32_t r = __atomic_exchange_n(&g_window_resize_request, 0u, __ATOMIC_RELAXED))
        SDL_SetWindowSize(w, (int)(r >> 16), (int)(r & 0xffff));
}

// ------------------------------------------------------------------ render thread
static bool g_inited;
static ImGuiContext *g_ctx;  // ours: the start screen (back to it after a reboot) has its own context
static ImFont *g_font, *g_font_big;
static ImFont *g_menu_font, *g_menu_font_big;  // the menu window (Baloo 2); everything else keeps g_font
static int g_tab, g_tab_request = -2;  // (-2: no request; -1 is the Prelaunch tab)
static int g_focus_tab = -99;  // put the nav cursor on this tab next frame (-100: the selected one; -99: none)
static int g_focus_frames;

// The start screen's Settings opening: the controller's cursor starts on the first tab the first time in a session,
// later on the tab that's selected
static bool g_page_fresh_seen;  // (focus_check: the menu opened)
static bool g_leave_up;  // (the start screen's Settings: Up on the tab bar, menu_tabs_left_up)
bool menu_tabs_left_up(void) { bool l = g_leave_up; g_leave_up = false; return l; }
static bool g_page_fresh;  // the page shown hasn't been entered yet: the first Down goes to its first enabled row
static bool g_page_focus_next;  // (that page has no option rows: its first control takes the cursor next frame)
static int g_shown_tab = -1000;  // the page drawn last (its id)
void menu_tabs_focus(bool first_tab) {
    g_focus_tab = first_tab ? -1 : -100, g_focus_frames = 0, g_page_fresh = g_page_fresh_seen = true;
}
int g_tab_request_ext = -1;

// ZA Recomp's look, as its start screen: night blue panels, gold for what's selected, teal for headings
static void style_init(void) {
    ImGuiStyle &s = ImGui::GetStyle();
    ImGui::StyleColorsDark();
    s.WindowRounding = 18; s.FrameRounding = 10; s.GrabRounding = 10; s.TabRounding = 10; s.ChildRounding = 14;
    s.PopupRounding = 14;
    s.WindowPadding = ImVec2(28, 24); s.FramePadding = ImVec2(14, 8); s.ItemSpacing = ImVec2(14, 12);
    s.WindowBorderSize = 1; s.PopupBorderSize = 1; s.ScrollbarSize = 16; s.TabBarBorderSize = 1;
    ImVec4 *c = s.Colors;
    ImVec4 gold(0.95f, 0.71f, 0.27f, 1), gold_dim(0.62f, 0.47f, 0.18f, 1), glass(1, 1, 1, 0.07f), glass_hi(1, 1, 1, 0.13f);
    c[ImGuiCol_WindowBg] = ImVec4(0.03f, 0.07f, 0.12f, 0.95f);
    c[ImGuiCol_ChildBg] = ImVec4(0.05f, 0.10f, 0.16f, 0.80f);
    c[ImGuiCol_PopupBg] = ImVec4(0.04f, 0.09f, 0.15f, 0.98f);
    c[ImGuiCol_Border] = ImVec4(1, 1, 1, 0.10f);
    c[ImGuiCol_Text] = ImVec4(0.93f, 0.95f, 0.96f, 1);
    c[ImGuiCol_TextDisabled] = ImVec4(0.62f, 0.70f, 0.76f, 1);
    c[ImGuiCol_FrameBg] = glass;
    c[ImGuiCol_FrameBgHovered] = glass_hi;
    c[ImGuiCol_FrameBgActive] = ImVec4(0.95f, 0.71f, 0.27f, 0.25f);
    c[ImGuiCol_Button] = glass;
    c[ImGuiCol_ButtonHovered] = ImVec4(0.95f, 0.71f, 0.27f, 0.30f);
    c[ImGuiCol_ButtonActive] = ImVec4(0.95f, 0.71f, 0.27f, 0.50f);
    c[ImGuiCol_Header] = glass_hi;
    c[ImGuiCol_HeaderHovered] = ImVec4(0.95f, 0.71f, 0.27f, 0.22f);
    c[ImGuiCol_HeaderActive] = ImVec4(0.95f, 0.71f, 0.27f, 0.38f);
    c[ImGuiCol_Tab] = ImVec4(1, 1, 1, 0.04f);
    c[ImGuiCol_TabHovered] = ImVec4(1, 1, 1, 0.12f);
    c[ImGuiCol_TabSelected] = ImVec4(0.95f, 0.71f, 0.27f, 0.20f);
    c[ImGuiCol_TabSelectedOverline] = gold;
    c[ImGuiCol_TabDimmed] = c[ImGuiCol_Tab];
    c[ImGuiCol_TabDimmedSelected] = c[ImGuiCol_TabSelected];
    c[ImGuiCol_CheckMark] = gold;
    c[ImGuiCol_SliderGrab] = gold_dim;
    c[ImGuiCol_SliderGrabActive] = gold;
    c[ImGuiCol_NavCursor] = gold;
    c[ImGuiCol_Separator] = ImVec4(1, 1, 1, 0.10f);
    c[ImGuiCol_TableHeaderBg] = ImVec4(1, 1, 1, 0.06f);
    c[ImGuiCol_TableRowBgAlt] = ImVec4(1, 1, 1, 0.03f);
    c[ImGuiCol_ScrollbarBg] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_ScrollbarGrab] = ImVec4(1, 1, 1, 0.14f);
    c[ImGuiCol_TitleBg] = c[ImGuiCol_TitleBgActive] = c[ImGuiCol_WindowBg];
}


// The menu's fonts; Chinese (runtime/ui_lang.h): the characters its lines use, from the system's CJK font, merged into
// each (big sizes drawn at most ~64 px high and scaled). Built again when the language changes (on the start screen,
// back there after a reboot: menu_frame).
static bool g_fonts_zh;
static void menu_fonts(void) {
    ImGuiIO &io = ImGui::GetIO();
    g_font = g_font_big = g_menu_font = g_menu_font_big = NULL;
    g_fonts_zh = ui_zh_ready();
    int cjk_face = 0;
    const char *cjk_file = g_fonts_zh ? ui_zh_font(&cjk_face) : NULL;
    auto cjk = [&](float px) {
        if (!cjk_file) return;
        ImFontConfig c;
        c.MergeMode = true;
        c.FontNo = cjk_face;
        c.OversampleH = c.OversampleV = 1;
        c.RasterizerDensity = px > 64 ? 64 / px : 1;
        io.Fonts->AddFontFromFileTTF(cjk_file, px, &c, (const ImWchar *)ui_zh_glyph_ranges());
    };
    if (g_fonts_zh) io.Fonts->Flags |= ImFontAtlasFlags_NoPowerOfTwoHeight;
    ImFontConfig cfg;
    cfg.OversampleH = 2;
    char dejavu[1024];  // none of the system's: the bundled DejaVu Sans (third_party/fonts/DejaVu, in every release)
    const char *bundled = rt_resource("DejaVuSans.ttf", "third_party/fonts/DejaVu/DejaVuSans.ttf", dejavu, sizeof dejavu) ? dejavu : NULL;
    const char *paths[] = {"/System/Library/Fonts/Avenir Next.ttc", "/System/Library/Fonts/Helvetica.ttc",
                           "C:/Windows/Fonts/segoeui.ttf", "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
                           "/usr/share/fonts/TTF/DejaVuSans.ttf", "/usr/share/fonts/dejavu-sans-fonts/DejaVuSans.ttf", bundled};
    for (const char *p : paths) {
        if (!p) continue;
        std::string at = plat_font(p);
        p = at.c_str();
        if (FILE *f = fopen(p, "rb")) fclose(f);  // a missing file is an assertion in ImGui, not a NULL return
        else continue;
        if (!g_font) g_font = io.Fonts->AddFontFromFileTTF(p, 34, &cfg), cjk(34);
        if (g_font && !g_font_big) {
            ImFontConfig b = cfg;
            b.FontNo = 0;
            g_font_big = io.Fonts->AddFontFromFileTTF(p, 56, &b);
            if (g_font_big) cjk(56);
#ifdef _WIN32
            if (g_font_big) {
                if (FILE *f = fopen(plat_font("C:/Windows/Fonts/meiryo.ttc"), "rb")) {
                    fclose(f);
                    ImFontConfig jp;
                    jp.MergeMode = true;
                    jp.OversampleH = jp.OversampleV = 1;
                    io.Fonts->AddFontFromFileTTF(plat_font("C:/Windows/Fonts/meiryo.ttc"), 56,
                                                 &jp, io.Fonts->GetGlyphRangesJapanese());
                }
            }
#endif
        }
    }
    // the menu window itself: Baloo 2 SemiBold, as on the start screen (shipped, OFL), at its Settings window's sizes; the
    // FPS counter, overlays and on-screen keyboard keep the fonts above
    char baloo[1024];
    if (const char *f = getenv("LARECOMP_MENU_FONT")) strlcpy(baloo, f, sizeof baloo);  // (test) another weight / face
    if (getenv("LARECOMP_MENU_FONT") || rt_resource("Baloo2-SemiBold.ttf", "third_party/fonts/Baloo2/Baloo2-SemiBold.ttf", baloo, sizeof baloo)) {
        g_menu_font = io.Fonts->AddFontFromFileTTF(baloo, 39, &cfg);
        cjk(39);
        g_menu_font_big = io.Fonts->AddFontFromFileTTF(baloo, 72, &cfg);
        cjk(72);
    }
    if (!g_font) g_font = io.Fonts->AddFontDefault();
    if (!g_font_big) g_font_big = g_font;
    if (!g_menu_font || !g_menu_font_big) g_menu_font = g_font, g_menu_font_big = g_font_big;
}

#ifdef __APPLE__
static void init(id<MTLDevice> dev) {
#else
static void init(void) {
#endif
    IMGUI_CHECKVERSION();
    g_ctx = ImGui::CreateContext();
    ImGui::SetCurrentContext(g_ctx);
    ImGuiIO &io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
    io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
    io.IniFilename = NULL;
    menu_fonts();
    style_init();
#ifdef __APPLE__
    ImGui_ImplMetal_Init(dev);
#else
    vk_imgui_backend_init();
#endif
    g_inited = true;
}

static void drain_events(ImGuiIO &io) {
    pthread_mutex_lock(&q_lock);
    std::vector<QEvent> ev;
    ev.swap(q_events);
    pthread_mutex_unlock(&q_lock);
    for (const QEvent &q : ev) {
        switch (q.kind) {
        case QEvent::KEY: io.AddKeyEvent(q.key, q.down); break;
        case QEvent::ANALOG: io.AddKeyAnalogEvent(q.key, q.value > 0.1f, q.value); break;
        case QEvent::MOUSE_POS: io.AddMousePosEvent(q.x, q.y); break;
        case QEvent::MOUSE_BUTTON: io.AddMouseButtonEvent(q.button, q.down); break;
        case QEvent::WHEEL: io.AddMouseWheelEvent(q.x, q.y); break;
        case QEvent::TEXT: io.AddInputCharactersUTF8(q.text); break;
        case QEvent::RELEASE:
            io.ClearEventsQueue(); io.ClearInputKeys();
            for (int b = 0; b < 3; b++) io.AddMouseButtonEvent(b, false);  // (closed with one held: its release never came)
            break;
        }
    }
}

#ifndef __APPLE__
extern "C" int vk_tex_hd_count(void);  // (vulkan/textures.c)
#endif

static bool menu_la_tabs = true;  // tabs_body: Link's Awakening's tabs and rows are shown (false: ZA Recomp's own set)
extern "C" bool menu_la_rows(void) { return menu_la_tabs; }  // (runtime/ui/controls_ui.mm)
extern "C" void renderer_get_scale(float *sx, float *sy);
extern "C" int input_pad_family(void);  // runtime/hle/input.c
extern "C" double output_scale_dynamic_factor(void);
extern "C" double output_scale_dynamic_share(void);
extern "C" double output_scale_dynamic_target_fps(void);
extern "C" bool za_uncapped(void);  // (hle/framepace.c)
extern "C" uint64_t za_frame_period(void);
extern "C" volatile uint32_t g_display_any_mhz __attribute__((weak));  // (vulkan/device.c)
extern "C" bool output_scale_handheld(void);
extern "C" void output_scale_size(double *w, double *h);
extern "C" double output_scale_lowest(double lines, bool up, int pct);
#ifndef __APPLE__
extern "C" bool vk_taa_upscaling(void);
extern "C" double vk_dlaa_least_share(void);
#endif

#ifndef __APPLE__
// The model of DLSS (upscaling) and DLAA, by NVIDIA's names; applies at once (dlaa.c makes the feature again)
static void dlss_model_choice(void) {
    static const int presets[] = {0, 6, 11, 13, 12};
    int m = 0;
    for (int i = 0; i < 5; i++) if (g_settings.dlss_model == presets[i]) m = i;
    const char *ms[] = {TR("Auto (chosen by DLSS)", "Auto (escolhido pelo DLSS)"), "F (DLSS 3)", "K (DLSS 4)", "M (DLSS 4.5)", "L (DLSS 4.5)"};
    if (opt_choice(TR("DLSS model", "Modelo do DLSS"), &m, ms, 5, 0,
                   TR("Which of NVIDIA's AI models DLSS and DLAA use. F is the oldest and lightest, M and L are the "
                      "newest and heaviest, above all on RTX 20 and 30 cards. Auto lets DLSS choose, currently K for "
                      "Quality, Balanced and DLAA, M for Performance and L for Ultra Performance.\n"
                      "CPU: none. GPU: medium with F, high with K, M and L.",
                      "Qual dos modelos de IA da NVIDIA o DLSS e o DLAA usam. F é o mais antigo e leve, M e L são os "
                      "mais novos e pesados, principalmente nas placas RTX 20 e 30. Auto deixa o DLSS escolher, hoje "
                      "K para Qualidade, Equilibrado e DLAA, M para Desempenho e L para Ultra desempenho.\n"
                      "CPU: nenhum. GPU: médio com F, alto com K, M e L.")))
        g_settings.dlss_model = presets[m];
}
#endif

#ifdef _WIN32
// ---- options that can't run: the DLL, its folder and what is wrong with it, under the option (opt_note) and in the log
enum { DLL_DLSS, DLL_DLSSG, DLL_FFX_LOADER, DLL_FFX_UPSCALER, DLL_DZN, DLL_DXIL, DLL_D3D12CORE, DLL_XESS, DLL_N };
static const char *const dll_files[DLL_N][2] = {  // (subfolder of the program's folder, name)
    {"", "nvngx_dlss.dll"}, {"", "nvngx_dlssg.dll"}, {"", "amd_fidelityfx_loader_vk.dll"}, {"", "amd_fidelityfx_upscaler_vk.dll"},
    {"dx12", "vulkan_dzn.dll"}, {"dx12", "dxil.dll"}, {"D3D12", "D3D12Core.dll"}, {"", "libxess.dll"}};

// dll_check's answer, asked again when F1 opens or one of these options changes (not every frame)
static unsigned dll_error(int i) {
    static unsigned err[DLL_N];
    static int at[5] = {-1, -1, -1, -1, -1};
    const int now[5] = {g_menu_opens.load(), g_settings.upscaler, g_settings.taa, g_settings.dx12, g_settings.fg_engine};
    if (memcmp(at, now, sizeof at)) {
        memcpy(at, now, sizeof at);
        for (int k = 0; k < DLL_N; k++) {
            char rel[96];
            snprintf(rel, sizeof rel, "%s%s%s", dll_files[k][0], dll_files[k][0][0] ? "\\" : "", dll_files[k][1]);
            err[k] = dll_check(rel);
        }
    }
    return err[i];
}

static void problem_note(const char *text) {
    static std::vector<std::string> logged;  // (once each: this runs every frame)
    if (std::find(logged.begin(), logged.end(), text) == logged.end()) logged.push_back(text), LOG("[menu] %s\n", text);
    opt_note(text);
}

// "<what isn't running> <file> is missing from / can't be loaded in <folder> (error). <where it comes from>"
static void file_note(const char *what, int i, unsigned err) {
    const char *sub = dll_files[i][0], *name = dll_files[i][1];
    char dir[1200], text[1800];
    if (strlen(dll_folder()) <= 80) snprintf(dir, sizeof dir, "%s%s%s", dll_folder(), sub[0] ? "\\" : "", sub);
    else if (sub[0]) snprintf(dir, sizeof dir, TR("the %s folder next to lasrecomp.exe", "a pasta %s ao lado do lasrecomp.exe"), sub);
    else snprintf(dir, sizeof dir, "%s", TR("the folder of lasrecomp.exe", "a pasta do lasrecomp.exe"));
    // (NVIDIA's two and Intel's aren't shipped: README.md; the others are in the release, tools/za/dist.sh)
    const char *from = i == DLL_DLSS || i == DLL_DLSSG ? TR("It is NVIDIA's file and doesn't come with ZA Recomp.",
                                          "É um arquivo da NVIDIA e não vem com o ZA Recomp.")
                     : i == DLL_XESS ? TR("It is Intel's file and doesn't come with ZA Recomp.",
                                          "É um arquivo da Intel e não vem com o ZA Recomp.")
                                     : TR("It comes with ZA Recomp. Unzip the download again.",
                                          "Ele vem com o ZA Recomp. Extraia o download de novo.");
    if (err == DLL_MISSING)
        snprintf(text, sizeof text, TR("%s %s is missing. Put it in %s. %s", "%s Falta o %s. Coloque-o em %s. %s"), what, name,
                 dir, from);
    else
        snprintf(text, sizeof text, TR("%s %s in %s can't be loaded (Windows error %u). Replace it. %s",
                                       "%s O %s em %s não carrega (erro %u do Windows). Substitua-o. %s"), what, name, dir, err, from);
    problem_note(text);
}

// DLSS (the Upscaler) or DLAA (aa: Temporal anti-aliasing) chosen and not running
static void dlss_note(bool aa) {
    unsigned code;
    bool old;
    const int why = vk_dlaa_why(&code, &old);
    const char *what = aa ? TR("DLAA isn't running (the game's own smoothing is used).",
                               "O DLAA não está ativo (a suavização do jogo é usada).")
                          : TR("DLSS isn't running (Bilinear is used).", "O DLSS não está ativo (o Bilinear é usado).");
    char text[600];
    const char *say = NULL;
    if (why == DLAA_WHY_DX12 || (!vk_dlaa_wanted() && g_settings.dx12))
        // (DirectX 12: Dozen's device isn't NVIDIA's Vulkan one, NGX can't start on it - #169)
        say = TR("It needs Graphics API set to Vulkan.", "Ele precisa da API gráfica em Vulkan.");
    else if (why == DLAA_WHY_CARD || why == DLAA_WHY_NO_DRIVER)
        say = TR("It needs an NVIDIA RTX card and NVIDIA's driver.",
                 "Ele precisa de uma placa NVIDIA RTX e do driver da NVIDIA.");
    else if (dll_error(DLL_DLSS)) {
        file_note(what, DLL_DLSS, dll_error(DLL_DLSS));
        return;
    } else if (why == DLAA_WHY_DRIVER_DLL) {
        snprintf(text, sizeof text, TR("%s The driver's _nvngx.dll can't be loaded (Windows error %u). Reinstall NVIDIA's driver.",
                                       "%s O _nvngx.dll do driver não carrega (erro %u do Windows). Reinstale o driver da NVIDIA."),
                 what, code);
        problem_note(text);
        return;
    } else if (!vk_dlaa_wanted() || why == DLAA_WHY_MODEL)  // (not there at the start)
        say = TR("nvngx_dlss.dll is there now. Restart the game to use it.",
                 "O nvngx_dlss.dll já está lá. Reinicie o jogo para usá-lo.");
    else if (old)
        say = TR("NVIDIA's driver is too old. Update it.", "O driver da NVIDIA é antigo demais. Atualize-o.");
    else if (code) {
        snprintf(text, sizeof text, TR("%s NVIDIA's DLSS didn't start (error %08x). Update the driver.",
                                       "%s O DLSS da NVIDIA não iniciou (erro %08x). Atualize o driver."), what, code);
        problem_note(text);
        return;
    } else
        say = TR("The card or driver doesn't offer DLSS, or nvngx_dlss.dll is not the right file.",
                 "A placa ou o driver não oferece DLSS, ou o nvngx_dlss.dll não é o arquivo certo.");
    snprintf(text, sizeof text, "%s %s", what, say);
    problem_note(text);
}

// Frame generation: DLSS chosen and not what makes the frames. With Auto (chosen false) only where somebody has put the
// file there and it doesn't work
static void dlssg_note(bool chosen) {
    unsigned code;
    bool old;
    const int why = vk_dlssg_why(&code, &old);
    const char *what = TR("DLSS isn't making the frames (the built-in engine does).",
                          "O DLSS não está gerando os quadros (o motor embutido gera).");
    char text[700];
    const char *say = NULL;
    const unsigned file = dll_error(DLL_DLSSG);
    if (!chosen && file == DLL_MISSING) return;
    if (vk_dlssg_stopped())
        say = TR("It stopped after errors. Restart the game to start it again.", "Ele parou após erros. Reinicie o jogo para iniciá-lo de novo.");
    else if (why == DLAA_WHY_CARD || why == DLAA_WHY_NO_DRIVER)
        say = TR("It needs an NVIDIA RTX 40 card or newer and NVIDIA's driver.",
                 "Ele precisa de uma placa NVIDIA RTX 40 ou mais nova e do driver da NVIDIA.");
    else if (file) {
        file_note(what, DLL_DLSSG, file);
        return;
    } else if (why == DLAA_WHY_DRIVER_DLL) {
        snprintf(text, sizeof text, TR("%s The driver's _nvngx.dll can't be loaded (Windows error %u). Reinstall NVIDIA's driver.",
                                       "%s O _nvngx.dll do driver não carrega (erro %u do Windows). Reinstale o driver da NVIDIA."),
                 what, code);
        problem_note(text);
        return;
    } else if (!vk_dlssg_wanted())  // (not there at the start)
        say = TR("nvngx_dlssg.dll is there now. Restart the game to use it.",
                 "O nvngx_dlssg.dll já está lá. Reinicie o jogo para usá-lo.");
    else if (old)
        say = TR("NVIDIA's driver is too old. Update it.", "O driver da NVIDIA é antigo demais. Atualize-o.");
    else {
        snprintf(text, sizeof text,
                 why == DLSSG_WHY_CARD_OLD
                     ? TR("%s NVIDIA's driver doesn't offer it here (error %08x). It needs an RTX 40 card or newer, and "
                          "\"Hardware-accelerated GPU scheduling\" on in Windows' graphics settings.",
                          "%s O driver da NVIDIA não o oferece aqui (erro %08x). Ele precisa de uma placa RTX 40 ou mais nova e do "
                          "\"Agendamento de GPU acelerado por hardware\" ligado nas configurações de elementos gráficos do Windows.")
                     : TR("%s NVIDIA's DLSS didn't start (error %08x). Update the driver.",
                          "%s O DLSS da NVIDIA não iniciou (erro %08x). Atualize o driver."), what, code);
        problem_note(text);
        return;
    }
    snprintf(text, sizeof text, "%s %s", what, say);
    problem_note(text);
}

// AMD FSR 3.1 chosen: a note when FSR 2 runs in its place
static void fsr3_note(void) {
    unsigned err;
    bool stopped;
    const int state = vk_fsr3_state(&err, &stopped);
    const char *what = TR("FSR 3.1 isn't running (FSR 2 is used).", "O FSR 3.1 não está ativo (o FSR 2 é usado).");
    char text[600];
    if (stopped)
        snprintf(text, sizeof text, "%s %s", what, TR("It stopped after errors. Change its settings to start it again.",
                                                      "Parou após erros. Mude as configurações dele para iniciar de "
                                                      "novo."));
    else if (state > 0 && !err)
        return;
    else if (state > 0)
        snprintf(text, sizeof text, TR("%s This card or driver didn't start it (error %u).",
                                       "%s Esta placa ou driver não o iniciou (erro %u)."), what, err);
    else {
        for (int i = DLL_FFX_LOADER; i <= DLL_FFX_UPSCALER; i++)
            if (dll_error(i)) {
                file_note(what, i, dll_error(i));
                return;
            }
        if (state < 0 && err) file_note(what, DLL_FFX_LOADER, err);
        return;
    }
    problem_note(text);
}

// Intel XeSS chosen: a note while it gets ready, or why FSR runs in its place. (On the start screen it isn't started yet:
// only its files can be told there)
static void xess_note(void) {
    int code;
    const int state = vk_xess_state(), why = vk_xess_why(&code);
    if (state == XESS_READY) return;
    if (state == XESS_BUILDING) {
        opt_note(TR("XeSS is getting ready.", "O XeSS está se preparando."));
        return;
    }
    const char *what = TR("XeSS isn't running (FSR is used).", "O XeSS não está ativo (o FSR é usado).");
    const char *say = NULL;
    char text[900];
    if (why == XESS_WHY_NEVER)
        say = TR("LARECOMP_XESS=0 turns it off.", "LARECOMP_XESS=0 o desliga.");
    else if (why == XESS_WHY_DX12 || (why == XESS_WHY_NONE && g_settings.dx12))
        say = TR("It needs Graphics API set to Vulkan.", "Ele precisa da API gráfica em Vulkan.");
    else if (dll_error(DLL_XESS)) {
        file_note(what, DLL_XESS, dll_error(DLL_XESS));
        return;
    } else if ((why == XESS_WHY_D3D12 || why == XESS_WHY_NONE) && dll_error(DLL_D3D12CORE)) {
        file_note(what, DLL_D3D12CORE, dll_error(DLL_D3D12CORE));
        return;
    } else if (why == XESS_WHY_NONE || why == XESS_WHY_FILE)  // (not started yet; there by now: looked at again in a moment)
        return;
    else if (why == XESS_WHY_LOAD) {
        file_note(what, DLL_XESS, (unsigned)code);
        return;
    } else if (why == XESS_WHY_RUNTIME)
        say = TR("libxess.dll needs Microsoft's Visual C++ Redistributable (x64), version 14.40 or newer. Install the latest one.",
                 "O libxess.dll precisa do Visual C++ Redistributable (x64) da Microsoft, versão 14.40 ou mais nova. Instale o mais recente.");
    else if (why == XESS_WHY_OLD)
        say = TR("libxess.dll is too old or not the right file. Replace it with the one from Intel's XeSS SDK.",
                 "O libxess.dll é antigo demais ou não é o arquivo certo. Substitua-o pelo do XeSS SDK da Intel.");
    else if (why == XESS_WHY_UNSIGNED)
        say = TR("libxess.dll isn't signed by Intel, so it isn't loaded. Use the one from Intel's XeSS SDK (bin/libxess.dll).",
                 "O libxess.dll não tem a assinatura da Intel, então não é carregado. Use o do XeSS SDK da Intel (bin/libxess.dll).");
    else if (why == XESS_WHY_RESTART)
        say = TR("It needs a game restart.", "Precisa reiniciar o jogo.");
    else if (why == XESS_WHY_UNKNOWN)
        say = TR("This libxess.dll asks for something this version of ZA Recomp doesn't know. Try a newer ZA Recomp or an older libxess.dll.",
                 "Este libxess.dll pede algo que esta versão do ZA Recomp não conhece. Tente um ZA Recomp mais novo ou um libxess.dll mais antigo.");
    else if (why == XESS_WHY_STOPPED)
        say = TR("It stopped after errors. Change its settings to start it again.",
                 "Parou após erros. Mude as configurações dele para iniciar de novo.");
    else if (why == XESS_WHY_CARD)
        say = TR("This card or its driver doesn't have what it needs. A newer driver may help.",
                 "Esta placa ou o driver dela não tem o que ele precisa. Um driver mais novo pode ajudar.");
    else {
        snprintf(text, sizeof text,
                 why == XESS_WHY_D3D12
                     ? TR("%s D3D12\\D3D12Core.dll doesn't work here (error %08x). It comes with ZA Recomp. Unzip the download again.",
                          "%s O D3D12\\D3D12Core.dll não funciona aqui (erro %08x). Ele vem com o ZA Recomp. Extraia o download de novo.")
                     : TR("%s This card or driver didn't start it (error %d).", "%s Esta placa ou driver não o iniciou (erro %d)."),
                 what, code);
        problem_note(text);
        return;
    }
    snprintf(text, sizeof text, "%s %s", what, say);
    problem_note(text);
}

// Graphics API = DirectX 12: its files (vulkan/device.c ui_window_init takes them at the start)
static void dx12_note(void) {
    const int state = vk_dx12_state();
    const char *off = TR("DirectX 12 isn't running (Vulkan is used).", "O DirectX 12 não está ativo (o Vulkan é usado).");
    for (int i = DLL_DZN; i <= DLL_D3D12CORE; i++)
        if (dll_error(i)) {
            file_note(state != 1 && i == DLL_DZN ? off : TR("DirectX 12 may not work.", "O DirectX 12 pode não funcionar."), i,
                      dll_error(i));
            return;
        }
    if (state == 1) return;
    char icd[1100], text[1800];
    if (!rt_resource("dx12/dzn_icd.x86_64.json", NULL, icd, sizeof icd))
        snprintf(text, sizeof text, TR("%s dx12\\dzn_icd.x86_64.json is missing from %s. It comes with ZA Recomp. Unzip "
                                       "the download again.",
                                       "%s Falta o dx12\\dzn_icd.x86_64.json em %s. Ele vem com o ZA Recomp. Extraia "
                                       "o download de novo."), off, dll_folder());
    else
        snprintf(text, sizeof text, "%s %s", off,
                 state < 0 ? TR("Its files are there now. Restart the game to use it.",
                                "Os arquivos já estão lá. Reinicie o jogo para usá-lo.")
                           : TR("It needs a game restart.", "Precisa reiniciar o jogo."));
    problem_note(text);
}
#elif defined(__linux__)
static void problem_note(const char *text) {
    static std::vector<std::string> logged;  // (once each: this runs every frame)
    if (std::find(logged.begin(), logged.end(), text) == logged.end()) logged.push_back(text), LOG("[menu] %s\n", text);
    opt_note(text);
}

// Whether NVIDIA's library is there (looked for every two seconds, not every frame); fg: frame generation's
static bool so_there(bool fg) {
    static Uint64 next[2];
    static bool there[2];
    if (SDL_GetTicks() >= next[fg]) next[fg] = SDL_GetTicks() + 2000, there[fg] = vk_dlaa_file_there(fg ? DLSSG_SO : DLSS_SO);
    return there[fg];
}
static void so_missing(char *say, size_t n, const char *name) {
    const char *dir = rt_data_root(), *home = getenv("HOME");
    const size_t h = home ? strlen(home) : 0;
    const bool in = h > 1 && !strncmp(dir, home, h) && dir[h] == '/';
    const bool fits = strlen(dir) - (in ? h : 0) <= 80;
    snprintf(say, n, TR("%s.<version> is missing. Put it in %s%s. It is NVIDIA's file (from its DLSS page on GitHub) and doesn't "
                        "come with ZA Recomp.",
                        "Falta o %s.<versão>. Coloque-o em %s%s. É um arquivo da NVIDIA (da página do DLSS no GitHub) e não vem "
                        "com o ZA Recomp."),
             name, fits && in ? "~" : "", !fits ? TR("ZA Recomp's data folder", "a pasta de dados do ZA Recomp") : in ? dir + h : dir);
}

// DLSS (the Upscaler) or DLAA (aa) chosen and not running: what is missing, and where it goes (docs/linux.md)
static void dlss_note(bool aa) {
    unsigned code;
    bool old;
    const int why = vk_dlaa_why(&code, &old);
    const char *what = aa ? TR("DLAA isn't running (the game's own smoothing is used).",
                               "O DLAA não está ativo (a suavização do jogo é usada).")
                          : TR("DLSS isn't running (Bilinear is used).", "O DLSS não está ativo (o Bilinear é usado).");
    char say[1200];
    if (why == DLAA_WHY_CARD || why == DLAA_WHY_NO_DRIVER)
        snprintf(say, sizeof say, "%s", TR("It needs an NVIDIA RTX card and NVIDIA's own driver.",
                                           "Ele precisa de uma placa NVIDIA RTX e do driver da própria NVIDIA."));
    else if (!so_there(false))
        so_missing(say, sizeof say, DLSS_SO);
    else if (!vk_dlaa_wanted() || why == DLAA_WHY_MODEL)  // (not there at the start)
        snprintf(say, sizeof say, "%s", TR("NVIDIA's file is there now. Restart the game to use it.",
                                           "O arquivo da NVIDIA já está lá. Reinicie o jogo para usá-lo."));
    else if (old)
        snprintf(say, sizeof say, "%s", TR("NVIDIA's driver is too old. Update it.", "O driver da NVIDIA é antigo demais. Atualize-o."));
    else if (code)
        snprintf(say, sizeof say, TR("NVIDIA's DLSS didn't start (error %08x). Update the driver.",
                                     "O DLSS da NVIDIA não iniciou (erro %08x). Atualize o driver."), code);
    else
        snprintf(say, sizeof say, "%s", TR("The card or driver doesn't offer DLSS, or libnvidia-ngx-dlss.so is not the right file.",
                                           "A placa ou o driver não oferece DLSS, ou o libnvidia-ngx-dlss.so não é o arquivo certo."));
    problem_note((std::string(what) + " " + say).c_str());
}

// Frame generation: DLSS chosen and not what makes the frames. With Auto (chosen false) only where somebody has put the
// file there and it doesn't work
static void dlssg_note(bool chosen) {
    if (!chosen && !so_there(true)) return;
    unsigned code;
    bool old;
    const int why = vk_dlssg_why(&code, &old);
    char say[1200];
    if (vk_dlssg_stopped())
        snprintf(say, sizeof say, "%s", TR("It stopped after errors. Restart the game to start it again.", "Ele parou após erros. Reinicie o jogo para iniciá-lo de novo."));
    else if (why == DLAA_WHY_CARD || why == DLAA_WHY_NO_DRIVER)
        snprintf(say, sizeof say, "%s", TR("It needs an NVIDIA RTX 40 card or newer and NVIDIA's own driver.",
                                           "Ele precisa de uma placa NVIDIA RTX 40 ou mais nova e do driver da própria NVIDIA."));
    else if (!so_there(true))
        so_missing(say, sizeof say, DLSSG_SO);
    else if (!vk_dlssg_wanted())  // (not there at the start)
        snprintf(say, sizeof say, "%s", TR("NVIDIA's file is there now. Restart the game to use it.",
                                           "O arquivo da NVIDIA já está lá. Reinicie o jogo para usá-lo."));
    else if (old)
        snprintf(say, sizeof say, "%s", TR("NVIDIA's driver is too old. Update it.", "O driver da NVIDIA é antigo demais. Atualize-o."));
    else
        snprintf(say, sizeof say, why == DLSSG_WHY_CARD_OLD
                     ? TR("NVIDIA's driver doesn't offer it here (error %08x). It needs an RTX 40 card or newer.",
                          "O driver da NVIDIA não o oferece aqui (erro %08x). Ele precisa de uma placa RTX 40 ou mais nova.")
                     : TR("NVIDIA's DLSS didn't start (error %08x). Update the driver.",
                          "O DLSS da NVIDIA não iniciou (erro %08x). Atualize o driver."), code);
    problem_note((std::string(TR("DLSS isn't making the frames (the built-in engine does).",
                                 "O DLSS não está gerando os quadros (o motor embutido gera).")) + " " + say).c_str());
}
#endif

#ifndef __APPLE__
// DLSS and DLAA run on NVIDIA's cards only (0: no device yet, on the start screen: they may do)
static bool nvidia_offered() { return !g_gpu_vendor || g_gpu_vendor == 0x10de; }
#endif

static void row_gpu(bool in_game, bool la) {
    (void)in_game, (void)la;
#ifndef __APPLE__
    {   // the GPU to run on (vulkan/device.c pick_device), saved by name; only with more than one to choose from
        const char *gpus[9] = {"Auto"};
        int n = 1 + vk_gpu_names(gpus + 1, 8), g = 0;
        for (int i = 1; i < n && !g; i++) if (!strcmp(gpus[i], g_settings.gpu_name)) g = i;  // (the first: as pick_device)
        if (n > 2 && opt_choice(TR("Graphics card", "Placa de vídeo"), &g, gpus, n, 0,
                                TR("Which graphics card (GPU) the game runs on. Auto picks a dedicated card over the "
                                   "one built into the CPU. Change it if the game crashes or uses the wrong card, for "
                                   "example on a laptop with two. Needs a game restart.",
                                   "Em qual placa de vídeo (GPU) o jogo roda. Auto escolhe uma placa dedicada em vez "
                                   "da integrada à CPU. Mude se o jogo travar ou usar a placa errada, por exemplo "
                                   "num notebook com duas. Precisa reiniciar o jogo.")))
        {
            snprintf(g_settings.gpu_name, sizeof g_settings.gpu_name, "%s", g ? gpus[g] : "");
            g_settings.video_rec = VREC_ASK;  // (the next start offers the video settings recommended for that GPU)
        }
    }
#endif
#ifdef _WIN32
    {   // Graphics API (vulkan/device.c ui_window_init): DirectX 12 through the shipped Dozen
        const char *apis[2] = {"Vulkan", "DirectX 12"};
        int a = g_settings.dx12 ? 1 : 0;
        if (opt_choice(TR("Graphics API", "API gráfica"), &a, apis, 2, 0,
                       TR("Which driver of your graphics card draws the game. Vulkan is the normal choice. Try DirectX "
                          "12 if the game crashes on Vulkan, as it does on some AMD cards. On NVIDIA and Intel cards, "
                          "or if DirectX 12 can't start, the game goes back to Vulkan by itself. Needs a game restart.",
                          "Qual driver da placa de vídeo desenha o jogo. Vulkan é a escolha normal. Experimente "
                          "DirectX 12 se o jogo travar no Vulkan, como acontece em algumas placas AMD. Em placas "
                          "NVIDIA e Intel, ou se o DirectX 12 não iniciar, o jogo volta sozinho para o Vulkan. Precisa "
                          "reiniciar o jogo.")))
            g_settings.dx12 = a == 1;
        if (g_settings.dx12) dx12_note();
    }
#endif
}

static void row_vsync(bool in_game, bool la) {
    (void)in_game, (void)la;
#ifndef __APPLE__
    {   // V-Sync (runtime/nvn/vulkan/device.c present_mode): a new swapchain at once. Only what the card offers is listed
        static const int order[] = {VSYNC_OFF, VSYNC_ON, VSYNC_FAST};
        const char *const names[] = {TR("Off", "Desligado"), TR("On", "Ligado"), TR("Fast", "Rápido")};
        const unsigned offered = vk_present_modes(in_game);
        int runs = vk_present_runs(in_game);
        // (Fast made to run as On by frame generation is still the player's Fast: only the help says so)
        const bool as_on = runs == PM_FIFO && offered >> PM_MAILBOX & 1 && vk_fast_waits();
        if (as_on) runs = PM_MAILBOX;
        const char *list[3], *running = "";
        int of[3], n = 0, cur = 0, def = 0;
        for (int i = 0; i < 3; i++) {
            const int mode = present_want(order[i]);
            if (!(offered >> mode & 1)) continue;
            if (mode == runs) cur = n, running = names[i];
            if (mode == present_pick(offered, PM_MAILBOX)) def = n;
            of[n] = order[i], list[n++] = order[i] == VSYNC_FAST ? TR("Fast (default)", "Rápido (padrão)") : names[i];
        }
        static char help[1200];
        snprintf(help, sizeof help, "%s%s",
                 !as_on ? "" : TR("Runs as On right now: this display's refresh rate is fixed, and frame generation is on.\n\n",
                                  "Agora funciona como Ligado: a taxa de atualização desta tela é fixa, e a geração de quadros "
                                  "está ligada.\n\n"),
                 TR("Whether finished frames wait for your display. On shows every frame in turn. Fast shows the "
                    "newest frame at each refresh and keeps the game at full speed while Windows is busy, for "
                    "example with screen recording. Off shows each frame at once, for the least delay, but the "
                    "picture can tear. Try On if the game sometimes stutters for a few seconds while the counter "
                    "still shows 60 FPS.\nWith frame generation, Fast runs as On if the display's refresh rate is fixed. With "
                    "G-SYNC or FreeSync, Fast stays a little under the refresh rate, as it should. So does On, if the "
                    "game can detect them.",
                    "Se os quadros prontos esperam a tela. Ligado mostra todos os quadros, um de cada vez. Rápido "
                    "mostra o quadro mais novo a cada atualização e mantém o jogo na velocidade total enquanto o "
                    "Windows está ocupado, por exemplo gravando a tela. Desligado mostra cada quadro na hora, com "
                    "o menor atraso, mas a imagem pode rasgar. Experimente Ligado se o jogo às vezes engasgar por "
                    "alguns segundos com o contador ainda em 60 FPS.\nCom geração de quadros, Rápido funciona como "
                    "Ligado se a taxa de atualização da tela é fixa. Com G-SYNC ou FreeSync, Rápido fica um pouco abaixo "
                    "da taxa da tela, como deve ser. Ligado também, se o jogo consegue detectá-los."));
        if (opt_choice("V-Sync", &cur, list, n, def, help))
            g_settings.vsync = of[cur];
        else if (runs != present_want(g_settings.vsync)) {
            static char note[200];
            snprintf(note, sizeof note,
                     offered >> present_want(g_settings.vsync) & 1
                         ? TR("%s runs instead of your saved choice for now (details in the log). The choice stays saved.",
                              "%s roda no lugar da sua escolha salva por enquanto (detalhes no log). A escolha continua salva.")
                         : TR("This graphics card doesn't offer your saved choice here, so %s runs. The choice stays saved.",
                              "Esta placa de vídeo não oferece aqui a sua escolha salva, então roda %s. A escolha continua salva."),
                     running);
            opt_note(note);
        }
    }
#endif
}

static void row_aspect(bool in_game, bool la) {
    (void)la;
    {
        static const char *const ratio[] = {"Auto", "16:9", "4:3", "16:10", "21:9"};  // (ASPECT_*)
        // (those the display reports a size for, and the one in use)
        const char *aspects[5];
        int order[5], pick = 0;
        const int n = settings_aspect_rows(order, &pick);
        for (int i = 0; i < n; i++) aspects[i] = ratio[order[i]];
        // (Pokémon Z-A: with its camera hook - runtime/hle/widescreen.c -, else always 16:9)
        if (opt_choice(TR("Aspect ratio", "Proporção"), &pick, aspects, n, 0,
                       TR("The shape of the picture. Auto fills your display or window without black bars: a wider one "
                          "shows more at the sides, a taller one more above and below. The other choices keep their own "
                          "shape and add black bars where it doesn't fit. 16:9 is the original game's shape.",
                          "O formato da imagem. Auto preenche a tela ou janela sem barras pretas: uma mais larga "
                          "mostra mais dos lados, uma mais alta mostra mais em cima e embaixo. As outras opções "
                          "mantêm o próprio formato, com barras pretas onde sobra espaço. 16:9 é o formato do jogo "
                          "original.")))
            settings_aspect_set(order[pick]);
    }
}

static void row_field_of_view(bool in_game, bool la) {
    (void)in_game;
    if (!la) {  // (Pokémon Z-A: its cameras' angle - runtime/hle/widescreen.c)
        ImGui::BeginDisabled(widescreen_no_camera());
        opt_int(TR("Field of view", "Campo de visão"), &g_settings.fov, 60, 110, 2, FOV_GAME, "%d°",
                TR("How wide the camera sees, from side to side on a 16:9 screen. The game uses 66°. Higher shows more "
                   "of the world and makes everything smaller. Close-ups and talks widen along with it.\nCPU: low. "
                   "GPU: low.",
                   "A largura da visão da câmera, de um lado ao outro numa tela 16:9. O jogo usa 66°. Mais alto mostra "
                   "mais do mundo e deixa tudo menor. Closes e conversas abrem junto.\nCPU: baixo. GPU: baixo."));
        ImGui::EndDisabled();
        if (widescreen_no_camera())
            opt_note(TR("Not available with this version of the game.", "Não disponível com esta versão do jogo."));
    }
}

// (right after Aspect ratio: it has no effect while the picture is 16:9)
static void row_hud_position(bool in_game, bool la) {
    (void)in_game;
    if (!la && g_settings.aspect == ASPECT_ORIGINAL) opt_disable_next();
    if (!la) {  // (Pokémon Z-A: its HUD is boxed 16:9 - vulkan/exec.c moves it out)
        // (Auto is one step below 0, and says what it comes to for the picture as it is)
        const int v202 = in_game ? game_is_202() : launcher_game_202();  // (Auto: none before 2.0.2; -1: no game yet)
        settings_hud_game(v202 == 1);
        int hud = g_settings.hud_width == HUD_WIDTH_AUTO ? -10 : g_settings.hud_width;
        const char *hud_auto = v202 < 0 ? "Auto" : v202 && hud_width_for(HUD_WIDTH_AUTO, widescreen_factor()) ? TR("Auto (Screen edges)", "Auto (Bordas da tela)") : TR("Auto (Original)", "Auto (Original)");
        if (opt_int(TR("HUD position", "Posição do HUD"), &hud, -10, 100, 10, -10, "%d%%",
                TR("Where the minimap, your party and the other corners of the HUD sit when the picture isn't 16:9. "
                   "Original leaves them where the game puts them, Screen edges moves them all the way out, and the "
                   "percentages are in between. Auto: Screen edges when the picture is taller than 16:9 on game version "
                   "2.0.2, else Original. Menus always stay in the middle.\n"
                   "CPU: none. GPU: none.",
                   "Onde ficam o minimapa, a equipe e os outros cantos do HUD quando a imagem não é 16:9. Original deixa "
                   "tudo onde o jogo coloca, Bordas da tela leva até a borda, e as porcentagens ficam no meio do caminho. "
                   "Auto: Bordas da tela quando a imagem é mais alta que 16:9 na versão 2.0.2 do jogo, senão Original. Os "
                   "menus ficam sempre no meio.\n"
                   "CPU: nenhum. GPU: nenhum."),
                    hud_auto, TR("Original", "Original"), TR("Screen edges", "Bordas da tela")))
            g_settings.hud_width = hud < 0 ? HUD_WIDTH_AUTO : hud, g_settings.hud_zero_old = false;
    }
}

static void row_fullscreen(bool in_game, bool la) {
    (void)in_game, (void)la;
    bool fs = g_settings.fullscreen;
    if (opt_toggle(TR("Fullscreen (borderless)", "Tela cheia (sem bordas)"), &fs, false,
                   TR("Fills the whole display. You can also press F11, Alt+Enter or, on a Mac, Cmd+Ctrl+F.",
                      "Ocupa a tela toda. Você também pode apertar F11, Alt+Enter ou, no Mac, Cmd+Ctrl+F."))) {
        g_settings.fullscreen = fs;
        menu_fullscreen_apply();
    }
}

static void row_show_fps(bool in_game, bool la) {
    (void)in_game, (void)la;
    const char *names[] = {TR("Off", "Desligado"), "FPS", TR("FPS and bottleneck", "FPS e gargalo")};
    opt_choice(TR("FPS counter", "Contador de FPS"), &g_settings.show_fps, names, SHOW_FPS_MOST + 1, 0,
               TR("Shows the frames per second (FPS) in the top right corner. \"FPS and bottleneck\" also shows what keeps the frame "
                  "rate from being higher: the frame limit, V-Sync, the graphics card, the CPU or the power limit. With dynamic "
                  "resolution, both show how large the game is drawn at the moment.",
                  "Mostra os quadros por segundo (FPS) no canto superior direito. \"FPS e gargalo\" também mostra o que impede uma "
                  "taxa maior: o limite de quadros, o V-Sync, a placa de vídeo, a CPU ou o limite de energia. Com a "
                  "resolução dinâmica, os dois mostram o tamanho em que o jogo é desenhado no momento."));
}

static void rows_frame_rate(bool in_game, bool la, bool old) {  // old: the two rows below it that older versions have
    (void)in_game, (void)la;
    {   // Pokémon Z-A's frame rate (runtime/hle/framepace.c za_fps_target): applies from the next frame. fps60 goes along
        // for the game versions that only have 30 and 60 (1.0.0, 2.0.0), as do the two rows after it, shown in those only.
        // Shown on the start screen too (saved for the next start); in game only with the frame hook (a supported game
        // version).
        extern bool g_za_frame_hook, g_za_any_rate, g_fps60_fell_back;
        if (!in_game || g_za_frame_hook) {  // (g_game_is_la stays 1 until the boot: no help on the start screen)
            int hz = &g_display_any_mhz && g_display_any_mhz > 1000 ? (int)((g_display_any_mhz + 500) / 1000) : 0;
            if (!hz) hz = g_video_rec.hz;  // (the start screen)
            int fps[FRAME_RATE_STEPS];
            const int nfps = frame_rate_steps(hz, fps);
            static char numbers[FRAME_RATE_STEPS][12];
            const char *rates[FRAME_RATE_STEPS];
            for (int i = 0; i < nfps; i++) {
                snprintf(numbers[i], sizeof numbers[i], "%d FPS", fps[i]);
                rates[i] = fps[i] == 30 ? TR("30 FPS (Switch)", "30 FPS (Switch)") : fps[i] == 1000 ? TR("Uncapped", "Sem limite") : numbers[i];
            }
            // (Z-A 1.0.0 and 2.0.0 have 30 and 60 only: also on the start screen, once the chosen game is known to be one)
            bool two = in_game ? !g_za_any_rate : launcher_game_202() == 0 && !launcher_game_la();
            int now = g_settings.fps_target && !two ? g_settings.fps_target : g_settings.fps60 ? 60 : 30, fr = 0;
            while (fr < nfps - 1 && fps[fr + 1] <= now) fr++;  // (another number in larecomp.ini: shown as the one below it)
            static const int fps_two[] = {30, 60};
            const char *rates_two[] = {rates[0], rates[4]};
            if (two) fr = g_settings.fps60;
            if (!old && opt_choice(TR("Frame limit", "Limite de quadros"), &fr, two ? rates_two : rates, two ? 2 : nfps, 0,
                           TR("The most frames per second (FPS) the game may draw. Higher looks smoother and makes the "
                              "CPU and GPU work harder. With fewer FPS the game keeps its normal speed down to 30 and "
                              "slows down below that, as on the Switch. With V-Sync On, it never goes "
                              "above your display's refresh rate. Before game version 2.0.2 there are only 30 and 60.",
                              "O máximo de quadros por segundo (FPS) que o jogo pode desenhar. Mais alto fica mais "
                              "fluido e exige mais da CPU e da GPU. Com menos FPS o jogo mantém a velocidade normal "
                              "até 30 e fica mais lento abaixo disso, como no Switch. Com V-Sync "
                              "Ligado, nunca passa da taxa de atualização da tela. Versões do jogo anteriores à 2.0.2 "
                              "só têm 30 e 60."))) {
                int n = two ? fps_two[fr] : fps[fr];
                g_settings.fps60 = n > 30, g_settings.fps_target = n == 30 || n == 60 ? 0 : n;
            }
            if (!old && two && g_settings.fps60 && g_fps60_fell_back)
                opt_note(TR("Running at 30 FPS: this PC didn't keep 60 FPS.", "Rodando a 30 FPS: este PC não segurou 60 FPS."));
            if (old && two) {
                bool fall = !g_settings.fps60_lock;
                ImGui::BeginDisabled(!g_settings.fps60);
                if (opt_toggle(TR("Drop to 30 FPS when needed", "Cair para 30 FPS quando preciso"), &fall, false,
                               TR("Switches from 60 to 30 FPS by itself when this PC stays below 50 FPS for a few "
                                  "seconds. To try 60 again, set Frame limit to 30 FPS and back to 60 FPS. Off: the limit stays at 60, "
                                  "which looks smoother but less even when the PC can't keep up.",
                                  "Passa sozinho de 60 para 30 FPS quando este PC fica abaixo de 50 FPS por alguns "
                                  "segundos. Para tentar 60 outra vez, mude o Limite de quadros para 30 FPS e volte para 60 FPS. "
                                  "Desligado: o limite continua em 60, mais fluido, mas menos regular quando o PC "
                                  "não acompanha.")))
                    g_settings.fps60_lock = !fall;
                ImGui::EndDisabled();
                opt_toggle(TR("Constant game speed", "Velocidade constante"), &g_settings.frame_dt, true,
                           TR("Keeps the game at its normal speed from 30 to 60 FPS, even when this PC can't reach the "
                              "chosen frame rate. Below 30 FPS it slows down, as on the Switch. Off: everything moves "
                              "in slow motion whenever the FPS fall below the chosen rate. Leave it on.\n"
                              "CPU: none. GPU: none.",
                              "Mantém o jogo na velocidade normal de 30 a 60 FPS, mesmo quando este PC não alcança a "
                              "taxa de quadros escolhida. Abaixo de 30 FPS ele fica mais lento, como no Switch. "
                              "Desligado: tudo fica em câmera lenta quando o FPS cai abaixo da taxa escolhida. Deixe "
                              "ligado.\n"
                              "CPU: nenhum. GPU: nenhum."));
            }
        }
    }
}

static void row_frame_rate(bool in_game, bool la) { rows_frame_rate(in_game, la, false); }
static void rows_old_frame_rate(bool in_game, bool la) { rows_frame_rate(in_game, la, true); }
static void row_background(bool in_game, bool la) {  // (nvn/objects.c background_wait: at once)
    extern bool g_za_any_rate;
    if (la) return;
    const int own = in_game && !g_za_any_rate ? 0 : 1;  // (not chosen: 30 on 2.0.2, none on older versions)
    static const int fps[] = {0, 30, 5};
    const char *names[] = {TR("Off", "Desligado"), "30 FPS", "5 FPS"};
    int cur = g_settings.background_fps < 0 ? own : 0;
    for (int i = 1; i < 3; i++) if (g_settings.background_fps == fps[i]) cur = i;
    if (opt_choice(TR("Background limit", "Limite em segundo plano"), &cur, names, 3, own,
                   TR("Lowers the frame rate while you use another window or the game is minimized, to save power. At 30 FPS the "
                      "game goes on at its normal speed. At 5 FPS it runs much slower and saves the most. "
                      "Choose Off if you play while another window is in front.",
                      "Baixa a taxa de quadros enquanto você usa outra janela ou o jogo está minimizado, para poupar energia. A "
                      "30 FPS o jogo continua na velocidade normal. A 5 FPS ele fica bem mais lento e poupa mais. "
                      "Escolha Desligado se você joga com outra janela na frente.")))
        g_settings.background_fps = fps[cur];
}

static void row_smooth_anim(bool in_game, bool la) {
    (void)in_game, (void)la;
    extern bool g_za_frame_hook, g_za_any_rate;
    if (in_game && !g_za_frame_hook) return;
            opt_toggle(TR("Smooth distant animation", "Animação suave à distância"), &g_settings.smooth_anim, true,
                       TR("Characters and Pokémon far from the camera move smoothly instead of in visible steps. Turn "
                          "it off if the FPS drop in crowded places because of a weak CPU. Game version 2.0.2 only.\n"
                          "CPU: low.",
                          "Personagens e Pokémon longe da câmera se movem de forma fluida, e não aos saltos. "
                          "Desligue se o FPS cair em lugares cheios por causa de uma CPU fraca. Só na versão 2.0.2 "
                          "do jogo.\n"
                          "CPU: baixo."));
}

static void row_full_detail(bool in_game, bool la) {
    (void)in_game, (void)la;
    extern bool g_za_frame_hook, g_za_any_rate;
    if (in_game && !g_za_frame_hook) return;
            {   // #190: runtime/hle/detail.c; before 2.0.2 cache/maxlod (launcher_maxlod_kick), from the next start
                bool was = g_settings.full_detail;
                opt_toggle(TR("Full-detail models", "Modelos sempre detalhados"), &g_settings.full_detail, false,
                           TR("Characters, Pokémon and buildings always use their most detailed models. Normally the "
                              "game swaps in simpler ones far away, and you can see them change as you walk. Changes "
                              "at once. Before game version 2.0.2: made from your own game files the first time (about "
                              "2 minutes, in the background), and needs a game restart.\n"
                              "CPU: none. GPU: low.",
                              "Personagens, Pokémon e prédios usam sempre os modelos mais detalhados. Normalmente o "
                              "jogo troca por versões mais simples de longe, e dá para ver a troca enquanto você "
                              "anda. Muda na hora. Antes da versão 2.0.2 do jogo: na primeira vez, são feitos a "
                              "partir dos seus arquivos do jogo (cerca de 2 minutos, em segundo plano), e precisa "
                              "reiniciar o jogo.\n"
                              "CPU: nenhum. GPU: baixo."));
                if (g_settings.full_detail && !was) launcher_maxlod_kick();
                int st = g_settings.full_detail ? launcher_maxlod_state() : 0;
                if (st == 1) opt_note(TR("Preparing the full-detail models...", "Preparando os modelos detalhados..."));
                else if (st == 2 && in_game && !g_maxlod_on && !detail_live())
                    opt_note(TR("Ready. Needs a game restart.", "Pronto. Precisa reiniciar o jogo."));
            }
}

static void rows_distance(bool in_game, bool la) {
    (void)in_game, (void)la;
    extern bool g_za_frame_hook, g_za_any_rate;
    if (in_game && !g_za_frame_hook) return;
            {   // #190: runtime/hle/distances.c; before 2.0.2 cache/drawdist (launcher_drawdist_kick), from the next start
                static const int pcts[] = {100, 150, 200, 300};
                int di = 0;
                for (int i = 1; i < 4; i++) if (g_settings.draw_dist == pcts[i]) di = i;
                const char *dd[] = {"Original", "1.5x", "2x", "3x"};
                int was = g_settings.draw_dist;
                if (opt_choice(TR("Draw distance", "Distância de desenho"), &di, dd, 4, 0,
                               TR("How far away objects, people and Pokémon are drawn and keep their detail, as a "
                                  "multiple of the original distances. Originally people lose detail from 8 m on, and "
                                  "objects disappear past 65 or 130 m. Higher means less popping in as you walk. Changes "
                                  "at once. Before game version 2.0.2: made from your own game files in a few seconds, "
                                  "and needs a game restart.\n"
                                  "CPU: none. GPU: low.",
                                  "A que distância objetos, pessoas e Pokémon são desenhados e mantêm o detalhe, em "
                                  "múltiplos das distâncias originais. No original, as pessoas perdem detalhe a "
                                  "partir de 8 m e os objetos somem depois de 65 ou 130 m. Mais alto, menos coisas "
                                  "surgem do nada enquanto você anda. Muda na hora. Antes da versão 2.0.2 do jogo: feito "
                                  "a partir dos seus arquivos do jogo em alguns segundos, e precisa reiniciar o "
                                  "jogo.\n"
                                  "CPU: nenhum. GPU: baixo.")))
                    g_settings.draw_dist = pcts[di];
                if (g_settings.draw_dist != was) launcher_drawdist_kick();
                int st = launcher_drawdist_state();
                if (g_settings.draw_dist != 100 && st == 1)
                    opt_note(TR("Preparing the draw distance...", "Preparando a distância de desenho..."));
                else if (st == 2 && in_game && !distances_live() && g_settings.draw_dist != g_drawdist_pct)
                    opt_note(TR("Ready. Needs a game restart.", "Pronto. Precisa reiniciar o jogo."));
            }
            {   // runtime/hle/distances.c; before 2.0.2 cache/popin (launcher_popin_kick), from the next start
                static const int pcts[] = {100, 150, 200, 300};
                const char *ds[] = {"Original", "1.5x", "2x", "3x"};
                int ai = 0, li = 0, wa = g_settings.appear_dist, wl = g_settings.load_dist;
                for (int i = 1; i < 4; i++) {
                    if (wa == pcts[i]) ai = i;
                    if (wl == pcts[i]) li = i;
                }
                if (opt_choice(TR("People & Pokémon distance", "Distância de pessoas e Pokémon"), &ai, ds, 4, 0,
                               TR("How far away people and Pokémon appear, as a multiple of the original distance "
                                  "(about 50 m). Item balls and field objects go up to 1.5x. Trainers and random items "
                                  "keep the original distance. How many are shown at once is People & Pokémon limit. "
                                  "Changes at once; turned down, whoever is there stays until you walk away. Before game "
                                  "version 2.0.2: made from your own game files in about ten seconds, and needs a game "
                                  "restart.\n"
                                  "CPU: medium at 2x, high at 3x. GPU: low.",
                                  "A que distância pessoas e Pokémon surgem, em múltiplos da distância original "
                                  "(cerca de 50 m). Itens no chão e objetos de campo vão até 1.5x. Treinadores e "
                                  "itens aleatórios ficam na distância original. Quantos aparecem ao mesmo tempo é o "
                                  "Limite de pessoas e Pokémon. Muda na hora; ao diminuir, quem já está lá fica até "
                                  "você se afastar. Antes da versão 2.0.2 do jogo: feito a partir dos seus arquivos do "
                                  "jogo em cerca de dez segundos, e precisa reiniciar o jogo.\n"
                                  "CPU: médio em 2x, alto em 3x. GPU: baixo.")))
                    g_settings.appear_dist = pcts[ai];
                {   // runtime/hle/characters.c
                    static const int most[] = {20, 25, 30, 35, 40};
                    const char *ms[] = {"20", "25", "30", "35", "40"};
                    int mi = 0;
                    for (int i = 1; i < 5; i++) if (g_settings.people_limit == most[i]) mi = i;
                    if (in_game && !distances_live()) opt_disable_next();
                    if (opt_choice(TR("People & Pokémon limit", "Limite de pessoas e Pokémon"), &mi, ms, 5, 0,
                                   TR("How many people and Pokémon are shown at once in a busy place, the nearest first. The "
                                      "game's own limit is 20. Changes at once. Needs game version 2.0.2.\n"
                                      "CPU: medium at 30, high at 40. GPU: low.",
                                      "Quantas pessoas e Pokémon aparecem ao mesmo tempo num lugar movimentado, os mais "
                                      "próximos primeiro. O limite do próprio jogo é 20. Muda na hora. Precisa da versão "
                                      "2.0.2 do jogo.\n"
                                      "CPU: médio em 30, alto em 40. GPU: baixo.")))
                        g_settings.people_limit = most[mi];
                }
                if (opt_choice(TR("City detail distance", "Distância de detalhe da cidade"), &li, ds, 4, 0,
                               TR("How far away the detailed parts of the city and the wild zones load, as a multiple "
                                  "of the original distances (about 70 to 250 m). Higher means sharper buildings far away "
                                  "and less of the city popping in as you walk, for some more memory. The game shows "
                                  "only the nearest 4 of Lumiose's 25 blocks in detail, and simple models for the "
                                  "others: 1.5x shows up to 9, 2x up to 16, 3x up to all of them (everything else "
                                  "stops at 2x). Changes at once. Before game version 2.0.2: made from your own game "
                                  "files in about ten seconds, and needs a game restart.\n"
                                  "CPU: low at 1.5x, medium at 2x, high at 3x. GPU: low.",
                                  "A que distância as partes detalhadas da cidade e das zonas selvagens são "
                                  "carregadas, em múltiplos das distâncias originais (cerca de 70 a 250 m). Mais "
                                  "alto, os prédios ao longe ficam mais nítidos e menos partes da cidade surgem do nada "
                                  "enquanto você anda, em troca de mais memória. O jogo mostra em detalhe só "
                                  "os 4 quarteirões mais próximos dos 25 de Lumiose, e modelos simples no lugar dos "
                                  "outros: 1.5x mostra até 9, 2x até 16, 3x até todos (o resto para em 2x). Muda na "
                                  "hora. Antes da versão 2.0.2 do jogo: feito a partir dos seus arquivos do jogo em "
                                  "cerca de dez segundos, e precisa reiniciar o jogo.\n"
                                  "CPU: baixo em 1.5x, médio em 2x, alto em 3x. GPU: baixo.")))
                    g_settings.load_dist = pcts[li];
                if (g_settings.appear_dist != wa || g_settings.load_dist != wl) launcher_popin_kick();
                int st = launcher_popin_state();
                bool own = g_settings.appear_dist == 100 && g_settings.load_dist == 100;
                if (!own && st == 1)
                    opt_note(TR("Preparing the distances...", "Preparando as distâncias..."));
                else if (!own && st == 2 && in_game && !distances_live() &&
                         (g_settings.appear_dist != g_popin_appear || g_settings.load_dist != g_popin_load))
                    opt_note(TR("Ready. Needs a game restart.", "Pronto. Precisa reiniciar o jogo."));
            }
}

static void row_texture_filter(bool in_game, bool la) {
    (void)in_game, (void)la;
    {   // (runtime/nvn/vulkan/textures.c vk_sampler_settings: every sampler made again, at once)
        int tf = g_settings.aniso16 ? 1 : 0;
        const char *tfs[] = {"Original", TR("High", "Alta")};
        if (opt_choice(TR("Texture filtering", "Filtragem de texturas"), &tf, tfs, 2, 0,
                       TR("How sharp the ground and walls look far away and at low angles. High: sharp, with no visible "
                          "bands where the detail changes (16x anisotropic and trilinear filtering). Original: blurrier, "
                          "as on the Switch.",
                          "O quão nítidos o chão e as paredes ficam de longe e em ângulos baixos. Alta: nítidos, sem "
                          "faixas visíveis onde o detalhe muda (filtragem anisotrópica 16x e trilinear). Original: "
                          "mais borrados, como no Switch.")))
            g_settings.aniso16 = tf == 1;
    }
}

static void rows_hdr(bool in_game, bool la) {
    (void)in_game, (void)la;
#ifndef __APPLE__
    {   // HDR output (runtime/nvn/vulkan/device.c create_swapchain, exec.c vk_hdr_encode): applies at once
        bool avail = vk_hdr_state() > 0;
        opt_toggle(TR("HDR", "HDR"), &g_settings.hdr, false,
                   avail ? TR("Makes the sky, the sun, lights and neon brighter than normal white on an HDR display, up "
                              "to the HDR peak brightness below. The HUD and menus stay at the HDR UI brightness.",
                              "Deixa o céu, o sol, as luzes e o neon mais claros que o branco normal numa tela HDR, "
                              "até o Brilho máximo do HDR abaixo. O HUD e os menus ficam no Brilho da interface no "
                              "HDR.")
                         : TR("Makes the sky, the sun, lights and neon brighter than normal white. Needs an HDR display "
                              "with HDR turned on in Windows (Settings > System > Display > Use HDR).",
                              "Deixa o céu, o sol, as luzes e o neon mais claros que o branco normal. Precisa de uma "
                              "tela HDR com o HDR ligado no Windows (Configurações > Sistema > Tela > Usar HDR)."));
        // (its own rows: there with it off too, greyed out, so the rows below stay where they are)
        static const int peaks[] = {400, 600, 800, 1000, 1500}, papers[] = {100, 150, 200, 250, 300};
        static const char *const peak_names[] = {"400 nits", "600 nits", "800 nits", "1000 nits", "1500 nits"};
        static const char *const paper_names[] = {"100 nits", "150 nits", "200 nits", "250 nits", "300 nits"};
        int pk = 0, pw = 0;
        for (int i = 0; i < 5; i++) {
            if (abs(peaks[i] - g_settings.hdr_peak) < abs(peaks[pk] - g_settings.hdr_peak)) pk = i;
            if (abs(papers[i] - g_settings.hdr_paper) < abs(papers[pw] - g_settings.hdr_paper)) pw = i;
        }
        if (!g_settings.hdr) opt_disable_next();
        if (opt_choice(TR("HDR peak brightness", "Brilho máximo do HDR"), &pk, peak_names, 5, 1,
                       TR("How bright the brightest spots get. Set it to your display's peak brightness or a little "
                          "below. The display's HDR rating tells you: DisplayHDR 600 means 600 nits.\n"
                          "CPU: none. GPU: none.",
                          "O quão claros ficam os pontos mais claros. Use o brilho máximo da sua tela ou um "
                          "pouco menos. A classificação HDR da tela diz qual é: DisplayHDR 600 significa 600 "
                          "nits.\n"
                          "CPU: nenhum. GPU: nenhum.")))
            g_settings.hdr_peak = peaks[pk];
        if (!g_settings.hdr) opt_disable_next();
        if (opt_choice(TR("HDR UI brightness", "Brilho da interface no HDR"), &pw, paper_names, 5, 2,
                       TR("How bright white is in the HUD, in menus and in the normal parts of the picture (\"paper "
                          "white\"). Raise it if the game looks too dark, lower it if menus are too bright.\n"
                          "CPU: none. GPU: none.",
                          "O quão claro é o branco no HUD, nos menus e nas partes normais da imagem (\"branco de "
                          "papel\"). Aumente se o jogo parecer escuro, diminua se os menus estiverem claros "
                          "demais.\n"
                          "CPU: nenhum. GPU: nenhum.")))
            g_settings.hdr_paper = papers[pw];
    }
#endif
}

static void rows_frame_gen(bool in_game, bool la) {
    (void)in_game, (void)la;
#ifndef __APPLE__
    if (!menu_la_rows()) {  // Frame generation (runtime/nvn/vulkan/framegen.c, fg_present.c): a new swapchain at once
        const char *modes[] = {TR("Off", "Desligada"), "2x", "3x", "4x"};
        const int st = vk_fg_state();
        const char *text =
            st == FG_DX12 ? TR("Shows generated frames between the game's own, so motion looks smoother. Needs Graphics API set to Vulkan.",
                               "Mostra quadros gerados entre os do jogo, para o movimento parecer mais suave. Precisa da API gráfica em Vulkan.")
            : st == FG_DISPLAY ? TR("Shows generated frames between the game's own, so motion looks smoother. Needs a display of 60 Hz or more.",
                                    "Mostra quadros gerados entre os do jogo, para o movimento parecer mais suave. Precisa de uma tela de 60 Hz ou mais.")
            : st == FG_FIXED ? TR("Shows generated frames between the game's own, so motion looks smoother. This version of the game always runs at "
                                  "60 FPS (or 30), so it needs a display of 120 Hz or more.",
                                  "Mostra quadros gerados entre os do jogo, para o movimento parecer mais suave. Esta versão do jogo sempre roda a "
                                  "60 FPS (ou 30), então precisa de uma tela de 120 Hz ou mais.")
            : st == FG_GPU ? TR("Shows generated frames between the game's own, so motion looks smoother. This graphics card or its driver lacks what it needs.",
                                "Mostra quadros gerados entre os do jogo, para o movimento parecer mais suave. Esta placa de vídeo ou o driver dela não "
                                "tem o que é preciso.")
            : TR("Shows generated frames between the game's own, so motion looks smoother: at 60 FPS, 2x shows 120. Best when "
                 "the game itself reaches about 60 FPS. The game doesn't react faster, and each frame is shown slightly later "
                 "(about 8 ms at 2x and 60 FPS). On NVIDIA cards, NVIDIA Reflex turns on with it to make up for that. The "
                 "game's own frame rate is limited to what fits your display: at 2x, half its refresh rate. FPS limits in "
                 "other programs, such as RTSS, count generated frames too: turn them off, or set them no lower than your "
                 "display's refresh rate. Edges of moving things can shimmer.\nCPU: low. GPU: low to medium.",
                 "Mostra quadros gerados entre os do jogo, para o movimento parecer mais suave: a 60 FPS, 2x mostra 120. Fica "
                 "melhor quando o próprio jogo chega a uns 60 FPS. O jogo não responde mais rápido, e cada quadro aparece um "
                 "pouco mais tarde (uns 8 ms em 2x a 60 FPS). Em placas NVIDIA, o NVIDIA Reflex liga junto para compensar. A "
                 "taxa de quadros do próprio jogo é limitada ao que cabe na sua tela: em 2x, metade da taxa de atualização. "
                 "Limites de FPS em outros programas, como o RTSS, contam também os quadros gerados: desligue-os, ou não os "
                 "deixe abaixo da taxa de atualização da tela. As bordas de coisas em movimento podem tremer.\nCPU: baixo. GPU: baixo a médio.");
        // (only as many as the display has room for: the setting may be from another one)
        const int most = st == FG_READY ? vk_fg_most() : 1;
        int m = g_settings.frame_generation < 2 ? 0 : (g_settings.frame_generation < most ? g_settings.frame_generation : most) - 1;
        if (st != FG_READY) opt_disable_next();
        if (opt_choice(TR("Frame generation", "Geração de quadros"), &m, modes, most, 0, text)) g_settings.frame_generation = m ? m + 1 : 0;
#ifndef __APPLE__
        if (nvidia_offered() || g_settings.fg_engine == FG_ENGINE_DLSS) {  // what makes them (Auto says which); DLSS: vulkan/dlaa.c, NVIDIA's file
            const bool on = m && st == FG_READY;
            const bool dlss = vk_fg_dlss(on ? m + 1 : 2) && !(on && vk_fg_n() == m + 1 && vk_fg_engine_now() == FG_ENGINE_BUILTIN);
            const char *engines[] = {dlss ? TR("Auto (DLSS)", "Auto (DLSS)") : TR("Auto (built-in)", "Auto (embutido)"), "NVIDIA DLSS",
                                     TR("Built-in", "Embutido")};
            int e = g_settings.fg_engine;
            if (!on) opt_disable_next();
            if (opt_choice(TR("Frame generation engine", "Motor da geração de quadros"), &e, engines, 3, 0, TR("What makes the generated frames. NVIDIA DLSS: a little cleaner in motion, on RTX 40 cards and newer. "
                              "Built-in: works on every graphics card. Auto: DLSS where it can run.\nCPU: low. GPU: medium with DLSS, "
                              "low with the built-in one.",
                              "O que gera os quadros. NVIDIA DLSS: um pouco mais limpo em movimento, em placas RTX 40 ou mais novas. "
                              "Embutido: funciona em qualquer placa de vídeo. Auto: DLSS onde ele puder rodar.\nCPU: baixo. GPU: médio "
                              "com DLSS, baixo com o embutido.")))
                g_settings.fg_engine = e;
            char note[300];
            if (!on) ;
            else if (e != FG_ENGINE_BUILTIN && !vk_dlssg_most()) dlssg_note(e == FG_ENGINE_DLSS);
            else if (e == FG_ENGINE_AUTO && m > vk_dlssg_most()) {
                snprintf(note, sizeof note, TR("DLSS makes %dx at most on this card, so the built-in engine makes the %dx.",
                                               "O DLSS faz no máximo %dx nesta placa, então o motor embutido faz os %dx."), vk_dlssg_most() + 1, m + 1);
                opt_note(note);
            } else if (e == FG_ENGINE_DLSS && vk_dlssg_most() < FG_MAX - 1) {
                snprintf(note, sizeof note, TR("DLSS makes %dx at most on this card. For more, choose Auto or Built-in.",
                                               "O DLSS faz no máximo %dx nesta placa. Para mais, escolha Auto ou Embutido."), vk_dlssg_most() + 1);
                opt_note(note);
            }
            if (on && e != FG_ENGINE_BUILTIN && vk_dlssg_most() >= m && !dlss)
                opt_note(TR("Right now the built-in engine makes the frames: DLSS needs the game drawn at a fixed size, so not with Dynamic "
                            "resolution or in handheld mode.",
                            "No momento o motor embutido gera os quadros: o DLSS precisa do jogo desenhado em tamanho fixo, então não com a "
                            "resolução dinâmica nem no modo portátil."));
        }
#endif
    }
#endif
}

static void row_reflex(bool in_game, bool la) {
    (void)in_game, (void)la;
#ifndef __APPLE__
    if (!nvidia_offered()) return;  // (NVIDIA's cards only)
    if (!menu_la_rows()) {  // NVIDIA Reflex (runtime/nvn/vulkan/reflex.c): applies at once
        const char *modes[] = {TR("Off", "Desligado"), TR("On", "Ligado"), TR("On + Boost", "Ligado + Boost")};
        const int st = vk_rfx_state();
        const char *text =
            st == RFX_NOT_NVIDIA ? TR("Shortens the delay between pressing a button and seeing the result. Needs an "
                                      "NVIDIA card.",
                                      "Reduz o atraso entre apertar um botão e ver o resultado. Precisa de uma placa "
                                      "NVIDIA.")
            : st == RFX_DX12 ? TR("Shortens the delay between pressing a button and seeing the result. Needs Graphics API set to Vulkan.",
                                  "Reduz o atraso entre apertar um botão e ver o resultado. Precisa da API gráfica em Vulkan.")
            : st == RFX_OLD_DRIVER ? TR("Shortens the delay between pressing a button and seeing the result. Needs a newer NVIDIA driver.",
                                        "Reduz o atraso entre apertar um botão e ver o resultado. Precisa de um driver NVIDIA mais novo.")
            : TR("Shortens the delay between pressing a button and seeing the result. In a test at 60 FPS it fell from "
                 "33 ms to between 15 and 20 ms. It helps most with a frame rate limit or when the GPU is the limit, "
                 "and it doesn't raise the FPS. On + Boost also keeps the GPU clock high, which can help when the CPU "
                 "is the limit but uses more power.\n"
                 "CPU: none. GPU: low.",
                 "Reduz o atraso entre apertar um botão e ver o resultado. Num teste a 60 FPS, ele caiu de 33 ms "
                 "para algo entre 15 e 20 ms. Ajuda mais com um limite de quadros ou quando a GPU é o limite, e não "
                 "aumenta o FPS. Ligado + Boost também mantém o clock da GPU alto, o que pode ajudar quando a CPU é "
                 "o limite, mas gasta mais energia.\n"
                 "CPU: nenhum. GPU: baixo.");
        int m = st == RFX_READY ? g_settings.reflex : 0;
        if (st == RFX_READY && !m && vk_fg_want() > 1) m = 1;  // (frame generation keeps it on: reflex.c wanted)
        if (st != RFX_READY) opt_disable_next();
        if (opt_choice("NVIDIA Reflex", &m, modes, 3, 0, text)) g_settings.reflex = m;
    }
#endif
}

static void row_anti_lag(bool in_game, bool la) {
    (void)in_game, (void)la;
#ifndef __APPLE__
    if (g_gpu_vendor != 0x1002) return;  // (AMD's cards only)
    if (!menu_la_rows()) {  // AMD Anti-Lag 2 (runtime/nvn/vulkan/antilag.c): applies at once
        const int st = vk_alag_state();
        const bool later = alag_restart();  // (Linux: Mesa's layer, loaded at the next start with the option on)
        const bool can = st == ALAG_READY;
        int m = (can || later) && g_settings.anti_lag ? 1 : 0;
        const bool made = m && vk_fg_want() > 1;  // (frames are being made: inactive, antilag.c)
        const char *modes[] = {TR("Off", "Desligado"),
                               made ? TR("On (no effect)", "Ligado (sem efeito)") : TR("On", "Ligado")};
        const char *text =
            st == ALAG_DX12 ? TR("Shortens the delay between pressing a button and seeing the result. Needs Graphics API set to Vulkan.",
                                 "Reduz o atraso entre apertar um botão e ver o resultado. Precisa da API gráfica em Vulkan.")
            : later ? TR("Shortens the delay between pressing a button and seeing the result. Needs a game restart, and Mesa 25.3 or newer (no effect with an older driver).",
                         "Reduz o atraso entre apertar um botÃ£o e ver o resultado. Precisa reiniciar o jogo, e do Mesa 25.3 ou mais novo (sem efeito com um driver mais antigo).")
            : st != ALAG_READY ? TR("Shortens the delay between pressing a button and seeing the result. Needs a newer AMD driver (on Windows, 24.9.1 or newer).",
                                    "Reduz o atraso entre apertar um botão e ver o resultado. Precisa de um driver AMD mais novo (no Windows, 24.9.1 ou mais novo).")
            : made ? TR("Shortens the delay between pressing a button and seeing the result. It has no effect while Frame generation is making frames.",
                        "Reduz o atraso entre apertar um botão e ver o resultado. Não tem efeito enquanto a geração de quadros está criando quadros.")
            : TR("Shortens the delay between pressing a button and seeing the result. It helps most with a frame rate limit or when the GPU is the limit, and it doesn't raise the FPS.",
                 "Reduz o atraso entre apertar um botão e ver o resultado. Ajuda mais com um limite de quadros ou quando a GPU é o limite, e não aumenta o FPS.");
        if (!can && !later) opt_disable_next();
        if (opt_choice("AMD Anti-Lag 2", &m, modes, 2, 0, text)) g_settings.anti_lag = m;
    }
#endif
}

static void row_textures(bool in_game, bool la) {
    (void)in_game, (void)la;
    int hd_count = -1;  // (what the HD pack has; -1: not known)
    {   // HD texture pack (textures/hd: runtime/nvn/vulkan/textures.c hd_switch, tools/za/hd_pack.py): switches at once
        int tx = g_settings.tex_hd ? 1 : 0;
#ifndef __APPLE__
        hd_count = in_game ? vk_tex_hd_count() : -1;
#endif
        const char *tex[] = {TR("Original", "Originais"), "HD"};
        char d[700];
        int n = snprintf(d, sizeof d, "%s", TR("Which textures the game uses. Original: the game's own. HD: sharper "
                                               "ones from the HD pack in the textures/hd folder, wherever the pack has "
                                               "one. Packs installed as mods (mods/<name>/romfs) are always used, "
                                               "whatever you choose here.\n"
                                               "GPU: low. Video memory: depends on the pack, about 250 MB more in a "
                                               "test.",
                                               "Quais texturas o jogo usa. Originais: as do próprio jogo. HD: "
                                               "texturas mais nítidas do pacote HD na pasta textures/hd, onde o "
                                               "pacote tiver uma. Pacotes instalados como mods (mods/<nome>/romfs) "
                                               "são sempre usados, seja qual for a escolha aqui.\n"
                                               "GPU: baixo. Memória de vídeo: depende do pacote, cerca de 250 MB a "
                                               "mais num teste."));
        if (hd_count == 0)
            snprintf(d + n, sizeof d - n, "\n\n%s", TR("No HD pack is installed (textures/hd is empty), so HD looks the "
                                                       "same as Original.",
                                                       "Nenhum pacote HD está instalado (textures/hd está vazia), "
                                                       "então HD fica igual a Originais."));
        else if (hd_count > 0) snprintf(d + n, sizeof d - n, TR("\n\nInstalled: %d textures.", "\n\nInstaladas: %d texturas."), hd_count);
        if (opt_choice(TR("Textures", "Texturas"), &tx, tex, 2, 1, d))
            g_settings.tex_hd = tx == 1;
    }
}

static void rows_hd_pack(bool in_game, bool la) {
    (void)in_game, (void)la;
#ifndef __APPLE__
    const int hd_count = in_game ? vk_tex_hd_count() : -1;  // (-1: not known)
#else
    const int hd_count = -1;
#endif
    hdpack_rows(in_game);
    {   // the pack's images kept in memory once read (textures.c hd_pending_process): applies at once
        static const int mb[] = {0, 256, 512, 1024, 2048, 4096};
        const char *mbs[] = {TR("Off", "Desligada"), "256 MB", "512 MB", "1 GB", "2 GB", "4 GB"};
        int ci = 2;
        for (int i = 0; i < 6; i++) if (mb[i] == g_settings.tex_hd_cache_mb) ci = i;
        if (!g_settings.tex_hd || !hd_count) opt_disable_next();
        if (opt_choice(TR("HD texture memory", "Memória de texturas HD"), &ci, mbs, 6, 2,
                       TR("How much RAM keeps HD textures that were already read from the disk. The game loads the same "
                          "ones again and again in menus, battles and areas: kept ones show in HD right away, the "
                          "others a few frames later. Raise it if you have RAM to spare (4 GB: on a PC with 32 GB). Off: "
                          "every texture is read from the disk again.",
                          "Quanta RAM guarda as texturas HD que já foram lidas do disco. O jogo carrega as mesmas de "
                          "novo e de novo em menus, batalhas e áreas: as guardadas aparecem em HD na hora, as outras "
                          "alguns quadros depois. Aumente se tiver RAM sobrando (4 GB: em um PC com 32 GB). Desligada: "
                          "cada textura é lida do disco de novo.")))
            g_settings.tex_hd_cache_mb = mb[ci];
    }
}

#include "menu_video.h"  // (Resolution, Upscaling, Render scale, View distance and the graphics preset)

static void row_smaa(bool in_game, bool la) {
    (void)in_game, (void)la;
    const char *aa[] = {TR("Off", "Desligado"), "SMAA"};
#ifndef __APPLE__
    // (greyed out, not changed: the player's choice counts again without the upscaler)
    const bool smooth = !la && (in_game ? vk_taa_smooths() : g_settings.upscaler == UPSCALE_DLSS || g_settings.taa == TAA_DLAA ? nvidia_offered()
                                              : g_settings.taa != TAA_GAME);
#else
    const bool smooth = false;
#endif
    if (smooth) opt_disable_next();
    opt_choice("Anti-aliasing", &g_settings.antialias, aa, 2, AA_OFF,
               TR("Smooths jagged edges in the finished picture. SMAA only touches the edges, so textures stay sharp. "
                  "It helps most at a low Output resolution or Render scale. Not used with DLSS, DLAA or FSR 2 and newer: "
                  "they smooth the edges themselves.",
                  "Suaviza as bordas serrilhadas da imagem pronta. O SMAA só mexe nas bordas, então as texturas "
                  "continuam nítidas. Ajuda mais com Resolução de saída ou Escala de renderização baixas. Não é usado com DLSS, "
                  "DLAA ou FSR 2 e mais novos: eles já suavizam as bordas."));
}

static void row_shadow_res(bool in_game, bool la) {
    (void)in_game, (void)la;
    {   // shadow map size (vulkan/textures.c tex_shadow_scale) and filter width (vulkan/exec.c texture_info)
        const char *sz[] = {"Original", "2x", "3x", "4x"};
        int si = g_settings.shadow_res - 1;
        if (opt_choice(TR("Shadow resolution", "Resolução das sombras"), &si, sz, 4, 0,
                       TR("How detailed the sun's shadows are. Higher makes their edges smoother, without stair steps. "
                          "Changes at once.\n"
                          "CPU: none. GPU: low. Video memory: 60 MB at 2x, 140 MB at 3x, 240 MB at 4x.",
                          "O quão detalhadas são as sombras do sol. Mais alto deixa as bordas mais lisas, sem "
                          "degraus. Muda na hora.\n"
                          "CPU: nenhum. GPU: baixo. Memória de vídeo: 60 MB em 2x, 140 MB em 3x, 240 MB em 4x.")))
            g_settings.shadow_res = si + 1;
    }
}

static void row_shadow_sharp(bool in_game, bool la) {
    (void)in_game, (void)la;
    {
        const char *sz[] = {"Original", "2x", "3x", "4x"};
        const int shn = g_settings.shadow_res < 1 ? 1 : g_settings.shadow_res;  // (no sharper than the map: exec.c shadow_narrow)
        int sh = (g_settings.shadow_sharp > shn ? shn : g_settings.shadow_sharp) - 1;
        const int sh0 = sh;
        const char *shd = TR("How sharp the edges of the sun's shadows are. Original: soft, as on the Switch. 2x to 4x: "
                             "sharper with each step. It can't go above Shadow resolution, so raise that first. "
                             "Soft shadows sets the edges itself.\n"
                             "CPU: none. GPU: none.",
                             "O quão nítidas são as bordas das sombras do sol. Original: suaves, como no Switch. 2x a "
                             "4x: mais nítidas a cada passo. Não passa da Resolução das sombras, então aumente "
                             "aquela primeiro. Sombras suaves define as bordas por conta própria.\n"
                             "CPU: nenhum. GPU: nenhum.");
        if (g_settings.shadow_res == 1 || g_settings.soft_shadows) opt_disable_next();  // (nothing to narrow at the game's size)
        if (opt_choice(TR("Shadow sharpness", "Nitidez das sombras"), &sh, sz, shn, 0, shd) && sh != sh0)
            g_settings.shadow_sharp = sh + 1;
    }
}

static void row_clouds(bool in_game, bool la) {
    (void)in_game;
    if (la) return;  // (Pokémon Z-A's sky: vulkan/exec.c sky_twin)
    const bool no = vk_clouds_known() < 0;
    if (no) opt_disable_next();
    opt_toggle(TR("Detailed clouds", "Nuvens detalhadas"), &g_settings.detailed_clouds, false,
               no ? TR("Not available in this game version: its sky is drawn in a way this doesn't know.",
                       "Não disponível nesta versão do jogo: o céu é desenhado de um jeito desconhecido.")
                  : TR("Draws the clouds with smooth edges and finer wisps. The game's own are made for a small picture and "
                       "look blurry on a large one. They stay in the same places and keep the colors of the hour and the weather.\n"
                       "CPU: none. GPU: very low.",
                       "Desenha as nuvens com bordas suaves e fiapos mais finos. As do jogo são feitas para uma imagem pequena e "
                       "parecem borradas em uma grande. Elas ficam nos mesmos lugares e mantêm as cores da hora e do clima.\n"
                       "CPU: nenhum. GPU: muito baixo."));
}

static void rows_shadow_kind(bool in_game, bool la) {
    (void)in_game, (void)la;
    {   // (vulkan/exec.c sun_twin)
        const bool no = la || vk_soft_known() < 0;
        if (no) opt_disable_next();
        opt_toggle(TR("Soft shadows", "Sombras suaves"), &g_settings.soft_shadows, false,
                   no ? TR("Not available in this game or game version: its shadows are drawn in a way this doesn't know.",
                           "Não disponível neste jogo ou nesta versão dele: as sombras são desenhadas de um jeito desconhecido.")
                      : TR("The sun's shadows are sharp where they begin and get softer farther away, as in real life: crisp at "
                           "someone's feet, blurry at the far end of a tower's shadow. Goes well with a high Shadow resolution.\n"
                           "CPU: none. GPU: some.",
                           "As sombras do sol são nítidas onde começam e ficam mais suaves com a distância, como na vida real: "
                           "definidas nos pés de alguém, borradas no fim da sombra de uma torre. Combina com uma Resolução das "
                           "sombras alta.\n"
                           "CPU: nenhum. GPU: algum."));
    }
    if (!la)  // (Pokémon Z-A's lighting only: vulkan/exec.c contact_before_lighting)
        opt_toggle(TR("Contact shadows", "Sombras de contato"), &g_settings.contact_shadows, false,
                   TR("Adds small sun shadows where things touch or nearly do: under feet, benches and railings, between "
                      "leaves, and under hair and clothes. The game's own shadows are too coarse to show these.\n"
                      "CPU: none. GPU: very low.",
                      "Adiciona pequenas sombras do sol onde as coisas se tocam ou quase: sob pés, bancos e grades, entre "
                      "folhas e sob cabelos e roupas. As sombras do próprio jogo são grosseiras demais para mostrar isso.\n"
                      "CPU: nenhum. GPU: muito baixo."));
}

static void row_sharpen(bool in_game, bool la) {
    (void)in_game, (void)la;
#ifndef __APPLE__
    {   // (runtime/nvn/vulkan/exec.c post_process)
        const char *sh[] = {"Auto", TR("Off", "Desligada"), TR("Low", "Baixa"), TR("Medium", "Média"), TR("High", "Alta")};
        opt_choice(TR("Sharpening", "Nitidez"), &g_settings.sharpen, sh, SHARPEN_N, SHARPEN_AUTO,
                   TR("Makes the finished picture crisper (AMD's sharpening from FSR 1). Auto: only when AMD FSR 1 "
                      "(Scaling filter) enlarges the picture. Low, Medium and High: always, stronger with each step. Off: "
                      "never. Try Low if the picture looks a little blurry.",
                      "Deixa a imagem pronta mais nítida (a nitidez do AMD FSR 1). Auto: só quando o AMD FSR 1 "
                      "(Filtro de ampliação) amplia a imagem. Baixa, Média e Alta: sempre, mais forte a cada passo. Desligada: "
                      "nunca. Experimente Baixa se a imagem parecer um pouco borrada."));
    }
#endif
}

static void row_ao(bool in_game, bool la) {
    (void)in_game, (void)la;
    {   // GTAO (vulkan/exec.c gtao_*): Pokémon Z-A has no ambient occlusion of its own
        const char *ao[] = {TR("Off", "Desligada"), TR("Low", "Baixa"), TR("Medium", "Média"), TR("High", "Alta")};
        opt_choice(TR("Ambient occlusion", "Oclusão ambiente"), &g_settings.gtao, ao, 4, 0,
                   TR("Adds soft shadows where things meet: at the base of walls and lamp posts, under bushes and "
                      "characters, and in corners (GTAO). Shiny things there no longer mirror a sky they can't see. "
                      "Higher settings look smoother.\n"
                      "CPU: none. GPU: low to medium, most at 4K without an upscaler.",
                      "Adiciona sombras suaves onde as coisas se encontram: na base de paredes e postes, sob "
                      "arbustos e personagens e nos cantos (GTAO). Coisas brilhantes ali não refletem mais um céu que não "
                      "veem. Opções mais altas ficam mais lisas.\n"
                      "CPU: nenhum. GPU: baixo a médio, mais em 4K sem upscaler."));
    }
}

static void row_ao_range(bool in_game, bool la) {
    (void)in_game, (void)la;
    {
        const char *rs[] = {TR("Near", "Perto"), TR("Wide", "Amplo")};
        if (g_settings.gtao == 0) opt_disable_next();
        opt_choice(TR("Ambient occlusion range", "Alcance da oclusão"), &g_settings.gtao_range, rs, 2, 0,
                   TR("How far the soft shadows of Ambient occlusion reach. Near: only right where things meet. Wide: also "
                      "under arcades, balconies, trees and benches, and behind railings and leaves, and the ground right "
                      "under characters and Pokémon gets darker.\n"
                      "CPU: none. GPU: low.",
                      "Até onde vão as sombras suaves da Oclusão ambiente. Perto: só onde as coisas se encontram. Amplo: "
                      "também sob arcadas, sacadas, árvores e bancos, e atrás de grades e folhas, e o chão logo abaixo "
                      "de personagens e Pokémon fica mais escuro.\n"
                      "CPU: nenhum. GPU: baixo."));
    }
}

static void row_ao_strength(bool in_game, bool la) {
    (void)in_game, (void)la;
    {
        static const int pct[] = {25, 50, 75, 100};
        const char *ps[] = {"25%", "50%", "75%", "100%"};
        int pi = 3;
        for (int i = 0; i < 4; i++) if (pct[i] == g_settings.gtao_strength) pi = i;
        if (g_settings.gtao == 0) opt_disable_next();
        if (opt_choice(TR("Ambient occlusion strength", "Intensidade da oclusão"), &pi, ps, 4, 3,
                       TR("How dark the soft shadows of Ambient occlusion get. 100% is the default, lower is more "
                          "subtle.\n"
                          "CPU: none. GPU: none.",
                          "O quão escuras ficam as sombras suaves da Oclusão ambiente. 100% é o padrão, menos é mais "
                          "sutil.\n"
                          "CPU: nenhum. GPU: nenhum.")))
            g_settings.gtao_strength = pct[pi];
    }
}

static void rows_game_effects(bool in_game, bool la) {
    (void)in_game, (void)la;
    if (!la) {  // the game's own effects (runtime/hle/effects.c)
        // (start screen: also without a game yet, and with Link's Awakening, whose rows stay as they were)
        bool can = in_game ? effects_supported() : launcher_game_202() != 0 || launcher_game_la();
        if (!can) opt_disable_next();
        opt_toggle(TR("Bloom", "Bloom"), &g_settings.bloom, true,
                   TR("The glow around bright lights and the sky. Turn it off for a plainer picture. This doesn't raise "
                      "the FPS. Game version 2.0.2 only.\n"
                      "CPU: none. GPU: none.",
                      "O brilho em volta de luzes fortes e do céu. Desligue para uma imagem mais limpa. Isso não "
                      "aumenta o FPS. Só na versão 2.0.2 do jogo.\n"
                      "CPU: nenhum. GPU: nenhum."));
        if (!can) opt_disable_next();
        opt_toggle(TR("Menu & cutscene blur", "Desfoque em menus e cenas"), &g_settings.dof, true,
                   TR("Blurs the scene behind the game's main menu, and what is out of focus in some cutscenes. Normal play "
                      "doesn't use it. Off: everything stays sharp. Needs game version 2.0.2.",
                      "Desfoca a cena atrás do menu principal do jogo e o que está fora de foco em algumas cenas do jogo. O "
                      "jogo normal não o usa. Desligado: tudo fica nítido. Precisa da versão 2.0.2 do jogo."));
    }
}

static void row_motion_blur(bool in_game, bool la) {
    (void)in_game, (void)la;
    if (!la) {  // (vulkan/exec.c mblur_note)
        const char *mb[] = {TR("Off", "Desligado"), TR("Low", "Baixo"), TR("Medium", "Médio"), TR("High", "Alto")};
        opt_choice(TR("Motion blur", "Desfoque de movimento"), &g_settings.motion_blur, mb, 4, 0,
                   TR("Softens fast movement a little, so that turning the camera looks less jerky. The character you "
                      "follow stays sharp, except for quick arms and legs. What moves slowly stays sharp too, and menus "
                      "and text are never blurred. Higher settings blur more.\nCPU: low. GPU: low.",
                      "Suaviza um pouco os movimentos rápidos, para que girar a câmera pareça menos brusco. O personagem "
                      "que você segue fica nítido, exceto braços e pernas em movimento rápido. O que se move devagar "
                      "também fica nítido, e menus e textos nunca são desfocados. Opções mais altas desfocam mais.\n"
                      "CPU: baixo. GPU: baixo."));
    }
}

static void row_ssgi(bool in_game, bool la) {
    (void)in_game, (void)la;
    {   // indirect light (vulkan/exec.c ssgi_apply): one bounce of the game's light from what is on screen
        const char *gi[] = {TR("Off", "Desligada"), TR("Low", "Baixa"), TR("Medium", "Média"), TR("High", "Alta")};
        opt_choice(TR("Indirect light", "Luz indireta"), &g_settings.ssgi, gi, 4, 0,
                   TR("Adds light that bounces off sunlit ground and walls onto shaded corners, characters and walls "
                      "nearby, in its own color. You see it most in the shade and near colorful walls. Only things on "
                      "screen reflect light. Higher settings look smoother.\n"
                      "CPU: none. GPU: low, but high at 4K without an upscaler.",
                      "Adiciona a luz que o chão e as paredes ao sol refletem em cantos na sombra, personagens e "
                      "paredes próximas, com a própria cor. Aparece mais na sombra e perto de paredes coloridas. Só "
                      "o que está na tela reflete luz. Opções mais altas ficam mais lisas.\n"
                      "CPU: nenhum. GPU: baixo, mas alto em 4K sem upscaler."));
    }
}

static void row_ssgi_strength(bool in_game, bool la) {
    (void)in_game, (void)la;
    {
        static const int gp[] = {50, 100, 150, 200, 300};
        const char *gps[] = {"50%", "100%", "150%", "200%", "300%"};
        int gpi = 1;
        for (int i = 0; i < 5; i++) if (gp[i] == g_settings.ssgi_strength) gpi = i;
        if (g_settings.ssgi == 0) opt_disable_next();
        if (opt_choice(TR("Indirect light strength", "Intensidade da luz indireta"), &gpi, gps, 5, 1,
                       TR("How strong the light from Indirect light is. 100% is realistic, higher is brighter and more "
                          "colorful.\n"
                          "CPU: none. GPU: none.",
                          "O quão forte é a luz da Luz indireta. 100% é realista, mais alto é mais claro e "
                          "colorido.\n"
                          "CPU: nenhum. GPU: nenhum.")))
            g_settings.ssgi_strength = gp[gpi];
    }
}

static void rows_water(bool in_game, bool la) {
    (void)in_game, (void)la;
    opt_toggle(TR("Water reflections", "Reflexos na água"), &g_settings.water_ssr, false,  // (vulkan/exec.c water_apply)
               TR("Fountains, ponds and the sea mirror the buildings, characters and sky around them, with gentle "
                  "moving ripples. You see it most when looking across the water at a low angle. Where the picture has "
                  "nothing to mirror, the game's own sky reflection shows.",
                  "Fontes, lagos e o mar refletem os prédios, os personagens e o céu ao redor, com ondulações "
                  "suaves. Aparece mais quando você olha a água de um ângulo baixo. Onde a imagem não tem o que "
                  "refletir, aparece o reflexo do céu do próprio jogo."));
    {   // (vulkan/exec.c water_mode)
        const char *wms[3] = {TR("Screen search", "Busca na tela"), TR("Mirrored picture", "Imagem espelhada"),
                              TR("Mirrored scene", "Cena espelhada")};
        if (!g_settings.water_ssr) opt_disable_next();
        opt_choice(TR("Reflection method", "Método de reflexo"), &g_settings.water_mode, wms, 3, 0,
                   TR("How Water reflections are made. Screen search: the normal choice. Mirrored picture: sharper and "
                      "steadier, but it only shows what is on screen. Mirrored scene: also shows the undersides of "
                      "bridges and the backs of things, but lamps light it less. It is the heaviest, because it draws "
                      "the scene twice while water is in view.",
                      "Como os Reflexos na água são feitos. Busca na tela: a escolha normal. Imagem espelhada: mais "
                      "nítida e estável, mas só mostra o que está na tela. Cena espelhada: mostra também a parte de "
                      "baixo das pontes e o lado de trás das coisas, mas os postes a iluminam menos. É a mais "
                      "pesada, porque desenha a cena duas vezes enquanto há água à vista."));
    }
    // (the same pass as the reflections: vulkan/exec.c water_apply_pending, shaders.c water_ssr.frag)
    opt_toggle(TR("Water depth", "Profundidade da água"), &g_settings.water_depth, false,
               TR("Deep water looks darker and bluer, while shallow water at the edges stays clear. Try it if pools and "
                  "rivers look flat.",
                  "A água funda fica mais escura e azulada, e a água rasa das bordas continua clara. Experimente se "
                  "lagos e rios parecerem sem profundidade."));
    opt_toggle(TR("Water caustics", "Cáusticas na água"), &g_settings.water_caustics, false,
               TR("Shows moving patterns of sunlight on the floor under the water, as the ripples bend the light. They "
                  "are brightest in shallow, well-lit water.",
                  "Mostra desenhos de luz do sol em movimento no fundo da água, conforme as ondulações desviam a "
                  "luz. São mais fortes em água rasa e bem iluminada."));
    {   // (vulkan/exec.c floor_before)
        const char *fs[FLOOR_N] = {"Auto", TR("Low", "Baixo"), TR("High", "Alto"), TR("Full", "Máximo")};
        opt_choice(TR("Underwater detail", "Detalhe debaixo d'água"), &g_settings.water_floor, fs, FLOOR_N, 0,
                   TR("How sharp the floor under the water looks. Low: as on the Switch, a quarter of the picture's "
                      "resolution. High: half of it. Full: all of it. Auto: High where the game draws up to 1200 lines (Render "
                      "scale and Upscaling count), Low above that and with the other water options off. The Graphics presets leave it alone.\n"
                      "CPU: none. GPU: low, medium on Full at 4K.",
                      "O quão nítido o fundo aparece debaixo da água. Baixo: como no Switch, um quarto da resolução da "
                      "imagem. Alto: metade dela. Máximo: toda. Auto: Alto quando o jogo desenha até 1200 linhas (a Escala de "
                      "renderização e o Upscaling contam), Baixo acima disso e com as outras opções de água desligadas. As predefinições gráficas não mexem nela.\n"
                      "CPU: nenhum. GPU: baixo, médio no Máximo em 4K."));
    }
    opt_toggle(TR("Vivid water", "Água vívida"), &g_settings.water_vivid, false,
               TR("Makes water a little more turquoise and slightly glowing, so it stays easy to see in dark places. "
                  "This is a stylized look. Off: the game's own colors.",
                  "Deixa a água um pouco mais turquesa e levemente brilhante, para continuar fácil de ver em lugares "
                  "escuros. É um visual estilizado. Desligado: as cores do próprio jogo."));
}

static void rows_compat(bool in_game, bool la) {
    (void)in_game, (void)la;
#ifndef __APPLE__
    {   // F1 > Rendering > Compatibility (settings.h GPU_*): GPU features some drivers fail with; from the next start
        opt_section(TR("Compatibility", "Compatibilidade"));
        const char *aoo[] = {"Auto", TR("On", "Ligado"), TR("Off", "Desligado")};
        static const char *const what[GPU_COMPAT_N][2] = {
            {"Dynamic vertex input", "Vertex input dinâmico"},
            {"CPU / GPU overlap", "Sobreposição CPU / GPU"},
            {"Straight-line shaders", "Shaders em linha reta"},
            {"Skinning mirror", "Espelho do skinning"},
            {"Robust GPU access", "Acesso robusto da GPU"},
            {"Early texture uploads", "Envio antecipado de texturas"},
            {"Prepare shaders at start", "Preparar shaders no início"},
            {"Page tracking outside the window", "Rastreio de páginas fora da janela"}};
        static const char *const does[GPU_COMPAT_N][2] = {
            {N_("Draws 3D models with fewer shaders to build, which raises the FPS. Auto turns it off on AMD cards as a "
             "precaution, where On may raise the FPS, and on Intel's old Windows driver, which draws a black picture "
             "with it."),
             "Desenha os modelos 3D com menos shaders para montar, o que aumenta o FPS. Auto desliga em placas AMD "
             "por precaução, onde Ligado pode aumentar o FPS, e no driver antigo da Intel no Windows, que mostra a "
             "tela preta com isso."},
            {N_("The CPU prepares the next frame while the GPU still draws the current one, which raises the FPS. Auto "
             "turns it on where it is known to work with your graphics card and system. Where Auto leaves it off, On may "
             "still raise the FPS."),
             "A CPU prepara o próximo quadro enquanto a GPU ainda desenha o atual, o que aumenta o FPS. Auto liga "
             "onde se sabe que funciona com a sua placa de vídeo e o seu sistema. Onde Auto deixa desligado, Ligado "
             "ainda pode aumentar o FPS."},
            {N_("Rewrites the game's shaders in a simpler form. Without it, some drivers draw dots over clothes and hair. "
             "Auto turns it on for every GPU."),
             "Reescreve os shaders do jogo de uma forma mais simples. Sem isso, alguns drivers desenham pontos sobre "
             "roupas e cabelos. Auto liga em todas as GPUs."},
            {N_("Keeps the animated shapes of characters in video memory, which raises the FPS. Auto turns it off on AMD "
             "cards as a precaution, where On may raise the FPS. It does nothing with drivers that can't use the game's "
             "memory directly."),
             "Guarda as formas animadas dos personagens na memória de vídeo, o que aumenta o FPS. Auto desliga em "
             "placas AMD por precaução, onde Ligado pode aumentar o FPS. Não faz nada com drivers que não usam a "
             "memória do jogo diretamente."},
            {N_("Keeps the graphics driver from crashing when a shader reads past the end of its data. Auto turns it off "
             "on AMD cards, whose driver crashes with it on.\n"
             "CPU: none. GPU: none."),
             "Evita que o driver de vídeo trave quando um shader lê além do fim dos seus dados. Auto desliga em "
             "placas AMD, cujo driver trava com isso ligado.\n"
             "CPU: nenhum. GPU: nenhum."},
            {N_("Sends textures to the GPU while the game loads them, not when they first appear, so there is less "
             "stutter. Auto turns it on for every GPU.\n"
             "Video memory: about 350 MB more."),
             "Envia as texturas para a GPU enquanto o jogo as carrega, e não quando aparecem pela primeira vez, então "
             "há menos engasgos. Auto liga em todas as GPUs.\n"
             "Memória de vídeo: cerca de 350 MB a mais."},
            {N_("Builds the game's shaders while it starts, for less stutter in play. The first start, and the first after an "
             "update or a new graphics driver, takes several minutes, later ones a second or two. Auto turns it off with AMD's own Vulkan driver, where it led to crashes in battles. On "
             "also keeps them all in RAM on PCs with less than 24 GB, which takes about 2 GB more."),
             "Monta os shaders do jogo enquanto ele inicia, para menos engasgos durante o jogo. O primeiro início, e o "
             "primeiro depois de uma atualização ou de um novo driver de vídeo, leva vários minutos; os seguintes, um "
             "ou dois segundos. Auto desliga com o driver Vulkan da própria AMD, onde levou a travamentos em batalhas. "
             "Ligado também os mantém na RAM em PCs com menos de 24 GB, o que ocupa cerca de 2 GB a mais."},
            {N_("Checks only the parts of the game's memory that changed instead of comparing all of it, which saves CPU "
             "time. Auto turns it on for every GPU."),
             "Verifica só as partes da memória do jogo que mudaram, em vez de comparar tudo, o que poupa a CPU. Auto "
             "liga em todas as GPUs."}};
        for (int i = 0; i < GPU_COMPAT_N; i++) {
            char d[900];
            snprintf(d, sizeof d, "%s\n\n%s", TR(does[i][0], does[i][1]),
                     TR("Leave this on Auto unless the game crashes with a graphics driver error. Then turn the options "
                        "here off one at a time. Needs a game restart.",
                        "Deixe em Auto, a não ser que o jogo trave com um erro do driver de vídeo. Nesse caso, "
                        "desligue as opções daqui uma de cada vez. Precisa reiniciar o jogo."));
            const int a = in_game ? g_gpu_compat_auto[i] : -1;  // (what Auto came to on this GPU, this session)
            aoo[0] = a < 0 ? "Auto" : a ? TR("Auto (on)", "Auto (ligado)") : TR("Auto (off)", "Auto (desligado)");
            opt_choice(TR(what[i][0], what[i][1]), &g_settings.gpu_compat[i], aoo, 3, GPU_AUTO, d);
        }
    }
#endif

}

static void rows_la(bool in_game, bool la) {
    (void)in_game, (void)la;
    if (la) {
        opt_section("Game");
        opt_toggle("Remove blur", &g_settings.blur_removal, false,
                   "Turns off the tilt-shift blur at the top and bottom of the screen.");
        opt_toggle("Hide Hero Mode icon", &g_settings.hide_hero_icon, false,
                   "Hides the Hero Mode emblem in the corner of the screen while playing a Hero Mode file.");
    }
}

// The video settings in three pages, as a PC game has them: the screen and how fast it is filled, what the picture
// looks like, and what is only for tuning or a driver's trouble. (Link's Awakening: all of it on one.)
static void page_display(bool in_game, bool la) {
    if (!la) row_recommended();
    opt_section(TR("Screen", "Tela"));
    row_gpu(in_game, la);
    row_fullscreen(in_game, la);
    row_resolution(in_game, la);
    row_aspect(in_game, la);
    row_hud_position(in_game, la);
    row_vsync(in_game, la);
    row_render_scale(in_game, la);
    rows_upscaling(in_game, la);
    row_upscaling_quality(in_game, la);
    rows_frame_gen(in_game, la);
    row_reflex(in_game, la);
    row_anti_lag(in_game, la);
    row_frame_rate(in_game, la);
    rows_old_frame_rate(in_game, la);
    row_background(in_game, la);
    rows_dynamic(in_game, la);
    rows_hdr(in_game, la);
    row_field_of_view(in_game, la);
    row_show_fps(in_game, la);
}
static void page_graphics(bool in_game, bool la) {
    if (!la) row_preset(in_game, la);
    opt_section(TR("World", "Mundo"));
    row_view_distance(in_game, la);
    row_full_detail(in_game, la);
    row_texture_filter(in_game, la);
    row_textures(in_game, la);
    row_clouds(in_game, la);
    opt_section(TR("Light and shadows", "Luz e sombras"));
    row_shadow_res(in_game, la);
    rows_shadow_kind(in_game, la);
    row_ao(in_game, la);
    row_ao_range(in_game, la);
    row_ssgi(in_game, la);
    opt_section(TR("Water", "Água"));
    rows_water(in_game, la);
    opt_section(TR("Picture", "Imagem"));
    row_smaa(in_game, la);
    row_sharpen(in_game, la);
    row_motion_blur(in_game, la);
    rows_game_effects(in_game, la);
}
static void page_advanced(bool in_game, bool la) {
    opt_section(TR("Fine tuning", "Ajuste fino"));
    rows_distance(in_game, la);
    row_shadow_sharp(in_game, la);
    row_ao_strength(in_game, la);
    row_ssgi_strength(in_game, la);
    row_scaling_filter(in_game, la);
#ifndef __APPLE__
    if (g_settings.upscaler == UPSCALE_DLSS || g_settings.taa == TAA_DLAA) dlss_model_choice();
#endif
    row_smooth_anim(in_game, la);
    opt_section(TR("HD texture pack", "Pacote de texturas HD"));
    rows_hd_pack(in_game, la);
    rows_compat(in_game, la);
}
static void tab_video(int page, bool in_game) {
    const bool la = g_game_is_la && menu_la_tabs;
    static const char *const id[] = {"##video", "##graphics", "##advanced"};
    opt_begin(id[page], ImGui::GetFontSize() / 34);
    if (page == 0 || la) page_display(in_game, la);
    if (page == 1 || la) page_graphics(in_game, la);
    if (page == 2 || la) page_advanced(in_game, la);
    if (la) rows_la(in_game, la);
    opt_end();
}

extern "C" bool cosmetics_seed_on(void);  // runtime/cosmetics_seed.c

// Cosmetics: tunic / heart colours, live (runtime/nvn/texpatch.c), and recolours by draw (runtime/nvn/recolour*.c);
// a seed made with "Random cosmetics" fills the rows left on Default (shown as "Seed: <colour>")
static void tab_cosmetics(void) {
    opt_begin("##cosmetics", ImGui::GetFontSize() / 34);
    CosColour *rows[] = {&g_settings.tunic, &g_settings.hearts, &g_settings.hair, &g_settings.skin, &g_settings.shield,
                         &g_settings.leaves, &g_settings.grass, &g_settings.sand};
    if (opt_button("Randomize all", "Every color below gets a random color."))
        for (CosColour *c : rows) c->pick = 1 + rand() % (COL_RANDOM - 1);  // (a named colour: shown as what it is)
    if (opt_button("Default all", "Everything on this page back to the game's own look.")) {
        for (CosColour *c : rows) c->pick = COL_DEFAULT;
        g_settings.enemy_colours = 0;
        g_settings.screen_filter = 0;
    }
    opt_section("Colors");
    opt_colour("Tunic color", &g_settings.tunic, COL_SLOT_TUNIC,
               "Link's tunic color. Default: the game's own (or the randomizer seed's).");
    opt_colour("Heart color", &g_settings.hearts, COL_SLOT_HEARTS, "The color of the hearts on the HUD.");
    opt_colour("Hair color", &g_settings.hair, COL_SLOT_HAIR, "Link's hair color.");
    opt_colour("Body color", &g_settings.skin, COL_SLOT_SKIN, "Link's body color.");  // (larecomp.ini: skin)
    opt_colour("Shield color", &g_settings.shield, COL_SLOT_SHIELD, "The color of Link's shield.");
    opt_section("Overworld");
    {   // Season: fills Leaves, Grass and Sand at once (palette: Orange 2, Gold 3, Pink 9, White 10); "Mixed" when
        // they match none
        static const char *const names[] = {"Spring", "Autumn", "Winter", "Cherry blossom", "Mixed"};
        static const int preset[4][3] = {{COL_DEFAULT, COL_DEFAULT, COL_DEFAULT}, {2, 3, 3}, {10, 10, 10},
                                         {9, COL_DEFAULT, COL_DEFAULT}};
        int cur = 4;  // (as shown: a row on Default shows the seed's colour, if it has its own)
        for (int i = 0; i < 4; i++)
            if (col_pick(&g_settings.leaves, COL_SLOT_LEAVES) == preset[i][0] &&
                col_pick(&g_settings.grass, COL_SLOT_GRASS) == preset[i][1] &&
                col_pick(&g_settings.sand, COL_SLOT_SAND) == preset[i][2])
                cur = i;
        int v = cur;
        if (opt_choice("Season", &v, names, 5, 0, "Sets the leaves, grass and sand colors below.") && v != cur) {
            if (v == 4) v = cur == 0 ? 3 : 0;  // (Mixed is never chosen: past the ends, back round)
            g_settings.leaves.pick = preset[v][0];
            g_settings.grass.pick = preset[v][1];
            g_settings.sand.pick = preset[v][2];
        }
    }
    opt_colour("Leaves color", &g_settings.leaves, COL_SLOT_LEAVES, "The overworld's tree leaves and bushes.");
    opt_colour("Grass color", &g_settings.grass, COL_SLOT_GRASS, "The overworld's grass.");
    opt_colour("Sand color", &g_settings.sand, COL_SLOT_SAND, "The beaches, the desert and the sandy south.");
    opt_section("Enemies");
    {   // (Off in a seed with its own cosmetics: "Seed", its enemies are per seed)
        const char *modes[N_ENEMY_COLOUR_MODES];
        for (int i = 0; i < N_ENEMY_COLOUR_MODES; i++) modes[i] = g_enemy_colour_modes[i];
        if (cosmetics_seed_on()) modes[0] = "Seed";
        opt_choice("Enemy colors", &g_settings.enemy_colours, modes, N_ENEMY_COLOUR_MODES, 0,
                   "Each kind of enemy in another color. Enemies whose color shows their strength or type keep theirs.");
    }
    opt_section("Screen");
    opt_choice("Screen filter", &g_settings.screen_filter, g_screen_filters, N_SCREEN_FILTERS, 0,
               "A filter over the whole picture, the HUD included.");
    opt_end();
}

static void tab_audio(void) {
    opt_begin("##audio", ImGui::GetFontSize() / 34);
    opt_section(TR("Sound", "Som"));
    float pct = roundf(g_settings.volume * 100);
    if (opt_slider(TR("Volume", "Volume"), &pct, 0, 200, 5, 100, "%g%%",
                   TR("How loud the game is. 100% is the game's own level. You can go up to 200%.",
                      "O volume do jogo. 100% é o nível do próprio jogo. Dá para ir até 200%.")))
        g_settings.volume = pct / 100.0f;
    if (menu_la_tabs)  // (Link's Awakening's sound engine: nothing for Pokémon Z-A)
        opt_toggle(TR("Room reverb", "Eco dos ambientes"), &g_settings.reverb, true,
               TR("The echo you hear in caves, buildings and big rooms.",
                  "O eco que você ouve em cavernas, prédios e salas grandes."));
    opt_toggle(TR("Movie audio", "Som dos vídeos"), &g_settings.movie_audio, true,
               TR("The sound of the game's videos. A change counts from the next video on.",
                  "O som dos vídeos do jogo. Uma mudança vale a partir do próximo vídeo."));
    opt_end();
}

// Quit: back to the start screen (in game: the game reboots to it) or out to the desktop. Each asks first (progress
// since the last save is lost); B / Esc or Cancel backs out.
extern "C" void rt_request_reboot(int kind);  // runtime/main.c (RT_REBOOT_TITLE = 2: the start screen)
static void tab_quit(float scale, bool in_game) {
    static int ask;  // 0: the two choices; 1: start screen?; 2: desktop?
    if (ask && (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) || ImGui::IsKeyPressed(ImGuiKey_Escape, false)))
        ask = 0;
    const char *lost = in_game ? TR("\n\nProgress since your last save is lost.", "\n\nO progresso desde o último save se perde.") : "";
    char d1[300], d2[300];
    snprintf(d1, sizeof d1, "%s%s", TR("Leaves the game and goes back to the ZA Recomp start screen.",
                                       "Sai do jogo e volta para a tela inicial do ZA Recomp."), lost);
    snprintf(d2, sizeof d2, "%s%s", TR("Closes ZA Recomp.", "Fecha o ZA Recomp."), lost);
    // (the controller's cursor: on Cancel when asked, the answer one Down away, then back to the choice)
    static int asked;
    static double asked_at;
    if (ask != asked) {
        if (ImGui::GetCurrentContext()->NavCursorVisible) opt_focus_row(ask ? 0 : asked - 1);
        else opt_lost_row(ask ? 0 : asked - 1);
        asked = ask, asked_at = ImGui::GetTime();
    }
    opt_begin("##quit", scale);
    opt_section(TR("Quit", "Sair"));
    if (!ask) {
        if (!in_game) opt_disable_next();  // (already on it)
        if (opt_action(TR("Quit to Start Screen", "Sair para a tela inicial"), "",
                       in_game ? d1 : TR("You are already on the start screen.", "Você já está na tela inicial."))) ask = 1;
        if (opt_action(TR("Quit to Desktop", "Sair para a área de trabalho"), "", d2)) ask = 2;
    } else {
        const int was = ask;
        if (opt_action(TR("Cancel", "Cancelar"), "", TR("Goes back without quitting.", "Volta sem sair."))) ask = 0;
        // (not from the second click of a double click on the row that asked)
        if (opt_action(was == 1 ? TR("Yes, quit to Start Screen", "Sim, sair para a tela inicial")
                                : TR("Yes, quit to Desktop", "Sim, sair para a área de trabalho"), "", was == 1 ? d1 : d2) &&
            ImGui::GetTime() - asked_at > 0.4) {
            settings_save();
            rs_take(&g_rs);  // (leaving the game: what's set now applies at the next Play - nothing to ask)
            if (was == 1) {
                rt_request_reboot(2);
                set_open(false);
            } else {
                SDL_Event q = {};
                q.type = SDL_EVENT_QUIT;
                SDL_PushEvent(&q);
            }
            ask = 0;
        }
    }
    opt_end();
}

// Pokémon Z-A's Game page: its text language, and how to reach this menu
// F1 > Online (experimental, runtime/services/net.c): link trades and battles with a friend over the internet. Each
// player copies their connection code, sends it (WhatsApp, Discord...) and pastes the friend's: both games then reach
// each other directly (no server), and Link Play > Nearby Players finds the friend as if on the same network - as
// often as wanted while the game runs.
extern "C" void net_online_open(void);
extern "C" bool net_online_code(char *out, size_t n);
extern "C" int net_online_connect(const char *code);
extern "C" int net_online_status(char *out, size_t n);
extern "C" int net_online_nat(void);
extern "C" bool net_inet_time_synced(void);  // (net_inet.c: network time known - the PCs' clocks don't matter)
static void tab_online(void) {
    static bool opened;
    if (!opened) opened = true, net_online_open();  // (the transport, on a port of its own, and our public address)
    static char note[96];  // what the last paste did
    static uint64_t copied_at, pasted_at;  // pasted_at: the friend's code, for "didn't connect" after 2 minutes
    char code[48] = {0};
    bool have = net_online_code(code, sizeof code);
    char peers[512];
    int live = net_online_status(peers, sizeof peers);
    opt_begin("##online", ImGui::GetFontSize() / 34);
    opt_section(TR("Play with a friend over the internet (test)", "Jogar com um amigo pela internet (teste)"));
    opt_disable_next();  // (a notice: this feature is a test - it may change or go away in a later version)
    opt_action(TR("Test feature", "Recurso em teste"), TR("may change or be removed", "pode mudar ou ser removido"),
               TR("Trades and private battles with a friend over the internet, straight from game to game without a "
                  "server. This is still a test: it may not connect on every network, and it may change or be removed "
                  "in a later version. Your save is not sent anywhere.",
                  "Trocas e batalhas privadas com um amigo pela internet, direto de jogo para jogo, sem servidor. "
                  "Ainda é um teste: pode não conectar em todas as redes, e pode mudar ou ser removido numa versão "
                  "futura. O seu save não é enviado para lugar nenhum."), false);
    bool just_copied = copied_at && SDL_GetTicks() - copied_at < 2500;
    if (!have) opt_disable_next();
    if (opt_action(TR("Your code", "Seu código"), have ? (just_copied ? TR("Copied", "Copiado") : code)
                                                       : TR("Finding your address...", "Descobrindo seu endereço..."),
                   TR("The code your friend needs to connect to you. Press A or click to copy it, then send it. It "
                      "contains your internet address, so share it only with people you play with. It works while the "
                      "game stays open.",
                      "O código que o seu amigo precisa para se conectar a você. Aperte A ou clique para copiar e "
                      "mande para ele. Ele contém o seu endereço de internet, então compartilhe só com quem vai "
                      "jogar com você. Vale enquanto o jogo estiver aberto."), false)) {
        SDL_SetClipboardText(code);
        copied_at = SDL_GetTicks();
    }
    if (opt_action(TR("Paste friend's code", "Colar código do amigo"), note[0] ? note : "",
                   TR("Connects you to your friend. Copy the code they sent you, then choose this to paste it. It only "
                      "works after both of you have pasted each other's code.",
                      "Conecta você ao seu amigo. Copie o código que ele mandou e escolha esta opção para colar. Só "
                      "funciona depois que os dois colarem o código um do outro."), false)) {
        char *clip = SDL_GetClipboardText();
        int r = clip ? net_online_connect(clip) : 0;
        if (r > 0) pasted_at = SDL_GetTicks();
        snprintf(note, sizeof note, "%s", r > 0 ? TR("Connecting...", "Conectando...")
                                          : r < 0 ? TR("That is your own code", "Esse é o seu próprio código")
                                                  : TR("No code in the clipboard", "Nenhum código copiado"));
        SDL_free(clip);
    }
    // Not connected 2 minutes after the friend's code (hole punching tries once a minute, and the friend may
    // paste later: net_inet_punch): say why when we know it (this PC's NAT gives a new port per
    // destination - the address in our code is useless to the friend), and what works anyway - a virtual LAN (Radmin
    // VPN, ZeroTier, Hamachi): the two games then find each other as on one network, no codes needed
    bool failed = !live && pasted_at && SDL_GetTicks() - pasted_at > 120000;
    int nat = net_online_nat();
    char st[64];
    if (live) snprintf(st, sizeof st, TR("Connected (%d)", "Conectado (%d)"), live);
    else if (failed) snprintf(st, sizeof st, "%s", TR("Didn't connect", "Não conectou"));
    else snprintf(st, sizeof st, "%s", pasted_at ? TR("Waiting for your friend", "Esperando o seu amigo") : "-");
    const char *vpn_en = N_("Radmin VPN, ZeroTier or Hamachi work: both install the same one and join the same network. "
                         "Link Play > Nearby Players then finds your friend as if you were in the same place, with no "
                         "codes.");
    const char *vpn_pt = "Radmin VPN, ZeroTier ou Hamachi servem: os dois instalam o mesmo e entram na mesma rede. O "
                         "Link Play > Nearby Players então acha o seu amigo como se vocês estivessem no mesmo lugar, "
                         "sem códigos.";
    char why[640];
    if (live)
        snprintf(why, sizeof why, "%s", TR("Connected. Now both of you open Link Play > Nearby Players in the game "
                                           "(Link Trade or Private Battles) and use the same link code or room.",
                                           "Conectado. Agora os dois abrem Link Play > Nearby Players no jogo (Link "
                                           "Trade ou Private Battles) e usam o mesmo código de troca ou sala."));
    else if (failed && nat == 2)
        snprintf(why, sizeof why, TR("Your internet connection uses a different port for each destination (a "
                                     "\"symmetric\" NAT, common on mobile data), so your friend can't reach the address "
                                     "in your code. Try another connection, such as home Wi-Fi, or a virtual network. %s",
                                     "A sua conexão usa uma porta diferente para cada destino (NAT \"simétrico\", "
                                     "comum em dados móveis), então o seu amigo não consegue chegar ao endereço do "
                                     "seu código. Tente outra conexão, como o Wi-Fi de casa, ou uma rede virtual. %s"),
                 TR(vpn_en, vpn_pt));
    else if (failed && net_inet_time_synced())  // (network time: the PCs' clocks don't matter)
        snprintf(why, sizeof why, TR("Check that both of you pasted each other's code. The codes change when the game "
                                     "restarts. If it still doesn't connect, one of your networks blocks direct "
                                     "connections, and you need a virtual network. %s",
                                     "Confiram se os dois colaram o código um do outro. Os códigos mudam quando o "
                                     "jogo reinicia. Se ainda não conectar, a rede de um de vocês bloqueia conexões "
                                     "diretas, e vocês precisam de uma rede virtual. %s"),
                 TR(vpn_en, vpn_pt));
    else if (failed)
        snprintf(why, sizeof why, TR("Check that both of you pasted each other's code (the codes change when the game "
                                     "restarts) and that both PCs show the right time, to the second (Windows: Sync "
                                     "now). If it still doesn't connect, one of your networks blocks direct "
                                     "connections, and you need a virtual network. %s",
                                     "Confiram se os dois colaram o código um do outro (os códigos mudam quando o "
                                     "jogo reinicia) e se os dois PCs estão com a hora certa, até nos segundos "
                                     "(Windows: Sincronizar agora). Se ainda não conectar, a rede de um de vocês "
                                     "bloqueia conexões diretas, e vocês precisam de uma rede virtual. %s"),
                 TR(vpn_en, vpn_pt));
    else
        snprintf(why, sizeof why, "%s", TR("Shows whether you are connected. Once both codes are pasted, this changes "
                                           "to Connected, usually within a minute.",
                                           "Mostra se você está conectado. Com os dois códigos colados, aqui aparece "
                                           "Conectado, normalmente em até um minuto."));
    opt_disable_next();
    opt_action(TR("Status", "Situação"), st, why, false);
    (void)peers;
    // Mystery Gift without Nintendo's servers (runtime/services/bcat.c, mystery_gift_cards.c, hle/mystery_gift.c)
    opt_section(TR("Mystery Gift", "Presente Misterioso"));
    if (mystery_gift_support() == 0) {  // (#316: a version whose login step isn't found would crash there)
        opt_disable_next();
        bool off = false;
        opt_toggle(TR("Get via Internet", "Receber pela internet"), &off, false,
                   TR("Lets you receive Mystery Gifts without Nintendo's servers. Not available for this version of the "
                      "game yet.",
                      "Permite receber Presentes Misteriosos sem os servidores da Nintendo. Ainda não disponível "
                      "nesta versão do jogo."));
    } else {
        opt_toggle(TR("Get via Internet", "Receber pela internet"), &g_settings.mystery_gift, false,
                   TR("Lets you receive Mystery Gifts, past and present, without Nintendo's servers. In the game, open "
                      "Link Play > Mystery Gift > Get via Internet. The gifts come from Project Pokémon's EventsGallery "
                      "and are saved on this PC (cache/mystery_gift). Nothing is sent to Nintendo. Off: the game sees "
                      "no internet connection.",
                      "Permite receber Presentes Misteriosos, antigos e atuais, sem os servidores da Nintendo. No "
                      "jogo, abra Link Play > Mystery Gift > Get via Internet (Presente Misterioso > Receber pela "
                      "internet). Os presentes vêm do EventsGallery do Project Pokémon e ficam salvos neste PC "
                      "(cache/mystery_gift). Nada é enviado para a Nintendo. Desligado: o jogo não vê conexão com a "
                      "internet."));
    }
    opt_end();
}

// Content the console only hands out through Nintendo's servers, made available in the game itself
// (tools/za/content_mod.py on the player's own files: runtime/ui/launcher.mm launcher_content_kick, runtime/services/fs.c)
static void tab_content(bool in_game) {
    opt_begin("##content", ImGui::GetFontSize() / 34);
    bool stones = g_settings.content_stones, trade = g_settings.content_trade;
    opt_section(TR("Online-only content", "Conteúdo só online"));
    opt_toggle(TR("Ranked Mega Stones in the shop", "Megapedras das ranqueadas na loja"), &g_settings.content_stones, false,
               TR("Sells seven Mega Stones in Quasartico Inc.'s Mega Shard exchange, for 360 Mega Shards each: "
                  "Greninjite, Delphoxite, Chesnaughtite, Baxcalibrite, Sceptilite, Swampertite and Blazikenite. "
                  "Normally they are only Ranked Battle rewards, which need Nintendo's servers. Made from your own game "
                  "files. Needs a game restart.",
                  "Vende sete Megapedras na troca de Megafragmentos da Quasartico Inc., por 360 Megafragmentos cada: "
                  "Greninjite, Delphoxite, Chesnaughtite, Baxcalibrite, Sceptilite, Swampertite e Blazikenite. "
                  "Normalmente elas são só recompensas das Batalhas Ranqueadas, que precisam dos servidores da "
                  "Nintendo. Feito a partir dos seus arquivos do jogo. Precisa reiniciar o jogo."));
    opt_toggle(TR("Trade evolutions without trading", "Evoluções por troca sem trocar"), &g_settings.content_trade, false,
               TR("Lets Pokémon that evolve by trading evolve without a trade. Kadabra, Haunter, Machoke and others do "
                  "so at level 40. Those that need an item, such as Onix with a Metal Coat, do so while holding it. "
                  "Inkay, which needs the console upside down, does so at level 30. Trading still works. Follows the "
                  "\"No More Trade Evolutions\" mod. Made from your own game files. Needs a game restart.",
                  "Permite que Pokémon que evoluem por troca evoluam sem trocar. Kadabra, Haunter, Machoke e outros "
                  "evoluem no nível 40. Os que precisam de um item, como Onix com Revestimento Metálico, evoluem "
                  "segurando o item. Inkay, que precisa do console de cabeça para baixo, evolui no nível 30. A troca "
                  "continua funcionando. Segue o mod \"No More Trade Evolutions\". Feito a partir dos seus arquivos "
                  "do jogo. Precisa reiniciar o jogo."));
    if (stones != g_settings.content_stones || trade != g_settings.content_trade) settings_save(), launcher_content_kick();
    int st = launcher_content_state();
    if ((g_settings.content_stones || g_settings.content_trade) && st == 1)
        opt_note(TR("Preparing...", "Preparando..."));
    else if ((g_settings.content_stones || g_settings.content_trade) && st == 2 && in_game && !g_content_on)
        opt_note(TR("Ready. Needs a game restart.", "Pronto. Precisa reiniciar o jogo."));
    opt_end();
}

static void tab_game(void) {
    opt_begin("##game", ImGui::GetFontSize() / 34);
    opt_section(TR("Game", "Jogo"));  // (its button icons: the Controls tab, with the rest of the controller)
    {   // what the game is told the console's language is: its text follows this (runtime/settings.c)
        char autol[64];
        snprintf(autol, sizeof autol, "Auto (%s)", settings_language_name());
        const char *names[N_LANGUAGES];
        names[0] = autol;
        for (int i = 1; i < N_LANGUAGES; i++) names[i] = g_language_names[i];
        opt_choice(TR("Game language", "Idioma do jogo"), &g_settings.language, names, N_LANGUAGES, LANG_AUTO,
                   TR("The language of the game's text. To apply a change, choose Quit > Quit to Start Screen, then "
                      "Play. Translation mods, such as one for Brazilian Portuguese, go in Mods on the start screen.",
                      "O idioma dos textos do jogo. Para aplicar uma mudança, escolha Sair > Sair para a tela "
                      "inicial e depois Jogar. Mods de tradução, como o PT-BR, vão em Mods na tela inicial."));
    }
    if (bugrec_active()) {  // (recording for a bug report, runtime/bugrec.c: F8's mark for controller players)
        opt_section(TR("Bug report", "Relatar um bug"));
        if (opt_button(TR("Mark the bug now", "Marcar o bug agora"),
                       TR("Marks this moment in the recording (F8 does the same). Then close the game: the zip is in "
                          "the bug-reports folder.",
                          "Marca este momento na gravação (F8 faz o mesmo). Depois feche o jogo: o zip fica na pasta "
                          "bug-reports.")))
            bugrec_mark();
    }
    opt_section(TR("This menu", "Este menu"));
    opt_button(TR("Shortcuts", "Atalhos"),
               TR("Open / close: F1, Esc, the controller's Home / Xbox / PlayStation button, or Back + Start.\n"
                  "Change tabs: L / R (Q / E). Back: B (Esc).\nFullscreen: F11 or Alt+Enter.",
                  "Abrir / fechar: F1, Esc, o botão Home / Xbox / PlayStation do controle, ou Back + Start.\n"
                  "Trocar de aba: L / R (Q / E). Voltar: B (Esc).\nTela cheia: F11 ou Alt+Enter."));
    opt_end();
}

extern "C" bool inventory_overlay_wanted(void);
extern "C" bool tracker_overlay_wanted(void);
extern "C" bool tracker_dungeon_wanted(void);
extern "C" void tracker_dungeon_draw(ImVec2 display, ImFont *font);
extern "C" void tracker_overlay_draw(ImVec2 display, ImFont *font);
extern "C" bool chaos_overlay_wanted(void);
extern "C" void chaos_overlay_draw(ImVec2 display, ImFont *font);
extern "C" void inventory_overlay_draw(ImVec2 display, ImFont *font);
extern "C" bool race_overlay_wanted(void);
extern "C" void race_overlay_draw(ImVec2 display, ImFont *font, float scale);
extern "C" bool pickup_flyin_wanted(void);  // (silent pickups: pickup_flyin.mm)
extern "C" void pickup_flyin_draw(ImVec2 display, ImFont *font, float scale);
extern "C" bool race_overlay_key(char *out, size_t cap);

// ---- reusing the overlay's last drawing (LARECOMP_OVERLAY_CACHE=0: off, a new ImGui frame every present as before)
// While only the FPS counter and / or the run timer are up (no menu, no input, nothing interactive or animated), the
// overlay draws the same thing frame after frame: ImGui's NewFrame + layout + Render then run for nothing on the
// render thread. Their drawing is described by a key (the text shown, the window size); while it stays the same, the
// last frame's draw data (ImGui keeps it until the next NewFrame) is drawn again. Only after three frames in a row
// built with that key: an auto-sized window (the FPS counter) settles over the frames after its text changes.
// The FPS counter then shows the same average as ImGui's io.Framerate (the last 60 frame times), sampled twice a
// second instead of every frame.
static int g_ov_cache = -1;
static char g_ov_key[256];
static bool g_ov_drawn;  // (the last menu_render drew something: menu_render_again)
static int g_ov_same;  // frames built in a row with g_ov_key
static float g_fps_dt[60];
static int g_fps_n, g_fps_i;
static double g_fps_sum, g_fps_shown, g_fps_at;
static void fps_note(double now, float dt) {
    if (g_fps_n == 60) g_fps_sum -= g_fps_dt[g_fps_i];
    else g_fps_n++;
    g_fps_dt[g_fps_i] = dt;
    g_fps_sum += dt;
    g_fps_i = (g_fps_i + 1) % 60;
    if (now - g_fps_at >= 0.5 || now < g_fps_at) {
        g_fps_at = now;
        g_fps_shown = g_fps_sum > 0 ? g_fps_n / g_fps_sum : 0;
    }
}

// What limits the frame rate (nvn/limited.c); "-" while it isn't known
static const char *limit_text(int l) {
    switch (l) {
    case LIMIT_FRAMES: return TR("Frame limit", "Limite de quadros");
    case LIMIT_VSYNC: return "V-Sync";
    case LIMIT_DISPLAY: return TR("Display", "Tela");
    case LIMIT_OUTSIDE: return TR("Another limiter", "Outro limitador");
    case LIMIT_GPU: case LIMIT_GPU_POWER: return TR("Graphics card", "Placa de vídeo");
    case LIMIT_POWER: return TR("Power limit", "Limite de energia");
    case LIMIT_DRAW: return TR("CPU (drawing)", "CPU (desenho)");
    case LIMIT_CPU: return "CPU";
    case LIMIT_BOTH: return TR("CPU and GPU", "CPU e GPU");
    case LIMIT_SHADERS: return "Shaders";
    default: return "-";
    }
}
// The FPS counter's lines: a label and its value, and the widest value there can be. The box has one size for all values, and
// a line stays with "-" while there is nothing to say: it must not grow and shrink while playing.
typedef struct { const char *label; char value[32]; const char *widest; } FpsLine;
static int fps_lines(FpsLine out[4]) {
    double game = g_ov_cache ? g_fps_shown : (double)ImGui::GetIO().Framerate, own = 0, shown = 0;
    int n = 0;
#ifndef __APPLE__
    vk_fg_rates(&own, &shown);
    const bool fg = vk_fg_n() > 1;  // (frame generation: the game's own frames, then all that are shown)
#else
    const bool fg = false;
#endif
    out[n].label = "FPS", out[n].widest = "0000";
    snprintf(out[n++].value, sizeof out->value, "%.0f", own > 0 ? own : game);
    if (fg) {
        out[n].label = TR("Shown", "Exibidos"), out[n].widest = "0000";
        snprintf(out[n++].value, sizeof out->value, shown > 0 ? "%.0f" : "-", shown);
    }
    if (const double share = output_scale_dynamic_share(); share > 0) {
        out[n].label = TR("Drawn at", "Desenhado em"), out[n].widest = "100%";
        snprintf(out[n++].value, sizeof out->value, "%.0f%%", share * 100);
    }
    if (g_settings.show_fps == 2) {
        out[n].label = TR("Limited by", "Limitado por"), out[n].widest = NULL;  // (any of limit_text's)
        snprintf(out[n++].value, sizeof out->value, "%s", limit_text(limited_by()));
    }
    return n;
}
static void fps_draw(void) {
    FpsLine l[4];
    const int n = fps_lines(l);
    float label = 0, value = 0;
    for (int i = 0; i < n; i++) label = ImMax(label, ImGui::CalcTextSize(l[i].label).x), value = ImMax(value, ImGui::CalcTextSize(l[i].widest ? l[i].widest : "").x);
    for (int k = 0; !l[n - 1].widest && k <= LIMIT_SHADERS; k++) value = ImMax(value, ImGui::CalcTextSize(limit_text(k)).x);
    const float x = ImGui::GetCursorPosX(), end = x + label + ImGui::GetFontSize() + value;
    for (int i = 0; i < n; i++) {
        ImGui::TextColored(ImVec4(0.75f, 0.8f, 0.85f, 1), "%s", l[i].label);
        ImGui::SameLine(end - ImGui::CalcTextSize(l[i].value).x);
        ImGui::TextUnformatted(l[i].value);
    }
    ImGui::SameLine(end), ImGui::Dummy(ImVec2(0, 0));  // (the window's width: end, whatever the values)
}

// Reboot (runtime/main.c): the game is gone - menu and name dialog close; the ImGui context stays.
RT_ON_RESET(menu_reset) {
    g_rs_taken = g_rs_applied = g_rs_ask = false;  // (a new session: its own start values, taken at the next F1)
    set_open(false);
    g_kbd = 0;
    osk_cancel();
    pthread_mutex_lock(&q_lock);
    q_events.clear();
    pthread_mutex_unlock(&q_lock);
}

// #385: the name entry's on-screen keyboard (a controller connected) opens with the cursor on its "A" key; since #374
// Enter reaches ImGui (it confirms there), and ImGui's keyboard navigation pressed the key under the cursor with it:
// "Talos" + Enter became "TalosA" (Space too). While the on-screen keyboard is up, keys are text and Enter / Esc only
// confirm / cancel, as in osk_draw: keyboard navigation off, given back when it closes.
static bool g_kbd_nav_off;
static void kbd_nav_keyboard(ImGuiIO &io, bool off) {
    if (off && !g_kbd_nav_off && (io.ConfigFlags & ImGuiConfigFlags_NavEnableKeyboard))
        io.ConfigFlags &= ~ImGuiConfigFlags_NavEnableKeyboard, g_kbd_nav_off = true;
    else if (!off && g_kbd_nav_off)
        io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard, g_kbd_nav_off = false;
}

static void keyboard_draw(ImGuiIO &io, float scale) {
    ImGui::GetBackgroundDrawList()->AddRectFilled(ImVec2(0, 0), io.DisplaySize, IM_COL32(0, 0, 0, 120));
    float w = fminf(io.DisplaySize.x * 0.9f, 1100 * scale);
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(w, 0), ImGuiCond_Always);
    ImGui::Begin("##kbd", NULL, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                                    ImGuiWindowFlags_AlwaysAutoResize);
    ImGui::PushFont(g_font_big);
    ImGui::TextColored(ImVec4(0.95f, 0.71f, 0.27f, 1), "%s", TR("Enter your name", "Digite seu nome"));
    ImGui::PopFont();
    static unsigned drawn_sequence;
    static bool was_pad;
    const unsigned sequence = g_kbd_sequence.load();
    // LARECOMP_KBD_KEYBOARD=1: type with the physical keyboard even while a pad is connected.
    // A connected controller gets the on-screen keyboard even when the last event was a key (#242: Steam Input sends
    // a pad's presses as keys, and the field then ignored the pad); the on-screen keyboard takes typed text too
    // (osk.mm), so a player typing on the keyboard loses nothing. LARECOMP_KBD_KEYBOARD=1: the plain field always.
    bool pad = !getenv("LARECOMP_KBD_KEYBOARD") && (g_last_pad.load() || SDL_HasGamepad()),
         appearing = sequence != drawn_sequence || pad != was_pad;
    drawn_sequence = sequence, was_pad = pad;
    kbd_nav_keyboard(io, pad);
    // A new prompt needs a fresh field even if it opens before an idle frame.
    ImGui::PushID((int)sequence);
    const bool escape = ImGui::IsKeyPressed(ImGuiKey_Escape, false);
    int answer;
    if (!pad) {  // keyboard: type straight into the field
        const bool confirm_key = ImGui::IsKeyPressed(ImGuiKey_Enter, false) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false);
        if (appearing || !ImGui::IsAnyItemActive()) ImGui::SetKeyboardFocusHere();
        ImGui::SetNextItemWidth(-1);
        ImGui::PushFont(g_font_big);
        // Enter is only a request to confirm. Keep focus for further edits if validation fails.
        const bool keep_active = io.ConfigInputTextEnterKeepActive;
        io.ConfigInputTextEnterKeepActive = true;
        const bool entered = ImGui::InputText("##name", g_kbd_text,
                            (size_t)(g_kbd_max * 4 + 1 < (int)sizeof g_kbd_text ? g_kbd_max * 4 + 1 : sizeof g_kbd_text),
                            ImGuiInputTextFlags_CallbackCharFilter | ImGuiInputTextFlags_EnterReturnsTrue,
                            [](ImGuiInputTextCallbackData *d) -> int { return d->EventChar < 0x20 ? 1 : 0; });
        io.ConfigInputTextEnterKeepActive = keep_active;
        if (entered) {
            // ImGui selects the text on Enter when it keeps the field active.
            if (ImGuiInputTextState *field = ImGui::GetInputTextState(ImGui::GetItemID()))
                field->ClearSelection();
        }
        answer = (entered && confirm_key) || ImGui::IsKeyPressed(ImGuiKey_GamepadStart, false);
        ImGui::PopFont();
    } else {  // controller: on-screen keyboard (osk.mm, shared with our menus' text fields)
        answer = osk_keys(g_kbd_text, sizeof g_kbd_text, g_kbd_max, appearing, scale, g_font_big);
    }

    const int units = kbd_cut(g_kbd_text, g_kbd_max);
    if (!pad)
        ImGui::TextDisabled(TR("Enter  confirm      Esc  cancel      (%d / %d)", "Enter  confirma      Esc  cancela      (%d / %d)"),
                            units, g_kbd_max);
    if (units < g_kbd_min)
        ImGui::TextDisabled(TR("Minimum name length: %d", "Tamanho mínimo do nome: %d"), g_kbd_min);
    const bool cancelled = escape || answer < 0;
    const bool finished = cancelled || (answer > 0 && units >= g_kbd_min);
    if (finished) {
        if (ImGui::GetCurrentContext()->ActiveIdWindow == ImGui::GetCurrentWindow())
            ImGui::ClearActiveID();
        // Release these keys here because their key-up can arrive after the dialog closes.
        io.AddKeyEvent(ImGuiKey_Enter, false);
        io.AddKeyEvent(ImGuiKey_KeypadEnter, false);
        io.AddKeyEvent(ImGuiKey_GamepadStart, false);
        io.AddKeyEvent(ImGuiKey_Escape, false);
    }
    ImGui::PopID();
    ImGui::End();
    if (finished) {
        int open = 1;
        g_kbd.compare_exchange_strong(open, cancelled ? 3 : 2);
    }
}

// Game thread (runtime/hle/swkbd.c): show the dialog, re-present the last frame until it's answered.
// Returns 1 confirmed (out = text, UTF-8), 0 cancelled.
extern "C" int menu_keyboard_run(const char *initial, int min_len, int max_len, char *out, int cap) {
    extern void backend_represent(void);
    const int max_units = max_len > 0 && max_len < (int)sizeof g_kbd_text / 4 ? max_len : 8;
    const int min_units = std::clamp(min_len, 1, max_units);
    input_reset();
    // (test) LARECOMP_KBD_AUTO=<text>: answer at once
    if (const char *answer = getenv("LARECOMP_KBD_AUTO")) {
        snprintf(out, cap, "%s", answer);
        return kbd_cut(out, max_units) >= min_units;
    }
    snprintf(g_kbd_text, sizeof g_kbd_text, "%s", initial ? initial : "");
    g_kbd_max = max_units;
    g_kbd_min = min_units;
    ++g_kbd_sequence;
    push_release();
    g_kbd = 1;
    // Re-present only while the game itself doesn't: a game with its own render thread (Pokémon Z-A) keeps presenting
    // (its menu_render draws this dialog), and two threads in the backend at once break it (ImGui, Vulkan)
    extern uint64_t renderer_present_count(void);
    uint64_t seen = renderer_present_count(), quiet_since = SDL_GetTicks();
    while (g_kbd.load() == 1 && !g_rt_unwind) {  // ~60 Hz (a reboot cancels)
        uint64_t t0 = SDL_GetTicks();
        if (renderer_present_count() != seen) {
            seen = renderer_present_count();
            quiet_since = t0;
        } else if (t0 - quiet_since >= 250) {
            backend_represent();
            seen = renderer_present_count();
        }
        uint64_t dt = SDL_GetTicks() - t0;
        if (dt < 16) SDL_Delay((uint32_t)(16 - dt));
    }
    bool ok = g_kbd.load() == 2;
    if (ok) snprintf(out, cap, "%s", g_kbd_text);
    g_kbd = 0;
    input_reset();
    return ok;
}

// LARECOMP_MENU_FOCUS_LOG=1 (test; tools/menu_focus_sweep.sh): every Down / Up on a page of option rows is checked a
// few frames later against the rows' order and logged "[menu] focus check ... OK / FAIL": the first Down after a tab
// switch (however it came) or the menu opening, and Down from the tab bar, land on the page's first enabled row; Down
// goes to the next row (the last one stays), Up to the row before, and Up from the top row onto the selected tab.
static bool g_foot_bar;  // (rows wait for a restart: the bar under the page is there)
static void focus_check(bool down, bool up, bool any_down, int focused_tab, int tab, const char *tab_name) {
    static int on = -1;
    if (on < 0) on = getenv("LARECOMP_MENU_FOCUS_LOG") != NULL;
    if (!on) return;
    static int shown = -1000, due_in, want, from, prev_focus = -1;  // (want: a row index, -1: the selected tab)
    static bool first_down_due;
    static const char *what;
    if (tab != shown || g_page_fresh_seen) shown = tab, first_down_due = true, g_page_fresh_seen = false, prev_focus = -1;
    int n = opt_row_count(), first = opt_first_row(), focus = opt_focused_row();
    if (any_down && !down) first_down_due = false;  // (a held Down's repeat: the first Down was checked or skipped)
    if ((down || up) && !due_in && n > 0) {
        from = prev_focus, due_in = 4;
        if (down && from < 0 && g_foot_bar && !first_down_due && focused_tab == -99) due_in = 0;  // (on the bar: stays)
        else if (down && (first_down_due || from < 0)) want = first, what = first_down_due ? "first Down" : "Down from the tab bar";
        else if (down && from + 1 == n && g_foot_bar) due_in = 0;  // (the bar under the page takes it)
        else if (down) want = from + 1 < n ? from + 1 : from, what = "Down";
        else if (from > 0) want = from - 1, what = "Up";
        else if (from == 0) want = -1, what = "Up from the top row";
        else due_in = 0;  // (Up on the tab bar: not a page move)
        if (down) first_down_due = false;
    } else if (down && n == 0 && first_down_due) {
        first_down_due = false;
        LOG("[menu] focus check: first Down on %s SKIP (no option rows)\n", tab_name);
    }
    prev_focus = focus;
    if (!due_in || --due_in) return;
    bool ok = want >= 0 ? focus == want : focused_tab == tab;
    char got[160];
    if (focus >= 0) snprintf(got, sizeof got, "\"%s\"", opt_row_label(focus));
    else snprintf(got, sizeof got, "tab %d", focused_tab);
    char exp[160];
    if (want >= 0) snprintf(exp, sizeof exp, "\"%s\"", opt_row_label(want));
    else snprintf(exp, sizeof exp, "tab %d", tab);
    LOG("[menu] focus check: %s on %s from %s -> %s (want %s) %s\n", what, tab_name,
        from >= 0 ? opt_row_label(from) : "the tab bar", got, exp, ok ? "OK" : "FAIL");
}

// The tab bar and its pages, into the current window: the in-game menu, and the start screen's Settings (in_game
// false: nothing of the game is loaded yet - the tabs that need it are greyed out; prelaunch: the start screen's own
// first tab, game files and fonts, drawn by launcher.mm).
static void tabs_body(float scale, bool in_game, void (*prelaunch)(float)) {
    // (id: the page; -1 = Prelaunch)
    struct Tab { const char *name; int id; bool on; };
    Tab tabs[12];
    int ntabs = 0;
    // Pokémon Z-A (ZA Recomp's start screen, or the game loaded): Controls, Display, Graphics, Advanced, Audio, Game, Quit. Link's Awakening
    // keeps its own set (randomizer, cheats, warp, save editor...). (ids stay: test hooks)
    menu_la_tabs = in_game && g_game_is_la;
    if (prelaunch) tabs[ntabs++] = {TR("Files", "Arquivos"), -1, true};
    if (!menu_la_tabs) {
        const char *names[] = {TR("Controls", "Controles"), TR("Display", "Tela"), TR("Graphics", "Gráficos"), TR("Advanced", "Avançado"),
                               TR("Audio", "Áudio"), TR("Game", "Jogo"),
                               TR("Content", "Conteúdo"), "Online", TR("Quit", "Sair")};
        static const int ids[] = {8, 0, 13, 14, 1, 10, 12, 11, 9};
        for (int i = 0; i < 9; i++)
            if ((ids[i] != 9 || !prelaunch) && (ids[i] != 11 || in_game)) tabs[ntabs++] = {names[i], ids[i], true};
    } else {
        static const char *names[] = {"Video", "Audio", "Save Editor", "Randomizer", "Warp", "Cheats", "Gameplay",
                                      "Cosmetics", "Controls", "Quit"};
        static const int order[] = {8, 0, 1, 6, 7, 3, 5, 4, 2, 9};  // Controls, Video, Audio, Gameplay, Cosmetics,
                                                                    // Randomizer, Cheats, Warp, Save Editor, Quit
        for (int i : order)  // (Quit: in game only - the start screen has its own QUIT, and an eleventh tab cut names short)
            if (i != 9 || !prelaunch) tabs[ntabs++] = {names[i], i, in_game || (i != 2 && i != 4 && i != 5)};
    }
    int cur = 0;  // g_tab / g_tab_request hold ids
    for (int i = 0; i < ntabs; i++) if (tabs[i].id == g_tab) cur = i;
    if (!tabs[cur].on) cur = 0;
    // L/R (or Q/E) switch tabs, skipping greyed-out ones (not while typing: Q / E are letters then, and the on-screen
    // keyboard has the controller)
    if (g_tab_request_ext >= 0) { g_tab_request = g_tab_request_ext; g_tab_request_ext = -1; }
    bool any_popup = ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId), typing = ui_text_busy();
    static int focused_tab = -99;  // the tab the controller's cursor is on (from the frame before; -99: none)
    bool switching = false;  // (L / R this frame: the page changes next frame)
    if (!any_popup && !typing) {
        int step = ImGui::IsKeyPressed(ImGuiKey_GamepadR1, false) || ImGui::IsKeyPressed(ImGuiKey_E, false) ? 1
                 : ImGui::IsKeyPressed(ImGuiKey_GamepadL1, false) || ImGui::IsKeyPressed(ImGuiKey_Q, false) ? -1 : 0;
        // Left / Right with the cursor on the tab bar: the same, past either end too (ImGui's own move stopped there, or
        // went to the close button). Held down, it stops at the end and goes round with a new press.
        if (!step && focused_tab != -99 && ImGui::GetCurrentContext()->NavCursorVisible) {
            auto pressed = [](std::initializer_list<ImGuiKey> keys, bool repeat) {
                for (ImGuiKey k : keys) if (ImGui::IsKeyPressed(k, repeat)) return true;
                return false;
            };
            const auto left = {ImGuiKey_GamepadDpadLeft, ImGuiKey_GamepadLStickLeft, ImGuiKey_LeftArrow};
            const auto right = {ImGuiKey_GamepadDpadRight, ImGuiKey_GamepadLStickRight, ImGuiKey_RightArrow};
            int first = 0, last = ntabs - 1;
            while (first < cur && !tabs[first].on) first++;
            while (last > cur && !tabs[last].on) last--;
            if (pressed(left, cur != first)) step = -1;
            else if (pressed(right, cur != last)) step = 1;
            if (pressed(left, true) || pressed(right, true)) ImGui::NavMoveRequestCancel();
        }
        if (step) {
            int i = cur;
            do i = (i + step + ntabs) % ntabs; while (!tabs[i].on);
            g_tab_request = tabs[i].id;
            // the cursor goes onto the new tab (left behind on the tab bar, A on it switched straight back - user
            // 2026-10-11; left in the old page, it stayed on a row that is gone, and Down went on from where that row
            // had been)
            g_focus_tab = tabs[i].id, g_focus_frames = 0;
            switching = true;
        }
    }
    bool down = !any_popup && !typing && (ImGui::IsKeyPressed(ImGuiKey_GamepadDpadDown) ||
                                          ImGui::IsKeyPressed(ImGuiKey_GamepadLStickDown) ||
                                          ImGui::IsKeyPressed(ImGuiKey_DownArrow));
    bool up = !any_popup && !typing && (ImGui::IsKeyPressed(ImGuiKey_GamepadDpadUp) ||
                                        ImGui::IsKeyPressed(ImGuiKey_GamepadLStickUp) || ImGui::IsKeyPressed(ImGuiKey_UpArrow));
    // The first Down on a page just switched to (L / R, a click or A on a tab, the menu opening), or Down with the
    // cursor on the tab bar: the page's first enabled row, top to bottom - never ImGui's pick from wherever its cursor
    // was (a row of the page before, the tab bar's x). Option rows take it (opt_focus_first); a page without them gets
    // its first control (g_page_focus_next).
    if (ImGui::GetIO().MouseClicked[0]) g_page_fresh = false;  // (the mouse went into the page)
    bool down_from_tab = down && !switching &&
                         ((focused_tab != -99 && ImGui::GetCurrentContext()->NavCursorVisible) || g_page_fresh);
    if (down_from_tab) {
        ImGui::NavMoveRequestCancel();  // (ImGui's own move this frame)
        g_page_fresh = false;
        g_focus_tab = -99, g_focus_frames = 0;  // (the cursor stops going back to the tab)
    }
    // The bar under the page (in game: options that wait for a restart). Its room is kept while it is empty: at the top,
    // as it was, every row jumped down under the cursor as soon as such an option changed. Down on the last row goes to
    // its buttons, Up from them back to that row.
    const float foot_h = in_game ? ImGui::GetFrameHeight() + 2 * ImGui::GetStyle().ItemSpacing.y : 0;
    static bool foot_focused, foot_take, foot_back;  // (its buttons have the cursor / take it / gave it back)
    static int foot_from = -1;                       // (the row the cursor came from)
    if (foot_focused && !any_popup && (up || foot_back)) {
        ImGui::NavMoveRequestCancel();
        opt_focus_row(foot_from);
        foot_focused = false, up = false;
    }
    foot_back = false;
    if (foot_focused && down && !any_popup) ImGui::NavMoveRequestCancel();  // (nothing below: stays, as on a last row)
    // Up on the tab bar, in the start screen: its own top row (launcher.mm: Play, Mods, Saves...). ImGui found nothing above,
    // the bar is in a child window of its own
    if (prelaunch && up && !switching && focused_tab != -99 && g_focus_tab == -99 && ImGui::GetCurrentContext()->NavCursorVisible) {
        ImGui::NavMoveRequestCancel();
        g_leave_up = true;
    }
    opt_focus_first(down_from_tab);
    // Up / Down on a page of option rows: the next / previous row in order (opt_nav_step), not ImGui's spatial pick
    const int nav_row = opt_focused_row();
    if ((down || up) && !down_from_tab && !switching && opt_nav_step(down ? 1 : -1)) {
        ImGui::NavMoveRequestCancel();
        if (down && opt_nav_past_end() && in_game && rs_pending()) foot_take = true, foot_from = nav_row, opt_focus_row(-1);
    }
    // (held down, ImGui repeats a little faster than IsKeyPressed: its moves between ours would be its spatial pick again)
    const ImGuiContext &nav = *ImGui::GetCurrentContext();
    if (nav_row >= 0 && !down && !up && nav.NavMoveSubmitted && (nav.NavMoveDir == ImGuiDir_Down || nav.NavMoveDir == ImGuiDir_Up) &&
        !(nav.NavMoveFlags & (ImGuiNavMoveFlags_IsPageMove | ImGuiNavMoveFlags_ScrollToEdgeY))) {  // (Page Up / Down, Home, End)
        ImGui::NavMoveRequestCancel();
        // (a controller's move from a row that isn't all in view: ImGui has dropped its cursor for it already. Left so, the next
        // Down found no row to go on from and ImGui took the page's first: a held d-pad went round at the end of the list)
        if (!nav.NavId) opt_focus_row(nav_row);
    }
    opt_frame_reset();
    // The cursor moved out of the page (ImGui's pick, applied this frame for last frame's press - Up from the page's
    // top control): onto the selected tab. ImGui's pick was the tab nearest the control's x (Controls, from most
    // rows), or the close button
    ImGuiContext &g = *ImGui::GetCurrentContext();
    ImGuiWindow *root = ImGui::GetCurrentWindow()->RootWindow;
    static bool nav_in_page;  // (the frame before: the cursor on a control of the page - its child windows)
    if (nav_in_page && g.NavJustMovedToId && g.NavWindow == root && !any_popup) g_focus_tab = -100, g_focus_frames = 0;
    recommended_window(scale, in_game);
    if (in_game) {  // options for the next start (RestartSnap): the question on closing (the bar: below the page)
        if (g_rs_ask) { g_rs_ask = false; opt_focus_row(-1); ImGui::OpenPopup("###restart_ask"); }  // (no row takes the cursor behind it)
        ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
        if (ImGui::BeginPopupModal(TR("Apply changes?###restart_ask", "Aplicar mudanças?###restart_ask"), NULL,
                                   ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings)) {
            ImGui::TextUnformatted(TR("You changed options that need a game restart.\n"
                                      "Apply them? They count from the next start.",
                                      "Você mudou opções que precisam reiniciar o jogo.\n"
                                      "Aplicar? Elas valem a partir do próximo início."));
            ImGui::Spacing();
            int pick = 0;
            if (ImGui::Button(TR("Apply", "Aplicar"))) pick = 1;
            ImGui::SameLine();
            if (ImGui::Button(TR("Discard", "Descartar"))) pick = 2;
            ImGui::SameLine();
            if (ImGui::Button(TR("Back", "Voltar")) || ImGui::IsKeyPressed(ImGuiKey_Escape) ||
                ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight))
                pick = 3;
            if (pick) {
                ImGui::CloseCurrentPopup();
                if (pick == 1) rs_apply();
                if (pick == 2) rs_discard();
                if (pick != 3) set_open(false);  // (nothing pending now: F1 closes)
            }
            ImGui::EndPopup();
        }
    }
    // Spaces around the names, as many as leave every name whole (a small screen, a language with long words)
    int room = 3;
    for (; room > 0; room--) {
        float w = 0;
        const float gap = 2 * ImGui::GetStyle().FramePadding.x + ImGui::GetStyle().ItemInnerSpacing.x + 2 * room * ImGui::CalcTextSize(" ").x;
        for (int k = 0; k < ntabs; k++) w += ImGui::CalcTextSize(tabs[k].name).x + gap;
        if (w <= ImGui::GetContentRegionAvail().x) break;
    }
    if (ImGui::BeginTabBar("##tabs", ImGuiTabBarFlags_NoTabListScrollingButtons)) {
        for (int k = 0; k < ntabs; k++) {
            const Tab &t = tabs[k];
            ImGuiTabItemFlags f = g_tab_request == t.id && t.on ? ImGuiTabItemFlags_SetSelected : 0;
            char lbl[80];
            // (the tab's id after ###: its label changes with the language, its selection mustn't)
            const int pad = menu_la_tabs ? (prelaunch ? 1 : 2) : room;
            snprintf(lbl, sizeof lbl, "%*s%s%*s###t%d", pad, "", t.name, pad, "", t.id);
            ImGui::BeginDisabled(!t.on);  // (out of the game: Save Editor, Warp, Cheats)
            // focus (controller / keyboard): the tab lights up a little with a gold bar along its bottom, instead of
            // ImGui's outline (it sits 4 px outside the tab and the tab bar's clipping could cut its top off on macOS)
            // (focused_tab: from the frame before - colours go in before the tab is drawn)
            bool lit = focused_tab == t.id && ImGui::GetCurrentContext()->NavCursorVisible;
            ImGui::PushStyleColor(ImGuiCol_NavCursor, ImVec4(0, 0, 0, 0));
            if (lit) {
                ImGui::PushStyleColor(ImGuiCol_Tab, ImVec4(1, 1, 1, 0.14f));
                ImGui::PushStyleColor(ImGuiCol_TabHovered, ImVec4(1, 1, 1, 0.14f));
            }
            if (g_focus_tab == -1 && !prelaunch) g_focus_tab = 8;  // (no Prelaunch in game: Controls, the first tab)
            bool focus_here = g_focus_tab == t.id || (g_focus_tab == -100 && t.id == g_tab);
            bool open = ImGui::BeginTabItem(lbl, NULL, f);
            ImGui::PopStyleColor(lit ? 3 : 1);
            if (focus_here) {  // the controller's cursor starts on this tab (SetKeyboardFocusHere skips tabs: no tab stop)
                ImGui::SetFocusID(ImGui::GetItemID(), ImGui::GetCurrentWindow());
                ImGui::SetNavCursorVisible(true);
                // a few frames: the page's child window appearing makes ImGui pick its first widget once it's laid out
                if (++g_focus_frames >= 4) g_focus_tab = -99, g_focus_frames = 0;
                else g_focus_tab = t.id;
            }
            if (lit) {
                ImVec2 a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
                float h = 4 * scale > 2 ? 4 * scale : 2;
                ImGui::GetWindowDrawList()->AddRectFilled(ImVec2(a.x + 2, b.y - h), ImVec2(b.x - 2, b.y),
                                                          IM_COL32(242, 181, 68, 255));  // (the menu's gold)
            }
            if (ImGui::IsItemFocused()) focused_tab = t.id;
            else if (focused_tab == t.id) focused_tab = -99;
            ImGui::EndDisabled();
            if (open) {
                if (t.id != g_shown_tab) g_shown_tab = t.id, g_page_fresh = true, g_page_focus_next = false;
                g_tab = t.id;
                ImGui::Spacing();
                ImGui::BeginChild("##page", ImVec2(0, -foot_h), ImGuiChildFlags_None,  // (the rest of the window: no hint line)
                                  ImGuiWindowFlags_NavFlattened);
                if (g_page_focus_next) {  // (a page without option rows: its first control)
                    g_page_focus_next = false;
                    ImGui::SetKeyboardFocusHere();
                    ImGui::SetNavCursorVisible(true);
                }
                switch (t.id) {
                case -1: prelaunch(scale); break;
                case 0: tab_video(0, in_game); break;
                case 13: tab_video(1, in_game); break;
                case 14: tab_video(2, in_game); break;
                case 1: tab_audio(); break;
                case 2:
                    if (game_in_play()) save_editor_draw(scale);
                    else ImGui::TextDisabled("Load a save file and get into the game to edit it.");
                    break;
                case 3: rando_tab_draw(scale); break;
                case 4: if (warp_tab_draw(scale)) set_open(false); break;
                case 5: cheats_draw(scale); break;
                case 6: difficulty_draw(scale); break;
                case 7: tab_cosmetics(); break;
                case 8: controls_tab_draw(scale); break;
                case 9: tab_quit(scale, in_game); break;
                case 10: tab_game(); break;
                case 11: tab_online(); break;
                case 12: tab_content(in_game); break;
                }
                static const char *scroll_test = getenv("LARECOMP_MENU_SCROLL");  // test hook: page scroll, 0..1
                if (scroll_test) ImGui::SetScrollY(ImGui::GetScrollMaxY() * (float)atof(scroll_test));
                // no enabled option row took the cursor: the page's first control, next frame (SetKeyboardFocusHere:
                // the first item that takes the cursor, in order)
                if (opt_focus_first_left() && down_from_tab) g_page_focus_next = true;
                ImGui::EndChild();
                ImGui::EndTabItem();
            }
        }
        g_tab_request = -2;
        opt_focus_first_left();  // (no page drawn: nothing took it)
        ImGui::EndTabBar();
    }
    if (in_game) {
        static const ImVec4 gold(0.95f, 0.71f, 0.27f, 1);
        const bool pending = g_foot_bar = rs_pending();
        ImGui::SetCursorPosY(ImGui::GetWindowHeight() - ImGui::GetStyle().WindowPadding.y - ImGui::GetFrameHeight());
        foot_focused = false;
        if (pending) {
            ImGui::AlignTextToFramePadding();
            ImGui::TextColored(gold, "%s", TR("Some changes need a restart of the game.", "Algumas mudanças precisam reiniciar o jogo."));
            ImGui::SameLine();
            bool done = false;
            if (ImGui::Button(TR("Apply (after restart)", "Aplicar (ao reiniciar)"))) rs_apply(), done = true;
            if (foot_take) ImGui::SetFocusID(ImGui::GetItemID(), ImGui::GetCurrentWindow()), ImGui::SetNavCursorVisible(true);
            foot_focused = ImGui::IsItemFocused() || foot_take;
            ImGui::SameLine();
            if (ImGui::Button(TR("Discard", "Descartar"))) rs_discard(), done = true;
            foot_focused |= ImGui::IsItemFocused();
            if (done && foot_focused && foot_from >= 0 && ImGui::GetCurrentContext()->NavCursorVisible) foot_back = true;
        } else if (g_rs_applied) {
            ImGui::AlignTextToFramePadding();
            ImGui::TextColored(gold, "%s", TR("Changes saved. To use them, close ZA Recomp and open it again (Quit > "
                                              "Quit to Desktop).",
                                              "Mudanças salvas. Para usá-las, feche o ZA Recomp e abra de novo (Sair > "
                                              "Sair para a área de trabalho)."));
        }
        foot_take = false;
    }
    nav_in_page = g.NavWindow && g.NavWindow != g.NavWindow->RootWindow && g.NavWindow->RootWindow == root;
    // (checks: fresh presses only - a held key's repeats come faster than a check's few frames)
    bool down1 = down && (ImGui::IsKeyPressed(ImGuiKey_GamepadDpadDown, false) ||
                          ImGui::IsKeyPressed(ImGuiKey_GamepadLStickDown, false) || ImGui::IsKeyPressed(ImGuiKey_DownArrow, false));
    bool up1 = up && (ImGui::IsKeyPressed(ImGuiKey_GamepadDpadUp, false) ||
                      ImGui::IsKeyPressed(ImGuiKey_GamepadLStickUp, false) || ImGui::IsKeyPressed(ImGuiKey_UpArrow, false));
    for (int k = 0; k < ntabs; k++)
        if (tabs[k].id == g_tab) focus_check(down1, up1, down, focused_tab, g_tab, tabs[k].name);
}

// How large the settings are drawn, here and on the start screen: by the window's height, 1 at 1080 lines. In a window narrower
// than 16:10 by its width instead: by the height alone the text was too wide for its rows, and values were cut to "Ga..."
float menu_page_scale(float w, float h) { return fminf(h / 1080, w / 1728); }
void menu_tabs_draw(float scale, ImFont *font, ImFont *font_big, bool in_game, void (*prelaunch)(float)) {
    ImFont *f0 = g_font, *f1 = g_font_big;
    g_font = font, g_font_big = font_big;
    ImGuiStyle saved = ImGui::GetStyle();  // the menu's look (the start screen has its own style)
    style_init();
    ImGui::GetStyle().ScaleAllSizes(scale);
    tabs_body(scale, in_game, prelaunch);
    ImGui::GetStyle() = saved;
    g_font = f0, g_font_big = f1;
}

// Whether menu_render draws anything: the menu, the keyboard, an overlay (FPS, inventory, tracker, chaos, race, a
// pickup card).
static bool render_needed(bool open, bool kbd, bool inv, bool trk, bool trkd, bool chaos, bool race, bool flyin) {
    return open || kbd || g_settings.show_fps || inv || trk || trkd || chaos || race || flyin;
}

#ifdef __APPLE__
void menu_render(id<MTLDevice> dev, id<MTLCommandBuffer> cb, id<MTLTexture> target) {
    const double tw = target.width, th = target.height;
#else
void menu_render(void *cmd, uint32_t target_w, uint32_t target_h) {
    const double tw = target_w, th = target_h;
#endif
    bool open = g_open.load();
    bool inv = !open && inventory_overlay_wanted();
    bool trk = !open && tracker_overlay_wanted();
    bool trkd = !open && tracker_dungeon_wanted();
    bool chaos = !open && chaos_overlay_wanted();
    bool kbd = g_kbd.load() == 1;
    bool notice = SDL_GetTicks() < g_notice_until.load();  // (menu_notice: a line at the bottom for a few seconds)
    if (devtools_frame) devtools_frame();  // (every presented frame: its time)
    bool dt = dt_open();
    video_note(open || kbd || notice || dt);
    bool race = race_overlay_wanted();  // (run timer, race seed hash: race_overlay.mm)
    bool flyin = pickup_flyin_wanted() && !open;  // (a silent pickup's card)
    if (!render_needed(open, kbd, inv, trk, trkd, chaos, race, flyin) && !notice && !dt) {
        if (g_inited) { pthread_mutex_lock(&q_lock); q_events.clear(); pthread_mutex_unlock(&q_lock); }
        g_ov_same = 0;  // (shown again: built afresh first)
        g_ov_drawn = false;
        return;
    }
#ifdef __APPLE__
    if (!g_inited) init(dev);
#else
    if (!g_inited) init();
#endif
    ImGui::SetCurrentContext(g_ctx);
    if (g_fonts_zh != ui_zh_ready()) {  // Chinese picked or left on the start screen (back there after a reboot)
        ImGui::GetIO().Fonts->Clear();
        menu_fonts();
#ifdef __APPLE__
        ImGui_ImplMetal_DestroyFontsTexture();
        ImGui_ImplMetal_CreateFontsTexture(dev);
#else
        vk_imgui_fonts_reload();
#endif
    }
    ImGuiIO &io = ImGui::GetIO();
    io.DisplaySize = ImVec2((float)tw, (float)th);
    io.DisplayFramebufferScale = ImVec2(1, 1);
    double pw, ph;
    video_native(&pw, &ph);
    settings_window(pw, ph);  // (what F1's first row and its window go by)
    static double last;
    double now = SDL_GetTicks() / 1000.0;
    io.DeltaTime = last > 0 && now > last ? (float)(now - last) : 1.0f / 60;
    last = now;
    if (g_ov_cache < 0) g_ov_cache = !getenv("LARECOMP_OVERLAY_CACHE") || atoi(getenv("LARECOMP_OVERLAY_CACHE")) != 0;
    char key[sizeof g_ov_key];
    key[0] = 0;
    g_ov_drawn = true;
    if (g_ov_cache) {
        fps_note(now, io.DeltaTime);
        char rk[64];
        // (only the FPS counter and the run timer; input only reaches ImGui while the menu or the name entry is up)
        // (nor a notice or DevTools' panels, whose text the key hasn't: the shader preparation's percentage stood still)
        if (!open && !kbd && !inv && !trk && !trkd && !chaos && !flyin && !notice && !dt && race_overlay_key(rk, sizeof rk)) {
            pthread_mutex_lock(&q_lock);
            bool events = !q_events.empty();
            pthread_mutex_unlock(&q_lock);
            if (!events) {
                FpsLine l[4];
                const int n = g_settings.show_fps ? fps_lines(l) : 0;
                size_t at = (size_t)snprintf(key, sizeof key, "%.0fx%.0f %s", tw, th, rk);
                for (int i = 0; i < n && at < sizeof key; i++) at += (size_t)snprintf(key + at, sizeof key - at, "|%s %s", l[i].label, l[i].value);
            }
        }
        ImDrawData *dd = ImGui::GetDrawData();
        if (key[0] && g_ov_same >= 3 && !strcmp(key, g_ov_key) && dd && dd->Valid) {
            g_text_busy = false;  // (the menu is closed)
#ifdef __APPLE__
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = target;
            rp.colorAttachments[0].loadAction = MTLLoadActionLoad;
            rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            ImGui_ImplMetal_NewFrame(rp);  // (the backend's target description only)
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            ImGui_ImplMetal_RenderDrawData(dd, cb, enc);
            [enc endEncoding];
#else
            void *oc = vk_overlay_begin(cmd);  // (as below)
            ImGui_ImplVulkan_RenderDrawData(dd, (VkCommandBuffer)oc);
            vk_overlay_end(cmd, oc);
#endif
            return;
        }
        if (key[0] && !strcmp(key, g_ov_key)) g_ov_same++;
        else { memcpy(g_ov_key, key, sizeof key); g_ov_same = key[0] ? 1 : 0; }
    }
    drain_events(io);
    // fonts are built at 34/56 px for a ~1080 px tall output; scale to the window
    float scale = (float)(th / 1080.0);
    if (scale < 0.45f) scale = 0.45f;
    io.FontGlobalScale = scale;

#ifdef __APPLE__
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = target;
    rp.colorAttachments[0].loadAction = MTLLoadActionLoad;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
#endif
    // spacing/rounding follow the output size too (style tuned for 1080 p)
    static ImGuiStyle base;
    static float style_scale = -1;
    if (style_scale < 0) base = ImGui::GetStyle();
    if (fabsf(style_scale - scale) > 0.01f) {
        ImGui::GetStyle() = base;
        ImGui::GetStyle().ScaleAllSizes(scale);
        style_scale = scale;
    }
#ifdef __APPLE__
    ImGui_ImplMetal_NewFrame(rp);
#else
    ImGui_ImplVulkan_NewFrame();
#endif
    ImGui::NewFrame();

    if (g_settings.show_fps) {
        // Up to 1080p as the rest. Above, it grows by less than a third as much: sized like the menu, its text was 68 px high at 4K
        const float k = scale > 1 ? (1 + 0.3f * (scale - 1)) / scale : 1;
        const ImGuiStyle &st = ImGui::GetStyle();
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(st.WindowPadding.x * k, st.WindowPadding.y * k));
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(st.ItemSpacing.x * k, st.ItemSpacing.y * k));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, st.WindowRounding * k);
        ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x - 16 * scale * k, 16 * scale * k), 0, ImVec2(1, 0));
        ImGui::SetNextWindowBgAlpha(0.7f);
        ImGui::Begin("##fps", NULL, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                                        ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoFocusOnAppearing);
        ImGui::SetWindowFontScale(k);
        fps_draw();
        ImGui::End();
        ImGui::PopStyleVar(3);
    }

    if (dt && devtools_draw) devtools_draw(io.DisplaySize.x, io.DisplaySize.y, scale);
    if (notice) {  // menu_notice: a line at the bottom for a few seconds
        char text[sizeof g_notice_text];
        pthread_mutex_lock(&q_lock);
        memcpy(text, g_notice_text, sizeof text);
        pthread_mutex_unlock(&q_lock);
        ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y - 40 * scale), 0, ImVec2(0.5f, 1));
        ImGui::SetNextWindowSizeConstraints(ImVec2(0, 0), ImVec2(io.DisplaySize.x * 0.8f, FLT_MAX));
        ImGui::SetNextWindowBgAlpha(0.8f);
        ImGui::Begin("##notice", NULL, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                                           ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoFocusOnAppearing);
        ImGui::PushTextWrapPos(io.DisplaySize.x * 0.75f);
        ImGui::TextUnformatted(text);
        ImGui::PopTextWrapPos();
        ImGui::End();
    }

    if (race) race_overlay_draw(io.DisplaySize, g_menu_font_big, scale);
    if (flyin) pickup_flyin_draw(io.DisplaySize, g_font_big ? g_font_big : ImGui::GetFont(), scale);
    if (trk) tracker_overlay_draw(io.DisplaySize, g_font_big ? g_font_big : ImGui::GetFont());
    if (chaos) chaos_overlay_draw(io.DisplaySize, g_font_big ? g_font_big : ImGui::GetFont());
    if (trkd) tracker_dungeon_draw(io.DisplaySize, g_font_big ? g_font_big : ImGui::GetFont());
    if (inv) {
        inventory_overlay_draw(io.DisplaySize, g_font_big ? g_font_big : ImGui::GetFont());
    }

    if (open) {
        // dim the game behind the menu (towards the start screen's night blue)
        ImGui::GetBackgroundDrawList()->AddRectFilled(ImVec2(0, 0), io.DisplaySize, IM_COL32(4, 10, 19, 150));
        const ImGuiStyle look = ImGui::GetStyle();  // (the menu's own scale; the overlays keep theirs)
        const float fonts = io.FontGlobalScale, scale = fmaxf(menu_page_scale(io.DisplaySize.x, io.DisplaySize.y), 0.45f);
        ImGui::GetStyle() = base;
        ImGui::GetStyle().ScaleAllSizes(scale);
        io.FontGlobalScale = scale;
        float w = fminf(io.DisplaySize.x * 0.9f, 1500 * scale), h = io.DisplaySize.y - 2 * 18 * scale;  // (all the height: a slim margin)
        ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
        ImGui::SetNextWindowSize(ImVec2(w, h), ImGuiCond_Always);
        ImGui::Begin("##menu", NULL, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);
        ImFont *keep_big = g_font_big;  // (the window in the menu's font; header() uses g_font_big)
        g_font_big = g_menu_font_big;
        ImGui::PushFont(g_menu_font);
        // header as on the start screen's Settings: the title, and a close X in the corner (B / Esc too). ("Title
        // screen" - rt_request_reboot(RT_REBOOT_TITLE) - is to find a new home; user 2026-10-11.)
        {   // ZA Recomp's mark (a hexagon with a Z, as on the start screen), then the title
            float u = ImGui::GetFontSize() * 1.15f / 30;
            ImVec2 o = ImGui::GetCursorScreenPos();
            o.y += ImGui::GetFontSize() * 0.35f;
            auto Q = [&](float x, float y) { return ImVec2(o.x + x * u, o.y + y * u); };
            ImDrawList *dl = ImGui::GetWindowDrawList();
            ImVec2 hex[] = {Q(15, 2), Q(26, 8.5f), Q(26, 21.5f), Q(15, 28), Q(4, 21.5f), Q(4, 8.5f)};
            dl->AddPolyline(hex, 6, IM_COL32(242, 181, 68, 255), ImDrawFlags_Closed, 2 * u);
            ImVec2 z[] = {Q(10.5f, 10.5f), Q(19.5f, 10.5f), Q(10.5f, 19.5f), Q(19.5f, 19.5f)};
            dl->AddPolyline(z, 4, IM_COL32(238, 243, 246, 255), 0, 2.4f * u);
            ImGui::Dummy(ImVec2(32 * u, 1));
            ImGui::SameLine();
        }
        ImGui::PushFont(g_font_big);
        ImGui::TextColored(ImVec4(0.95f, 0.71f, 0.27f, 1), "%s", TR("Settings", "Configurações"));
        ImGui::PopFont();
        {
            float bx = 44 * scale;
            ImGui::SameLine(ImGui::GetWindowWidth() - ImGui::GetStyle().WindowPadding.x - bx);
            ImVec2 p = ImGui::GetCursorScreenPos();
            ImGui::PushStyleColor(ImGuiCol_NavCursor, ImVec4(0, 0, 0, 0));
            bool close = ui_invisible_button("##close", ImVec2(bx, bx), ImGuiButtonFlags_EnableNav);
            ImGui::PopStyleColor();
            bool hot = ImGui::IsItemHovered() || ImGui::IsItemFocused();
            ImU32 col = hot ? IM_COL32(242, 181, 68, 255) : IM_COL32(194, 209, 219, 255);
            float m = bx * 0.3f, t = (hot ? 3.0f : 2.4f) * scale * 1.5f;
            ImDrawList *dl = ImGui::GetWindowDrawList();
            if (hot) dl->AddRectFilled(p, ImVec2(p.x + bx, p.y + bx), IM_COL32(255, 255, 255, 20), 8 * scale);
            dl->AddLine(ImVec2(p.x + m, p.y + m), ImVec2(p.x + bx - m, p.y + bx - m), col, t);
            dl->AddLine(ImVec2(p.x + bx - m, p.y + m), ImVec2(p.x + m, p.y + bx - m), col, t);
            if (close) set_open(false);
        }

        bool any_popup = ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId), typing = ui_text_busy();  // (before the
        tabs_body(scale, true, NULL);                                                                          //  pages run)
        // B with nothing focused-deeper closes the menu (not the Esc / B that ends typing: typing is from the frame
        // before, so it's still true the frame a field lets go)
        if (!any_popup && !typing && !ui_text_busy() && !controls_ui_took_back() && !rando_tab_took_back() &&
            ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows) &&
            (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) || ImGui::IsKeyPressed(ImGuiKey_Escape, false)))
            set_open(false);
        ImGui::PopFont();
        g_font_big = keep_big;
        ImGui::End();
        osk_draw(g_font_big, scale);  // (a text field activated with the controller)
        ImGui::GetStyle() = look;
        io.FontGlobalScale = fonts;
        ImGui::PushFont(NULL), ImGui::PopFont();  // (the current font at that size again)
    }

    if (kbd) keyboard_draw(io, scale);
    else kbd_nav_keyboard(io, false);  // (#385: the name entry closed - keyboard navigation back)
    ImGui::Render();
    g_text_busy = open && ui_text_busy();
#ifdef __APPLE__
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
    ImGui_ImplMetal_RenderDrawData(ImGui::GetDrawData(), cb, enc);
    [enc endEncoding];
#else
    // ImGui records its commands itself. Not into cmd, the window image's command buffer, while the recorder thread
    // (record.c) may still be recording it (one thread at a time on a command buffer and its pool: f054d8b, the device
    // loss entering Mabe Village), and without waiting for the recorder to catch up every frame either (a full drain:
    // 20-30 ms a frame on the Steam Deck): into a secondary command buffer of device.c's, which the recorder executes
    // in cmd in order - after the uploads queued above (overlay icons). Decided right here, where the draw data is
    // final, so an overlay turning on during this function can't miss it. (Recorder off: into cmd directly.)
    void *oc = vk_overlay_begin(cmd);
    ImGui_ImplVulkan_RenderDrawData(ImGui::GetDrawData(), (VkCommandBuffer)oc);  // inside the window image's rendering
    vk_overlay_end(cmd, oc);
#endif
}

#ifndef __APPLE__
// The overlay as the last menu_render drew it, into one more window image (frame generation: device.c)
extern "C" void menu_render_again(void *cmd) {
    if (!g_ov_drawn || !g_inited) return;
    ImGui::SetCurrentContext(g_ctx);
    ImDrawData *dd = ImGui::GetDrawData();
    if (!dd || !dd->Valid) return;
    void *oc = vk_overlay_begin(cmd);
    ImGui_ImplVulkan_RenderDrawData(dd, (VkCommandBuffer)oc);
    vk_overlay_end(cmd, oc);
}
#endif
