// The recommended video settings' window (video_recommend.h)
#include <math.h>
#include <string>

#include "imgui.h"
#include "video_recommend.h"
#include "../nvn/vulkan/xess_rules.h"

#define TR UI_TR
extern "C" void menu_fullscreen_apply(void);  // menu.mm
extern "C" bool am_wants_handheld(void);  // runtime/services/am.c
extern "C" void rt_launcher_log(const char *fmt, ...);  // runtime/launcher_log.c
#ifndef __APPLE__
extern "C" bool vk_dlaa_available(void), vk_dlaa_wanted(void), vk_dlss_there(void);  // runtime/nvn/vulkan/dlaa.c
extern "C" bool vk_taa_upscaling(void), vk_taa_up_stopped(void);                     // runtime/nvn/vulkan/exec.c
// (not started yet with its file there: it starts with the next game, on an NVIDIA card)
bool video_dlss_runs(bool in_game) {
    return vk_dlaa_available() || (!in_game && !vk_dlaa_wanted() && vk_dlss_there() && (!g_gpu_vendor || g_gpu_vendor == 0x10de));
}
#endif

int video_size_lines(int size, bool whole) {
    return size == RES_X15 || (size >= 1 && size <= 4) ? settings_fixed_lines(size, !whole, am_wants_handheld()) : 0;
}
// "Quality", with XeSS Intel's names (menu_video.h)
static const char *mode_name(int up, int share) {
    if (up == VUP_XESS && share && share < 100) share = share >= 72 ? 101 : share >= 63 ? 102 : share >= 55 ? 63 : share >= 47 ? 54 : share >= 38 ? 42 : 33;  // (Intel's names are one step off: menu_video.h)
    return !share ? TR("Dynamic", "Dinâmico") : share == 101 ? TR("Ultra Quality Plus", "Ultra Quality Plus") : share == 102 ? TR("Ultra Quality", "Ultra Quality")
         : share >= 100 ? TR("Native AA", "AA nativo") : share >= 63 ? TR("Quality", "Qualidade")
         : share >= 54 ? TR("Balanced", "Equilibrado") : share >= 42 ? TR("Performance", "Desempenho")
                                                       : TR("Ultra Performance", "Ultra desempenho");
}
std::string video_up_text(int up, int share, bool full) {
    static const char *const names[] = {"", "FSR 2", "FSR 3.1", "FSR 4.1.2", "DLSS", "XeSS"};
    if (up == VUP_OFF) return TR("Off", "Desligado");
    if (full) return std::string(up == VUP_DLSS ? "NVIDIA " : up == VUP_XESS ? "Intel " : "AMD ") + names[up];
    return std::string(names[up]) + " " + mode_name(up, share);
}
static std::string dims_text(double w, double h) {
    char b[48];
    snprintf(b, sizeof b, "%.0f x %.0f", w, h);
    return b;
}
bool video_drawn_whole(int up, int share) { return up == VUP_OFF || share == 100; }
// F1 > Display's Render scale and Upscaling mode for that picture: "150% (2880 x 1620)", "Quality, 67% (1930 x 1085)"
static void video_sizes(const VideoSize &z, int up, int share, std::string &scale, std::string &mode) {
    scale = std::to_string(z.pct) + "% (" + dims_text(z.w, z.h) + ")";
    if (up == VUP_OFF) { mode = "-"; return; }
    const double part = up == VUP_XESS && share < 100 ? xess_share(share, (uint32_t)lround(z.w), (uint32_t)lround(z.h), 0) : share / 100.0;
    mode = std::string(mode_name(up, share)) + ", " + std::to_string(share) + "% (" + dims_text(z.w * part, z.h * part) + ")";
}
// Output resolution: "Native (3840 x 2160)", or a smaller one
static std::string out_text(const VideoSize &z) {
    const std::string d = dims_text(z.out_w, z.out_h);
    return z.out == OUT_NATIVE ? std::string(TR("Native", "Nativa")) + " (" + d + ")"
         : z.out == OUT_FULLSCREEN ? d + TR(" (full screen)", " (tela cheia)") : d;
}
std::string video_fps_text(int fps) {
    return fps >= 1000 ? TR("Uncapped", "Sem limite") : std::to_string(fps) + " FPS";
}

int video_window(float s, float font, bool asked, bool in_game) {
    const ImVec2 ds = ImGui::GetIO().DisplaySize;
    ImGui::SetNextWindowPos(ImVec2(ds.x * 0.5f, ds.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(fminf(ds.x * 0.8f, (asked ? 760 : 900) * s), 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(36 * s, 28 * s));  // (as launcher.mm begin_question)
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 16 * s);
    ImGui::PushStyleColor(ImGuiCol_PopupBg, ImVec4(0.03f, 0.07f, 0.12f, asked ? 0.97f : 1));  // (F1's page has text right behind it)
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.95f, 0.71f, 0.27f, 0.5f));
    const bool open = ImGui::BeginPopupModal(VIDEO_WINDOW, NULL, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                                             ImGuiWindowFlags_NoMove | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings);
    ImGui::PopStyleColor(2);
    ImGui::PopStyleVar(2);
    if (!open) return VIDEO_OPEN;
    ImGui::SetWindowFontScale(font);
    const VideoRec *r = &g_video_rec;
    bool dlss = true, fsr = true, stopped = false;
#ifndef __APPLE__
    dlss = video_dlss_runs(in_game);
    if (in_game) fsr = vk_taa_upscaling(), stopped = vk_taa_up_stopped();
#endif
    // (what the player chose, and what is drawn: an upscaler that doesn't run leaves the picture whole)
    const int chosen = settings_video_now(settings_video_any_rate()).up;
    const VideoChoice now = settings_video_drawn(settings_video_any_rate(), dlss, fsr);
    const bool used = !asked && settings_video_in_use();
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
        std::string scale, mode, my_scale, my_mode, my_up = video_up_text(now.up, now.share, true);
        const VideoSize best = settings_video_rec_size(), mine = settings_video_size(now.size, !video_drawn_whole(now.up, now.share), stopped);
        video_sizes(best, r->up, r->share, scale, mode);
        video_sizes(mine, now.up, now.share, my_scale, my_mode);
        if (g_settings.up_dynamic) my_scale += TR(", Dynamic", ", Dinâmica");
        if (now.up == VUP_OFF && chosen != VUP_OFF) my_up = video_up_text(chosen, 100, true) + TR(" (not running)", " (não está rodando)");
        const char *const off_on[] = {TR("Off", "Desligado"), TR("On", "Ligado")};
        row(TR("Fullscreen", "Tela cheia"), off_on[1], off_on[g_settings.fullscreen]);
        row(TR("Output resolution", "Resolução de saída"), out_text(best), out_text(mine));
        row(TR("Render scale", "Escala de renderização"), scale, my_scale);
        row("Upscaling", video_up_text(r->up, r->share, true), my_up);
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
        const bool full = g_settings.fullscreen;
        if (pick == VIDEO_USED) settings_video_apply_recommended();
        if (g_settings.fullscreen != full) menu_fullscreen_apply();
        rt_launcher_log("[%s] recommended video settings %s\n", asked ? "launcher" : "menu", pick == VIDEO_USED ? "applied" : "declined");
        settings_video_answered(pick == VIDEO_USED);
        settings_save();
    }
    if (pick != VIDEO_OPEN) ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
    return pick;
}
