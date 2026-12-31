// The rows of F1 > Display and Graphics that stand for several settings (part of menu.mm): Resolution, Upscaling with
// its Quality, Render scale, View distance and the graphics preset. They write the settings that were there before - larecomp.ini keeps
// its keys and their meaning -, so a value from it that no row has is shown as Custom, or as the nearest.

// The picture's shape and its size on this display: the largest box of that shape in the window
static double video_native(double *w, double *h) {
    double iw = 0, ih = 0;
    output_scale_size(&iw, &ih);
    const double shape = iw > 0 && ih > 0 ? iw / ih : 16.0 / 9;
    const ImVec2 d = ImGui::GetIO().DisplaySize;
    *w = fmin((double)d.x, d.y * shape), *h = *w / shape;
    return shape;
}

#ifndef __APPLE__
// The 3D world is drawn smaller and rebuilt. In game by what runs: an upscaler that didn't start leaves it whole
static bool upscaling_on(bool in_game) {
    if (in_game) return vk_taa_upscaling();
    return (g_settings.upscaler == UPSCALE_DLSS && video_dlss_runs(false)) || settings_temporal_upscaling();
}
#else
static bool upscaling_on(bool) { return false; }
#endif

// Output resolution's size, what Render scale is a share of. False: not known (the start screen's window isn't the game's,
// and the display isn't known)
static bool base_size(bool in_game, double *w, double *h) {
    int bw = 0, bh = 0;
    if (in_game) video_native(w, h);
    else if (settings_native(&bw, &bh)) *w = bw, *h = bh;
    else return false;
    if (settings_res_box(*w, *h, &bw, &bh) && bh < *h) *w = bw, *h = bh;
    return true;
}

// Render scale's percent as shown: an older file's N x the Switch's picture against Native
static int render_pct_now(bool in_game, int mode) {
    if (!(mode >= 1 && mode <= 8) && mode != RES_X15) return settings_render_pct(mode);
    double w = 0, h = 0;
    int bw = 0, bh = 0;
    if (in_game) video_native(&w, &h);
    else if (settings_native(&bw, &bh)) h = bh;
    if (h <= 0) h = 1080;
    return (int)lround(settings_fixed_lines(mode, upscaling_on(in_game), output_scale_handheld()) * 100 / h);
}

// What Render scale comes to: the upscaler's output, or without one what is drawn. In game as it really is (limits, fixed
// sizes); False: not known
static bool scaled_size(bool in_game, double *w, double *h) {
    if (in_game) {
        output_scale_size(w, h);
        return *h > 0;
    }
    if (!base_size(false, w, h)) return false;
    const int pct = render_pct_now(false, g_settings.res_mode);
    *w = *w * pct / 100, *h = *h * pct / 100;
    return true;
}

// Render scale's percent, or with upscaling the mode's share: where Dynamic resolution starts from
// (w, h: Render scale's size, 0 where it isn't known)
static int dynamic_top(bool up, double w, double h) {
    if (!up) return 100;
    if (g_settings.upscaler == UPSCALE_DLSS) return g_settings.dlss_render;
    return g_settings.taa == TAA_XESS ? xess_share_pct(g_settings.xess_render, w, h) : g_settings.taa_render;
}

// Dynamic resolution, on or off, and the least it may go down to (nvn/output_scale.c)
static void rows_dynamic(bool in_game, bool la) {
    (void)la;
    const bool up = upscaling_on(in_game);
    bool on = g_settings.up_dynamic;
    double w = 0, h = 0;
    // (in percent of Render scale's size, as the controller takes Minimum resolution)
    if (!scaled_size(in_game, &w, &h)) w = h = 0;
    const int top = dynamic_top(up, w, h);
    const double full = h > 0 ? h : 1080;
    // the switch's own word: the frame rate it aims for, as the controller takes it (nvn/objects.c) from Frame limit as set
    // now. No room: Minimum resolution as it works out isn't below where Dynamic starts from
    const bool room = output_scale_lowest(full, up, g_settings.dyn_lowest) * 100 < top - 0.5;
    const double hz = &g_display_any_mhz && g_display_any_mhz > 1000 ? g_display_any_mhz / 1000.0 : 0;
    double fps = 0;
    if (in_game) {
        const uint64_t period = za_frame_period();  // (0: a game version whose own two rates pace it)
        if (!period) fps = output_scale_dynamic_target_fps();
        else if (!za_uncapped()) fps = 1e9 / (double)period;
        else if (hz > 0) fps = fmin(hz, 1e9 / (double)period);
    } else {
        fps = g_settings.fps_target && (launcher_game_202() != 0 || launcher_game_la()) ? g_settings.fps_target : g_settings.fps60 ? 60 : 30;
#ifdef __APPLE__
        if (fps >= 1000) fps = hz;
#else
        const double display = vk_display_hz();
        const bool waits = vk_present_runs(false) == PM_FIFO;
        if (display > 0 && (waits || fps >= 1000)) fps = fmin(fps, display);
        else if (fps >= 1000) fps = 0;
        const double made = vk_fg_game_rate(display, waits);
        if (made > 0 && (fps <= 0 || fps > made)) fps = made;
#endif
    }
    static char aim[64];
    const char *value = nullptr;  // (plain "On": no number known)
    if (!room) value = TR("On (no effect)", "Ligado (sem efeito)");
    else if (fps > 0) snprintf(aim, sizeof aim, TR("On (%.0f FPS target)", "Ligado (alvo: %.0f FPS)"), fps), value = aim;
    if (opt_toggle(TR("Dynamic resolution", "Resolução dinâmica"), &on, false,
                   TR("Lowers the size the 3D world is drawn at while your graphics card can't keep up with the FPS it aims "
                      "for, and raises it again when it can. It starts from Render scale, or with upscaling from Upscaling "
                      "mode, and goes no lower than Minimum resolution.\nCPU: none. GPU: adjusts itself.",
                      "Diminui o tamanho em que o mundo 3D é desenhado enquanto a sua placa de vídeo não alcança o FPS "
                      "desejado, e o aumenta de novo quando dá. Parte da Escala de renderização, ou, com upscaling, do Modo do "
                      "upscaling, e não desce além da Resolução mínima.\nCPU: nenhum. GPU: ajusta-se sozinha."), value)) {
        // (never Render scale or Output resolution. DLAA can't change size: DLSS up to the whole meanwhile)
        if (on && g_settings.upscaler != UPSCALE_DLSS && g_settings.taa == TAA_DLAA)
            g_settings.upscaler = UPSCALE_DLSS, g_settings.upscaler_auto = false, g_settings.dlss_render = 100, g_settings.taa = TAA_GAME;
        if (!on && g_settings.upscaler == UPSCALE_DLSS && g_settings.dlss_render >= 100)
            g_settings.upscaler = UPSCALE_SHARP, g_settings.upscaler_auto = false, g_settings.taa = TAA_DLAA;
        g_settings.up_dynamic = on;
    }
    if (on && !room)
        opt_note(up ? TR("No room to adjust: choose a higher Upscaling mode.",
                         "Sem margem para ajustar: escolha um Modo do upscaling mais alto.")
                    : TR("No room to adjust: choose a higher Render scale.",
                         "Sem margem para ajustar: escolha uma Escala de renderização maior."));
    static const int all[] = {33, 35, 40, 45, 50, 55, 60, 65, 70, 75, 80, 85, 90, 95, 100};
    enum { NA = sizeof all / sizeof *all, N = NA + 2 };
    int pct[N], n = 1;
    pct[0] = 0;  // (Auto)
    for (int i = 0; i < NA; i++)
        if (all[i] <= top) pct[n++] = all[i];
    char lb[N][48];
    const char *names[N];
    int cur = 0;
    for (int i = 0; i < n; i++) {
        const double part = i ? fmin(pct[i], top) / 100.0 : fmin(output_scale_lowest(full, up, 0), top / 100.0);
        const int shown = i ? pct[i] : (int)lround(part * 100);
        const char *what = i ? "" : "Auto, ";
        if (w > 0) snprintf(lb[i], sizeof lb[i], "%s%d%% (%.0f x %.0f)", what, shown, w * part, h * part);
        else if (i) snprintf(lb[i], sizeof lb[i], "%d%%", shown);
        else snprintf(lb[i], sizeof lb[i], "Auto");
        names[i] = lb[i];
        if (i && abs(pct[i] - g_settings.dyn_lowest) < abs(pct[cur] - g_settings.dyn_lowest)) cur = i;
    }
    if (!on) opt_disable_next();
    if (opt_choice(TR("Minimum resolution", "Resolução mínima"), &cur, names, n, 0,
                   TR("The least Dynamic resolution may draw, in percent of Render scale's width and height. Higher stays "
                      "sharper, lower holds the frame rate in heavier places. Auto chooses for your display.\nCPU: none. GPU: high.",
                      "O mínimo que a Resolução dinâmica pode desenhar, em porcentagem da largura e da altura da Escala de renderização. Mais "
                      "alto fica mais nítido, mais baixo segura a taxa de quadros em lugares mais pesados. Auto escolhe para a "
                      "sua tela.\nCPU: nenhum. GPU: alto."), false))
        g_settings.dyn_lowest = pct[cur];
#ifndef __APPLE__
    const bool dlss = g_settings.upscaler == UPSCALE_DLSS;
    if (on && up && dlss && in_game && g_settings.dyn_lowest && g_settings.dyn_lowest / 100.0 < vk_dlaa_least_share() - 0.005) {
        static char note[200];
        snprintf(note, sizeof note, TR("DLSS takes no less than %.0f%% while the resolution changes, so it stops there.",
                                       "O DLSS não aceita menos de %.0f%% enquanto a resolução muda, então ele para aí."), vk_dlaa_least_share() * 100);
        opt_note(note);
    }
#endif
}

// Output resolution: Native and the smaller sizes of this shape that the display reports (settings.c)
static void row_resolution(bool in_game, bool la) {
    (void)la;
    enum { N = 64 };
    struct Size { int w, h; } e[N];  // (0 x 0: Native)
    int sizes[62][2], ns = 0, nw = 0, nh = 0, n = 1, cur = 0;
    const bool known = settings_native(&nw, &nh);
    double ww = 0, wh = 0;  // Native as shown
    if (in_game) video_native(&ww, &wh);
    else if (known) ww = nw, wh = nh;
    if (known) ns = settings_res_sizes((int)lround(ww), (int)lround(wh), sizes, 62);  // (in a window: what fits it)
    e[0] = {0, 0};
    for (int i = 0; i < ns; i++) {
        if (sizes[i][0] == g_settings.res_w && sizes[i][1] == g_settings.res_h) cur = n;
        e[n++] = {sizes[i][0], sizes[i][1]};
    }
    char lb[N][64];
    const char *names[N];
    for (int i = 0; i < n; i++) {
        if (i) snprintf(lb[i], sizeof lb[i], "%d x %d", e[i].w, e[i].h);
        else if (wh > 0) snprintf(lb[i], sizeof lb[i], "%s (%.0f x %.0f)", TR("Native", "Nativa"), ww, wh);
        else snprintf(lb[i], sizeof lb[i], "%s", TR("Native", "Nativa"));
        names[i] = lb[i];
    }
    if (opt_choice(TR("Output resolution", "Resolução de saída"), &cur, names, n, 0,
                   TR("The size of the finished picture. Native is your display's own, and the sharpest. Smaller sizes your "
                      "display reports are enlarged by the Scaling filter: faster and blurrier. Your display's mode isn't "
                      "changed.\nCPU: none. GPU: high.",
                      "O tamanho da imagem final. Nativa é a da sua tela, e a mais nítida. Tamanhos menores que a sua tela "
                      "informa são ampliados pelo Filtro de ampliação: mais rápidos e mais borrados. O modo da sua tela não "
                      "muda.\nCPU: nenhum. GPU: alto."), false)) {
        // (an older file's N x is a size of its own, whatever this row says: the percent it comes to from here on)
        settings_render_set(render_pct_now(in_game, g_settings.res_mode));
        g_settings.res_w = e[cur].w, g_settings.res_h = e[cur].h;
    }
    if (g_settings.res_w && !cur) {
        static char note[200];
        snprintf(note, sizeof note, TR("No %d x %d for this window, display or shape: Native for now, your choice is kept.",
                                       "Sem %d x %d nesta janela, tela ou formato: Nativa por enquanto, sua escolha fica guardada."),
                 g_settings.res_w, g_settings.res_h);
        opt_note(note);
    }
}

// Render scale: Output resolution times this is what the upscaler puts out, or without one what is drawn
static void row_render_scale(bool in_game, bool la) {
    (void)la;
    static const int steps[] = {50, 60, 67, 75, 90, 100, 125, 150, 175, 200};
    enum { NS = sizeof steps / sizeof *steps, N = NS + 1 };
    const int now = render_pct_now(in_game, g_settings.res_mode);
    const bool own = g_default_res_mode != RES_MATCH;  // (a default that isn't Native)
    const int dpct = render_pct_now(in_game, g_default_res_mode);
    // (a percentage no step has - 25 from before, an older file's N x - is listed while it is the one set)
    int pct[N], n = 0;
    bool had = false;
    for (int i = 0; i < NS; i++) {
        if (!had && now <= steps[i]) { had = true; if (now < steps[i]) pct[n++] = now; }
        pct[n++] = steps[i];
    }
    if (!had) pct[n++] = now;
    // the size each comes to
    double w = 0, h = 0, rw = 0, rh = 0;  // (rw x rh: the one set, as it really is)
    if (!base_size(in_game, &w, &h)) w = h = 0;
    if (!scaled_size(in_game, &rw, &rh)) rw = rh = 0;
    char lb[N][64];
    const char *names[N];
    int cur = 0, def = 0;
    for (int i = 0; i < n; i++) {
        if (pct[i] == now) cur = i;
        if (pct[i] == (own ? dpct : 100)) def = i;
        const double sw = i == cur && rw > 0 ? rw : w * pct[i] / 100, sh = i == cur && rw > 0 ? rh : h * pct[i] / 100;
        if (w > 0) snprintf(lb[i], sizeof lb[i], "%d%% (%.0f x %.0f)", pct[i], sw, sh);
        else snprintf(lb[i], sizeof lb[i], "%d%%", pct[i]);
        names[i] = lb[i];
    }
    char d[900];
    int k = snprintf(d, sizeof d, "%s",
                     TR("How large the picture is against Output resolution, which it is then fitted to; with upscaling, what the "
                        "upscaler puts out, and it multiplies with Upscaling mode. Above 100% is sharper, but costs FPS and a "
                        "lot of video memory. Below 100% together with upscaling gets blurry quickly.",
                        "O tamanho da imagem em relação à Resolução de saída, à qual ela é depois ajustada; com upscaling, o que "
                        "o upscaling entrega, e ela se multiplica com o Modo do upscaling. Acima de 100% fica mais nítido, mas "
                        "custa FPS e muita memória de vídeo. Abaixo de 100% junto com upscaling fica borrado rápido."));
    if (in_game) {
        float sx, sy;
        renderer_get_scale(&sx, &sy);
        const bool hand = output_scale_handheld();
        k += snprintf(d + k, sizeof d - k, TR("\n\nThe 3D world is drawn at %.0f x %.0f now.", "\n\nO mundo 3D está sendo desenhado em %.0f x %.0f."),
                      (hand ? 1280 : 1920) * sx, (hand ? 720 : 1080) * sy);
    }
    snprintf(d + k, sizeof d - k, "\nCPU: %s. GPU: %s.", TR("none", "nenhum"), TR("high", "alto"));
    if (opt_choice(TR("Render scale", "Escala de renderização"), &cur, names, n, def, d, false)) {
        if (own && pct[cur] == dpct) g_settings.res_mode = g_default_res_mode, g_settings.res_auto = false;
        else settings_render_set(pct[cur]);
    }
}

enum { U_OFF, U_FSR2, U_FSR3, U_FSR4, U_DLSS, U_XESS };
// DLSS at its full size is DLAA: temporal_aa = dlaa with another upscaler (exec.c taa_kind), DLSS below that upscaler = dlss
static int upscaling_now(void) {
    return g_settings.upscaler == UPSCALE_DLSS || g_settings.taa == TAA_DLAA ? U_DLSS
         : g_settings.taa == TAA_FSR2 ? U_FSR2 : g_settings.taa == TAA_FSR3 ? U_FSR3 : g_settings.taa == TAA_FSR4 ? U_FSR4
         : g_settings.taa == TAA_XESS ? U_XESS : U_OFF;
}

// The Upscaling mode an upscaler starts in: Quality, or Performance for a 4K picture (1080 lines of it drawn). With
// Dynamic resolution Quality, which goes down to Performance by itself. Not once the player has chosen a mode for it, or had
// it on already: off and on again is the same picture
static bool g_up_mode_chosen[3];  // (FSR's, DLSS's, XeSS's)
static int up_slot(int k) { return k == U_DLSS ? 1 : k == U_XESS ? 2 : 0; }
static int upscaling_start(bool in_game) {
    double w, h;
    return !g_settings.up_dynamic && base_size(in_game, &w, &h) && h * render_pct_now(in_game, g_settings.res_mode) / 100 >= 2100 ? 50 : 67;
}

static void rows_upscaling(bool in_game, bool la) {
    (void)in_game;
#ifndef __APPLE__
    if (la) return;
    const int now = upscaling_now();
    const char *names[6];
    int kind[6], n = 0, cur = 0;
    auto add = [&](int k, const char *name) { if (k == now) cur = n; names[n] = name, kind[n++] = k; };
    add(U_OFF, TR("Off", "Desligado"));
    add(U_FSR2, "AMD FSR 2");
#ifdef __linux__
    if (now == U_FSR3 || vk_fsr3_available())  // (only where it is built in)
#endif
    add(U_FSR3, "AMD FSR 3.1");
#ifdef __linux__
    if (now == U_FSR4 || vk_fsr4_provider()) add(U_FSR4, "AMD FSR 4.1.2");  // (the player's own library: fsr4.cpp)
#else
    if (now == U_FSR4) cur = 2;  // (an ini from Linux: FSR 3.1 runs for it here)
#endif
    if (now == U_DLSS || nvidia_offered()) add(U_DLSS, "NVIDIA DLSS");
#ifdef _WIN32
    add(U_XESS, "Intel XeSS");
#define XESS_HELP(t) t
#else
    if (now == U_XESS) add(U_XESS, "Intel XeSS");  // (an ini from Windows: Intel has no library for this system, FSR runs for it)
#define XESS_HELP(t)
#endif
    if (opt_choice("Upscaling", &cur, names, n, 0,
                   TR("Draws the 3D world smaller and rebuilds a sharp picture from several frames, for more FPS. It also "
                      "smooths edges, so fences, leaves and thin lines stop flickering. The HUD stays sharp. FSR works on "
                      "every graphics card, and 3.1 leaves fewer trails behind moving things than 2. DLSS needs an NVIDIA "
                      "RTX card. " XESS_HELP("XeSS works on many newer cards of any brand and needs Intel's libxess.dll next to "
                      "lasrecomp.exe. ") "Off: the game's own, simpler smoothing.\nChoose how small under Upscaling mode.",
                      "Desenha o mundo 3D menor e reconstrói uma imagem nítida a partir de vários quadros, para mais FPS. "
                      "Também suaviza as bordas, então grades, folhas e linhas finas param de tremular. O HUD fica nítido. "
                      "O FSR funciona em qualquer placa de vídeo, e o 3.1 deixa menos rastros atrás de coisas em movimento "
                      "do que o 2. O DLSS precisa de uma placa NVIDIA RTX. "
                      XESS_HELP("O XeSS funciona em muitas placas mais novas de qualquer marca e precisa do libxess.dll da Intel ao "
                      "lado do lasrecomp.exe. ") "Desligado: a suavização do próprio jogo, mais "
                      "simples.\nEscolha o quanto em Modo do upscaling."))) {
        const int k = kind[cur], start = upscaling_start(in_game);
        if (now != U_OFF) g_up_mode_chosen[up_slot(now)] = true;
        if (k == U_DLSS) {
            g_settings.upscaler = UPSCALE_DLSS, g_settings.upscaler_auto = false;
            if (now != k && g_settings.dlss_render == 67 && !g_up_mode_chosen[1]) g_settings.dlss_render = start;
        } else {
            if (g_settings.upscaler == UPSCALE_DLSS) g_settings.upscaler = UPSCALE_SHARP, g_settings.upscaler_auto = false;
            const bool fsr = k == U_FSR2 || k == U_FSR3 || k == U_FSR4;
            const bool less = now == U_OFF || (now == U_DLSS && g_settings.taa != TAA_DLAA) || (now == U_XESS && g_settings.xess_render < 100);
            if (fsr && now != k && less && g_settings.taa_render == 100 && !g_up_mode_chosen[0])
                g_settings.taa_render = start;  // (turned on for FPS: not Native AA)
            if (k == U_XESS && now != k && g_settings.xess_render == 59 && !g_up_mode_chosen[2])
                g_settings.xess_render = start == 50 ? 43 : 59;  // (Intel's Performance and Quality)
            g_settings.taa = k == U_FSR2 ? TAA_FSR2 : k == U_FSR3 ? TAA_FSR3 : k == U_FSR4 ? TAA_FSR4 : k == U_XESS ? TAA_XESS : TAA_GAME;
        }
    }
    const int k = kind[cur];
    const bool dlaa = g_settings.taa == TAA_DLAA && g_settings.upscaler != UPSCALE_DLSS;
    if (vk_taa_up_stopped())
        opt_note(TR("Stopped after an error (details in the log): Render scale counts as 100% at most meanwhile. Change its "
                    "settings to start it again.",
                    "Parou após um erro (detalhes no log): enquanto isso, a Escala de renderização vale no máximo 100%. Mude as "
                    "configurações dele para iniciar de novo."));
    else if (k == U_DLSS && !vk_dlaa_available()) dlss_note(dlaa);
#ifdef _WIN32
    else if (k == U_FSR3) fsr3_note();
    else if (k == U_XESS) xess_note();
#else
    else if (k == U_XESS)
        opt_note(TR("XeSS isn't running (FSR is used). Intel has it for Windows only.",
                    "O XeSS não está ativo (o FSR é usado). A Intel só o oferece para Windows."));
    else if (k == U_FSR3 && !vk_fsr3_available())
        opt_note(TR("FSR 3.1 isn't running (FSR 2 is used). This card or driver didn't start it.",
                    "O FSR 3.1 não está ativo (o FSR 2 é usado). Esta placa ou driver não o iniciou."));
    else if (k == U_FSR4 && !vk_fsr4_available())
        opt_note(TR("FSR 4.1.2 isn't running, so an older FSR is used. It needs a game restart the first time. libamd_fidelityfx_upscaler_vk.so and the fsr4-assets "
                    "folder must be next to lasrecomp, and the GPU must support cooperative matrix and shader float8.",
                    "O FSR 4.1.2 não está ativo, então um FSR anterior é usado. Na primeira vez, precisa reiniciar o jogo. O libamd_fidelityfx_upscaler_vk.so e a pasta "
                    "fsr4-assets precisam estar ao lado do lasrecomp, e a GPU precisa ter suporte a cooperative matrix e "
                    "shader float8."));
#endif
#else
    (void)la;
#endif
}

// Upscaling mode: how small the 3D world is drawn against Render scale's size; grey while Upscaling is off
static void row_upscaling_quality(bool in_game, bool la) {
#ifndef __APPLE__
    const int k = upscaling_now();
    if (la) return;
    const bool dlaa = g_settings.taa == TAA_DLAA && g_settings.upscaler != UPSCALE_DLSS;
    // The share of the Resolution it is drawn at (exec.c vk_taa_render_share), by AMD's, NVIDIA's and Intel's own names
    // (Intel's are one step off the others': what they call Quality, 1.5 times, is its Ultra Quality)
    static const int fsr_pct[] = {100, 67, 59, 50}, dlss_pct[] = {100, 67, 58, 50, 33};
    const char *mode[] = {TR("Native AA", "AA nativo"), TR("Quality", "Qualidade"), TR("Balanced", "Equilibrado"),
                          TR("Performance", "Desempenho"), TR("Ultra Performance", "Ultra desempenho")};
    const char *xess_mode_names[XESS_MODES] = {mode[0], TR("Ultra Quality Plus", "Ultra Quality Plus"), TR("Ultra Quality", "Ultra Quality"),
                                               mode[1], mode[2], mode[3], mode[4]};
    int xess_pct[XESS_MODES];
    for (int i = 0; i < XESS_MODES; i++) xess_pct[i] = xess_modes[i].pct;
    const bool xess = k == U_XESS;
    const char *const *name = xess ? xess_mode_names : mode;
    const int *pct = xess ? xess_pct : k == U_DLSS ? dlss_pct : fsr_pct, np = xess ? XESS_MODES : k == U_DLSS ? 5 : 4;
    int share = xess ? g_settings.xess_render : k == U_DLSS ? (dlaa ? 100 : g_settings.dlss_render) : g_settings.taa_render, q = k == U_DLSS && !dlaa && share < 100 ? 1 : 0;
    for (int i = q; i < np; i++) if (abs(share - pct[i]) < abs(share - pct[q])) q = i;
    char lb[XESS_MODES][64];
    const char *qs[XESS_MODES];
    double w = 0, h = 0;  // (Render scale's size; off: the saved mode without one)
    if (k == U_OFF || !scaled_size(in_game, &w, &h)) w = h = 0;
    for (int i = 0; i < np; i++) {
        const int p = i ? pct[i] : 100;  // (Native AA draws all of it)
        const double part = !i ? 1 : xess ? xess_share(pct[i], (uint32_t)lround(w), (uint32_t)lround(h), 0) : pct[i] / 100.0;
        if (w > 0) snprintf(lb[i], sizeof lb[i], "%s, %d%% (%.0f x %.0f)", name[i], p, w * part, h * part);
        else snprintf(lb[i], sizeof lb[i], "%s, %d%%", name[i], p);
        qs[i] = lb[i];
    }
    if (k == U_OFF) opt_disable_next();
    if (opt_choice(TR("Upscaling mode", "Modo do upscaling"), &q, qs, np, xess ? 3 : 1,
                   xess ? TR("How small the 3D world is drawn before Upscaling rebuilds it. Ultra Quality Plus is the sharpest that "
                             "raises the FPS, Ultra Performance the fastest and blurriest. Intel's names are one step off: its "
                             "Quality draws as small as Balanced with FSR and DLSS. Native AA doesn't draw smaller: it only "
                             "smooths edges, and costs FPS.",
                             "O quão pequeno o mundo 3D é desenhado antes de o Upscaling reconstruí-lo. Ultra Quality Plus é a "
                             "mais nítida que aumenta o FPS, Ultra desempenho a mais rápida e borrada. Os nomes da Intel ficam um "
                             "passo adiante: a Qualidade dela desenha tão pequeno quanto o Equilibrado do FSR e do DLSS. AA nativo "
                             "não desenha menor: só suaviza as bordas, e custa FPS.") :
                   TR("How small the 3D world is drawn before Upscaling rebuilds it. Quality is the sharpest that raises the "
                      "FPS, Performance the fastest and blurriest. Native AA doesn't draw smaller: it only smooths edges, "
                      "and costs FPS (with DLSS this is DLAA).",
                      "O quão pequeno o mundo 3D é desenhado antes de o Upscaling reconstruí-lo. Qualidade é a mais nítida "
                      "que aumenta o FPS, Desempenho a mais rápida e borrada. AA nativo não desenha menor: só suaviza as "
                      "bordas, e custa FPS (no DLSS, é o DLAA)."), false)) {
        g_up_mode_chosen[up_slot(k)] = true;
        if (xess) g_settings.xess_render = pct[q];
        else if (k != U_DLSS) g_settings.taa_render = pct[q];
        else {
            g_settings.upscaler_auto = false;
            if (q == 0 && g_settings.up_dynamic) g_settings.upscaler = UPSCALE_DLSS, g_settings.dlss_render = 100, g_settings.taa = TAA_GAME;
            else if (q == 0) g_settings.upscaler = UPSCALE_SHARP, g_settings.taa = TAA_DLAA;
            else {
                if (g_settings.taa == TAA_DLAA) g_settings.taa = TAA_GAME;
                g_settings.upscaler = UPSCALE_DLSS, g_settings.dlss_render = pct[q];
            }
        }
    }
#else
    (void)in_game, (void)la;
#endif
}

// How a picture smaller than the window is enlarged (UPSCALE_*; DLSS and FSR 2 and newer rebuild it themselves)
static void row_scaling_filter(bool in_game, bool la) {
    (void)in_game;
#ifdef __APPLE__
    const char *names[] = {TR("Bilinear", "Bilinear"), "MetalFX"};
#else
    const char *names[] = {TR("Bilinear", "Bilinear"), "AMD FSR 1"};
#endif
    int f = g_settings.upscaler == UPSCALE_BILINEAR ? 0 : 1;
    if (g_settings.upscaler == UPSCALE_DLSS && !la) opt_disable_next();  // (Link's Awakening has no Upscaling row to leave it by)
    if (opt_choice(TR("Scaling filter", "Filtro de ampliação"), &f, names, 2, g_default_upscaler == UPSCALE_BILINEAR ? 0 : 1,
                   TR("How a picture smaller than your display is enlarged at the end. Bilinear: simple and softer. The other "
                      "one is sharper. Does nothing at native resolution.",
                      "Como uma imagem menor que a sua tela é ampliada no final. Bilinear: simples e mais suave. O outro é "
                      "mais nítido. Não faz nada na resolução nativa.")))
        g_settings.upscaler = f ? UPSCALE_SHARP : UPSCALE_BILINEAR, g_settings.upscaler_auto = false;
}

// Draw distance, People & Pokémon distance and City detail distance as one (each on its own under Advanced)
static void view_distance_set(int pct) {
    g_settings.draw_dist = g_settings.appear_dist = g_settings.load_dist = pct;
    launcher_drawdist_kick(), launcher_popin_kick();
}
static int view_distance(void) {  // (0: they differ)
    const int d = g_settings.draw_dist;
    return g_settings.appear_dist == d && g_settings.load_dist == d ? d : 0;
}
static void row_view_distance(bool in_game, bool la) {
    extern bool g_za_frame_hook;
    if (la || (in_game && !g_za_frame_hook)) return;
    static const int pct[] = {100, 150, 200, 300};
    const char *names[] = {"Original", "1.5x", "2x", "3x", TR("Custom", "Personalizada")};
    int cur = 4;
    for (int i = 0; i < 4; i++) if (view_distance() == pct[i]) cur = i;
    if (opt_choice(TR("View distance", "Distância de visão"), &cur, names, cur == 4 ? 5 : 4, 0,
                   TR("How far away buildings, people and Pokémon are drawn, appear and keep their detail. Farther means less "
                      "popping up in front of you. The three distances it sets can be changed one by one under Advanced. Before game version 2.0.2 it needs a game restart.\n"
                      "CPU: medium at 2x, high at 3x. GPU: low.",
                      "Até que distância prédios, pessoas e Pokémon são desenhados, surgem e mantêm os detalhes. Mais longe "
                      "significa menos coisas surgindo na sua frente. As três distâncias que ela muda podem ser ajustadas "
                      "uma a uma em Avançado. Antes da versão 2.0.2 do jogo, precisa reiniciar o jogo.\nCPU: médio em 2x, alto em 3x. GPU: baixo.")) && cur < 4)
        view_distance_set(pct[cur]);
}

// What the preset sets, in this order. Resolution, upscaling, the frame rate, the textures, Bloom, Menu & cutscene blur and the
// looks of taste (Vivid water, Detailed clouds, Sharpening) are the player's own: it leaves them alone.
struct VideoPreset { int shadows, soft, contact, ao, gi, reflections, depth, caustics, view, detail, people; };
static const VideoPreset k_presets[] = {
    {1, 0, 0, 0, 0, 0, 0, 0, 100, 0, 20},  // Original: as on the Switch
    {2, 0, 0, 1, 0, 1, 0, 0, 100, 0, 20},  // Medium
    {2, 1, 1, 2, 1, 1, 1, 0, 150, 0, 25},  // High
    {4, 1, 1, 3, 3, 1, 1, 1, 200, 1, 30},  // Ultra
};
static VideoPreset preset_now(void) {
    return {g_settings.shadow_res < 1 ? 1 : g_settings.shadow_res, g_settings.soft_shadows, g_settings.contact_shadows,
            g_settings.gtao, g_settings.ssgi, g_settings.water_ssr, g_settings.water_depth, g_settings.water_caustics, view_distance(),
            g_settings.full_detail, g_settings.people_limit};
}
static void preset_set(const VideoPreset *p) {
    const bool detail = g_settings.full_detail;
    g_settings.shadow_res = p->shadows, g_settings.soft_shadows = p->soft;
    g_settings.contact_shadows = p->contact, g_settings.gtao = p->ao, g_settings.ssgi = p->gi, g_settings.water_ssr = p->reflections;
    g_settings.water_depth = p->depth, g_settings.water_caustics = p->caustics, g_settings.full_detail = p->detail;
    g_settings.people_limit = p->people;
    view_distance_set(p->view);
    if (g_settings.full_detail && !detail) launcher_maxlod_kick();
}
static void row_preset(bool in_game, bool la) {
    (void)in_game, (void)la;
    enum { NP = sizeof k_presets / sizeof *k_presets, DECK = 1, N = NP + 1 };  // (DECK: its place in the row)
    const char *all[] = {TR("Original (Switch)", "Original (Switch)"), TR("Medium", "Médio"), TR("High", "Alto"), "Ultra"};
    // One more, after Original: the Steam Deck's (settings.c deck_values), all of them, the resolution and the frame limit
    // too. On every PC, for other handhelds; only a Deck starts with it by itself.
    const char *names[N + 1];
    const VideoPreset now = preset_now();
    int cur = N;
    for (int i = 0, at = 0; i < N; i++) {
        if (i == DECK) { names[i] = "Steam Deck"; if (settings_deck_matches()) cur = i; continue; }
        names[i] = all[at];
        if (!memcmp(&now, &k_presets[at++], sizeof now)) cur = i;
    }
    names[N] = TR("Custom", "Personalizado");
    const char *help = TR("Sets the options of this page together. Original looks as on the Switch and is the fastest. From Medium to "
                          "Ultra each step looks better and costs FPS. Custom: your own mix.\n\n"
                          "Steam Deck: the best mix measured on one, and a good start for other handhelds. It also sets Output "
                          "resolution Native, Render scale 100%, no upscaling or frame generation, 45 FPS (LCD model: 40, "
                          "before game version 2.0.2: 30), V-Sync Fast, Anti-aliasing, Texture filtering, "
                          "Ambient occlusion range, Reflection method and Shadow sharpness.\n\n"
                          "No preset changes Textures, Sharpening, Menu & cutscene blur, Bloom, Vivid water or Detailed clouds.",
                          "Ajusta juntas as opções desta página. Original é como no Switch e é a mais rápida. De Médio a Ultra, cada "
                          "passo fica mais bonito e custa FPS. Personalizado: a sua própria mistura.\n\n"
                          "Steam Deck: a melhor mistura medida em um, e um bom começo para outros portáteis. Também ajusta a "
                          "Resolução de saída Nativa, a Escala de renderização em 100%, "
                          "sem upscaling nem geração de quadros, 45 FPS (modelo LCD: 40, antes da versão 2.0.2 do jogo: 30), V-Sync Rápido, Anti-aliasing, "
                          "Filtragem de texturas, Alcance da oclusão, Método de reflexo e Nitidez das sombras.\n\n"
                          "Nenhuma muda Texturas, Nitidez, Desfoque em menus e cenas, Bloom, Água vívida ou Nuvens detalhadas.");
    if (!opt_choice(TR("Graphics preset", "Predefinição gráfica"), &cur, names, cur == N ? N + 1 : N, settings_deck_model() ? DECK : 0, help) || cur == N) return;
    if (cur == DECK) {
        settings_deck_enter();
        launcher_drawdist_kick(), launcher_popin_kick();
    } else {
        settings_deck_leave();
        preset_set(&k_presets[cur - (cur > DECK)]);
    }
}
