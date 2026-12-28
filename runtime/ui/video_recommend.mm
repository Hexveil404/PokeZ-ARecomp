// The recommended video settings' window (video_recommend.h)
#include <math.h>
#include <string>

#include "imgui.h"
#include "video_recommend.h"

#define TR UI_TR
extern "C" bool am_wants_handheld(void);  // runtime/services/am.c
extern "C" void rt_launcher_log(const char *fmt, ...);  // runtime/launcher_log.c
#ifndef __APPLE__
extern "C" bool vk_dlaa_available(void);  // runtime/nvn/vulkan/dlaa.c
#endif

int video_size_lines(int size, bool whole) {
    return size == RES_X15 || (size >= 1 && size <= 4) ? settings_fixed_lines(size, !whole, am_wants_handheld()) : 0;
}
// "Quality"
static const char *mode_name(int up, int share) {
    return !share ? TR("Dynamic", "Dinâmico") : share >= 100 ? TR("Native AA", "AA nativo") : share >= 63 ? TR("Quality", "Qualidade")
         : share >= 54 ? TR("Balanced", "Equilibrado") : share >= 42 ? TR("Performance", "Desempenho")
                                                       : TR("Ultra Performance", "Ultra desempenho");
}
std::string video_up_text(int up, int share, bool full) {
    static const char *const names[] = {"", "FSR 2", "FSR 3.1", "FSR 4.1.2", "DLSS"};
    if (up == VUP_OFF) return TR("Off", "Desligado");
    if (full) return std::string(up == VUP_DLSS ? "NVIDIA " : "AMD ") + names[up];
    return std::string(names[up]) + " " + mode_name(up, share);
}
static std::string dims_text(double w, double h) {
    char b[48];
    snprintf(b, sizeof b, "%.0f x %.0f", w, h);
    return b;
}
bool video_drawn_whole(int up, int share) { return up == VUP_OFF || share == 100; }
// F1 > Display's Render scale and Upscaling mode for a Native of w x h, a size (RES_*) and an upscaler's quality: "150%
// (2880 x 1620)", "Quality, 67% (1929 x 1085)". mine: the player's own, with their Output resolution
static void video_sizes(int w, int h, int size, int up, int share, bool mine, std::string &scale, std::string &mode, std::string *out = nullptr) {
    int bw, bh;
    const int lines = video_size_lines(size, video_drawn_whole(up, share));
    const int pct = lines ? (int)lround(lines * 100.0 / h) : settings_render_pct(size);
    const bool small = mine && settings_res_box(w, h, &bw, &bh) && bh < h;
    if (small) w = bw, h = bh;
    if (small && out) *out = dims_text(w, h);
    const double sw = w * pct / 100.0, sh = h * pct / 100.0;
    scale = std::to_string(pct) + "% (" + dims_text(sw, sh) + ")";
    if (up == VUP_OFF) { mode = "-"; return; }
    const double part = share / 100.0;
    mode = std::string(mode_name(up, share)) + ", " + std::to_string(share) + "% (" + dims_text(sw * part, sh * part) + ")";
}
std::string video_fps_text(int fps) {
    return fps >= 1000 ? TR("Uncapped", "Sem limite") : std::to_string(fps) + " FPS";
}

int video_window(float s, float font, bool asked, int w, int h) {
    const ImVec2 ds = ImGui::GetIO().DisplaySize;
    ImGui::SetNextWindowPos(ImVec2(ds.x * 0.5f, ds.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(fminf(ds.x * 0.8f, (asked ? 760 : 900) * s), 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(36 * s, 28 * s));  // (as launcher.mm begin_question)
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 16 * s);
    ImGui::PushStyleColor(ImGuiCol_PopupBg, ImVec4(0.03f, 0.07f, 0.12f, 0.97f));
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.95f, 0.71f, 0.27f, 0.5f));
    const bool open = ImGui::BeginPopupModal(VIDEO_WINDOW, NULL, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                                             ImGuiWindowFlags_NoMove | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings);
    ImGui::PopStyleColor(2);
    ImGui::PopStyleVar(2);
    if (!open) return VIDEO_OPEN;
    ImGui::SetWindowFontScale(font);
    const VideoRec *r = &g_video_rec;
    const VideoChoice now = settings_video_now(settings_video_any_rate());
    const bool used = !asked && settings_video_in_use();
    if (w <= 0 || h <= 0) { if (!settings_native(&w, &h)) w = r->w, h = r->h; }
    ImGui::PushTextWrapPos(0);
    ImGui::TextUnformatted(TR("Recommended video settings for your PC", "Configurações de vídeo recomendadas para o seu PC"));
    ImGui::Spacing();
    ImGui::TextDisabled("%s (%s %s)", r->gpu, TR("profile", "perfil"), video_profile_name(r->profile, settings_ui_portuguese()));
    ImGui::Spacing();
    if (ImGui::BeginTable("##rec", 3, ImGuiTableFlags_SizingStretchProp)) {
        auto row = [](const char *what, const std::string &rec, const std::string &mine) {
            ImGui::TableNextColumn(), ImGui::TextDisabled("%s", what);
            ImGui::TableNextColumn(), ImGui::TextUnformatted(rec.c_str());
            ImGui::TableNextColumn(), ImGui::TextDisabled("%s", mine.c_str());
        };
        row("", TR("Recommended", "Recomendado"), TR("Now", "Agora"));
        // (as F1 > Display has them. Upscaling mode: the saved one, also while Dynamic moves it)
        const int share = now.up == VUP_DLSS
                        ? (g_settings.upscaler == UPSCALE_DLSS ? g_settings.dlss_render : 100) : g_settings.taa_render;
        std::string scale, mode, my_scale, my_mode, my_out;
        video_sizes(w, h, r->size, r->up, r->share, false, scale, mode);
        video_sizes(w, h, g_settings.res_mode, now.up, share, true, my_scale, my_mode, &my_out);
        if (g_settings.up_dynamic) my_scale += TR(", Dynamic", ", Dinâmica");
        if (!my_out.empty()) row(TR("Output resolution", "Resolução de saída"), TR("Native", "Nativa"), my_out);
        row(TR("Render scale", "Escala de renderização"), scale, my_scale);
        row("Upscaling", video_up_text(r->up, r->share, true), video_up_text(now.up, share, true));
        row(TR("Upscaling mode", "Modo do upscaling"), mode, my_mode);
        row(TR("Frame limit", "Limite de quadros"), video_fps_text(r->fps), video_fps_text(now.fps));
        const char *const tf[] = {TR("Game's", "Do jogo"), TR("High", "Alta")};
        row(TR("Texture filtering", "Filtragem de texturas"), tf[r->aniso16], tf[g_settings.aniso16]);
        // (DLSS and FSR smooth the edges themselves: only said where it changes)
        if (r->up != VUP_OFF && g_settings.antialias != AA_OFF)
            row("Anti-aliasing", TR("Off", "Desligado"), "SMAA");
        ImGui::EndTable();
    }
    ImGui::Spacing();
    if (r->share < 100)
        ImGui::TextUnformatted(TR("Upscaling draws the 3D world smaller and rebuilds a sharp picture from it.",
                                  "O Upscaling desenha o mundo 3D menor e reconstrói uma imagem nítida a partir dele."));
#ifndef __APPLE__
    // (started without NGX: device.c recommend_video took DLSS by the card, its driver and the file)
    if (r->up == VUP_DLSS && !vk_dlaa_available())
        ImGui::TextUnformatted(r->share < 100 ? TR("DLSS needs a game restart. Until then the 3D world is drawn whole, which is slower.",
                                                   "O DLSS precisa reiniciar o jogo. Até lá o mundo 3D é desenhado inteiro, o que é mais lento.")
                                              : TR("DLSS needs a game restart.", "O DLSS precisa reiniciar o jogo."));
#endif
    if (r->dlss_missing) {  // (said once, here: which file and where. dlaa.c looks for it there)
#ifdef _WIN32
        ImGui::TextUnformatted(TR("Your card can also use NVIDIA DLSS: put NVIDIA's nvngx_dlss.dll next to lasrecomp.exe.",
                                  "Sua placa também pode usar o NVIDIA DLSS: coloque o nvngx_dlss.dll da NVIDIA ao lado do lasrecomp.exe."));
#else
        ImGui::TextUnformatted(TR("Your card can also use NVIDIA DLSS: put NVIDIA's libnvidia-ngx-dlss.so.<version> in the data folder.",
                                  "Sua placa também pode usar o NVIDIA DLSS: coloque o libnvidia-ngx-dlss.so.<versão> da NVIDIA na pasta de dados."));
#endif
    }
    if (used)
        ImGui::TextUnformatted(TR("You already use these settings.", "Você já usa essas configurações."));
    else
        ImGui::TextDisabled("%s", TR("You can change this any time in Settings.", "Dá para mudar quando quiser em Configurações."));
    ImGui::PopTextWrapPos();
    ImGui::Dummy(ImVec2(0, 14 * s));
    const float bw = 300 * s, bh = 44 * s, gap = 20 * s;
    int pick = VIDEO_OPEN;
    ImGui::SetCursorPosX((ImGui::GetWindowWidth() - (used ? bw : 2 * bw + gap)) * 0.5f);
    if (used) {
        if (ImGui::Button(TR("Close", "Fechar"), ImVec2(bw, bh))) pick = VIDEO_CLOSED;
        ImGui::SetItemDefaultFocus();
    } else {
        if (ImGui::Button(TR("Use the recommended", "Usar as recomendadas"), ImVec2(bw, bh))) pick = VIDEO_USED;
        ImGui::SetItemDefaultFocus();  // (after the button: else the first Right only got to it, and Enter took it)
        ImGui::SameLine(0, gap);
        if (ImGui::Button(TR("Keep mine", "Manter as minhas"), ImVec2(bw, bh))) pick = VIDEO_KEPT;
    }
    if (!asked && pick == VIDEO_OPEN && !ImGui::IsWindowAppearing() &&
        (ImGui::IsKeyPressed(ImGuiKey_Escape, false) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false)))
        pick = VIDEO_CLOSED;
    if (pick == VIDEO_USED || pick == VIDEO_KEPT) {
        if (pick == VIDEO_USED) settings_video_apply_recommended();
        rt_launcher_log("[%s] recommended video settings %s\n", asked ? "launcher" : "menu", pick == VIDEO_USED ? "applied" : "declined");
        settings_video_answered();
        settings_save();
    }
    if (pick != VIDEO_OPEN) ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
    return pick;
}
