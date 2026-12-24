// Included by launcher.mm. (test) LARECOMP_LAUNCHER_SCRIPT drives the start screen the way a player does, with keys, and
// takes pictures on the way; steps separated by ';', one after the other:
//   page <n>|play     Settings on tab n (0 Video)        focus <text>   the cursor on the row whose label starts so
//   key <name>        down up left right enter esc       wait <ms>
//   shot <file.png>   the window                         play           what PLAY does            exit
//   until <what>      the HD texture pack (launcher_hdpack.h): make, idle, or a percent reached while it is made
// e.g. "page 0;wait 500;focus Make the HD;key enter;wait 300;shot build/ask.png;exit"
#include <sstream>
static std::string g_script_shot;  // (this frame's picture)
static bool g_script_exit, g_script_play;
static void script_frame(void) {
    static std::vector<std::string> steps;
    static size_t at;
    static uint64_t since;
    static ImGuiKey down = ImGuiKey_None;
    static bool init;
    if (!init) {
        init = true;
        std::stringstream in(getenv("LARECOMP_LAUNCHER_SCRIPT") ? getenv("LARECOMP_LAUNCHER_SCRIPT") : "");
        for (std::string s; std::getline(in, s, ';');) steps.push_back(s);
        since = plat_now_ns();
    }
    if (down != ImGuiKey_None) { ImGui::GetIO().AddKeyEvent(down, false), down = ImGuiKey_None; return; }
    if (at >= steps.size()) return;
    const std::string &s = steps[at];
    const size_t sp = s.find(' ');
    const std::string cmd = s.substr(0, sp), arg = sp == std::string::npos ? "" : s.substr(sp + 1);
    if (cmd == "wait") { if (plat_now_ns() - since < strtoull(arg.c_str(), NULL, 10) * 1000000ull) return; }
    else if (cmd == "until") {
        const int now = g_hdp_now;
        if (arg == "make" ? now != HDP_MAKE : arg == "idle" ? now != HDP_IDLE : now != HDP_IDLE && !(now == HDP_MAKE && hdp_status().pct >= atoi(arg.c_str()))) return;
    } else if (s == "page play") g_tab = TAB_PLAY;
    else if (cmd == "page") g_tab = TAB_SETTINGS, menu_tabs_focus(true), g_tab_request_ext = atoi(arg.c_str());
    else if (cmd == "focus") {
        int row = -1;
        for (int i = 0; i < opt_row_count() && row < 0; i++)
            if (!strncasecmp(opt_row_label(i), arg.c_str(), arg.size())) row = i;
        rt_launcher_log("[script] %s: row %d\n", s.c_str(), row);
        if (row >= 0) opt_focus_row(row);
    } else if (cmd == "key") {
        static const struct { const char *name; ImGuiKey key; } keys[] = {
            {"down", ImGuiKey_DownArrow}, {"up", ImGuiKey_UpArrow}, {"left", ImGuiKey_LeftArrow}, {"right", ImGuiKey_RightArrow},
            {"enter", ImGuiKey_Enter}, {"esc", ImGuiKey_Escape}};
        for (auto &k : keys) if (arg == k.name) ImGui::GetIO().AddKeyEvent(down = k.key, true);
    } else if (cmd == "shot") g_script_shot = arg;
    else if (cmd == "play") g_script_play = true;
    else if (cmd == "exit") g_script_exit = true;
    at++;
    since = plat_now_ns();
}
