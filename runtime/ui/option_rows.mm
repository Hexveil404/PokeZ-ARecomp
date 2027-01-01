// Two-pane settings pages (see option_rows.h): rows on the left, the selected / hovered row's description on the right.
#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string>
#include <unordered_map>
#include <vector>

#include "imgui.h"
#include "imgui_internal.h"  // (SetKeyOwner, NavCursorVisible)

extern "C" {
#include "../cosmetic_colour.h"
}
#include "option_rows.h"
#include "osk.h"
extern "C" {
#include "../settings.h"  // (UI_TR: On / Off in the menu's language)
}

static float g_scale = 1;
static std::string g_desc_hover, g_desc_focus, g_desc_shown;  // this frame's hovered / selected row, and the last shown
static std::string g_desc_first;  // the page's first row (shown until a row is selected or hovered)
static std::string g_note_hover, g_note_focus, g_note_first, g_note_shown;  // (opt_note: the same, of the row's note)
static bool g_last_foc, g_last_hov, g_last_first;  // the row drawn last: selected, hovered, the page's first
struct Rate { signed char v[4] = {RATE_UNSET, RATE_UNSET, RATE_UNSET, RATE_UNSET}; };  // (CPU, GPU, RAM, video memory)
static Rate g_rate_next, g_rate_hover, g_rate_focus, g_rate_first, g_rate_shown;  // (opt_rate_next: as the notes)
static ImVec2 g_note_at;                           // where its note's mark goes

static const ImU32 kGold = IM_COL32(242, 181, 68, 255);  // (ZA Recomp's gold, as its start screen)
static const float kRowPad = 24;  // (from a row's edge to its text)

// Upper case, Portuguese's accented letters too (UTF-8 Latin-1: C3 A0..BE -> C3 80..9E, but not ÷)
static void upper_utf8(std::string &t) {
    for (size_t i = 0; i < t.size(); i++) {
        unsigned char c = (unsigned char)t[i];
        if (c == 0xC3 && i + 1 < t.size()) {
            unsigned char d = (unsigned char)t[i + 1];
            if (d >= 0xA0 && d <= 0xBE && d != 0xB7) t[i + 1] = (char)(d - 0x20);
            i++;
        } else if (c < 0x80) t[i] = (char)toupper(c);
    }
}
static bool g_next_disabled;
void opt_disable_next(void) { g_next_disabled = true; }
static bool g_next_mark, g_next_warn;
void opt_mark_next(void) { g_next_mark = true; }
void opt_warn_next(void) { g_next_warn = true; }
static int g_indent;
static bool g_focus_req, g_take_first;  // (opt_focus_first: requested / this page's first row takes it)
void opt_focus_first(bool on) { g_focus_req = on; }
static int g_focus_row = -1;  // (opt_focus_row: this page's row with that index takes the cursor)
void opt_focus_row(int i) { g_focus_row = i; }
bool opt_focus_first_left(void) {
    bool left = g_focus_req || g_take_first;
    g_focus_req = g_take_first = false;
    g_focus_row = -1;
    return left;
}
// this frame's rows in order (focus checks): labels, the first enabled one, the focused one
static std::vector<std::string> g_rows;
static std::vector<int> g_row_pane;  // (each row's pane: 0 the left one, 1 opt_split's right one)
static int g_row_first = -1, g_row_focus = -1, g_pane;
int opt_row_count(void) { return (int)g_rows.size(); }
const char *opt_row_label(int i) { return i >= 0 && i < (int)g_rows.size() ? g_rows[i].c_str() : ""; }
int opt_first_row(void) { return g_row_first; }
int opt_focused_row(void) { return g_row_focus; }
void opt_frame_reset(void) { g_rows.clear(), g_row_pane.clear(), g_row_first = g_row_focus = -1; }
// Up / Down between option rows go by the rows' order, not ImGui's spatial pick: that skipped indented sub-rows
// (Rumble -> Controller light past Intensity), and past the last row went up to the tab bar
static bool g_past_end;
bool opt_nav_past_end(void) { return g_past_end; }
bool opt_nav_step(int dir) {
    g_past_end = false;
    int from = g_row_focus, n = (int)g_row_pane.size();  // (the frame before's rows)
    if (from < 0 || from >= n) return false;  // (the cursor isn't on an option row)
    int to = from + dir;
    while (to >= 0 && to < n && g_row_pane[to] != g_row_pane[from]) to += dir;  // (the same pane)
    if (to < 0 || to >= n) {
        if (dir < 0) return false;  // Up from the top row: out of the page (ImGui: the tab bar / controls above)
        to = from;                  // Down from the last row: stays
        g_past_end = true;
    }
    g_focus_row = to;
    return true;
}
// The row with the controller's cursor can go away: a question takes the place of the rows that asked it (Quit), an
// option hides. ImGui's cursor then stays on an id nothing has, and Up / Down go nowhere: the row now at its place, or
// the last one, takes it (opt_begin)
static ImGuiID g_cur_id, g_cur_page;  // the focused row's id and its page's
static int g_cur_at = -1;             // ... its index
static bool g_cur_seen;               // ... drawn since the page began
static int g_page_rows;               // the page's rows, counted as they are drawn
static int g_cur_pane, g_pane_end[4]; // ... the pane it is in, and each pane's last row
// Which row that is, for a page that replaces its rows (the mouse asked: no cursor to move yet, Down brings it back)
void opt_lost_row(int row) { g_cur_at = row; }
static std::unordered_map<ImGuiID, int> g_ids;  // this page's rows so far, by id (two rows with one label)
static bool g_held;  // the last row's left / right has been held a while (steppers go faster)
void opt_indent(int step) { g_indent = g_indent + step < 0 ? 0 : g_indent + step; }

void opt_begin(const char *id, float scale) {
    g_scale = scale;
    g_take_first = g_focus_req;
    g_focus_req = false;
    if (g_take_first) ImGui::NavMoveRequestCancel();  // (this frame's Down goes to the first row instead)
    g_indent = 0;
    g_desc_hover.clear(), g_desc_focus.clear();
    g_note_hover.clear(), g_note_focus.clear(), g_note_first.clear();
    g_rate_hover = g_rate_focus = g_rate_first = Rate();
    ImGuiID page = ImGui::GetID(id);
    const ImGuiContext *cx = ImGui::GetCurrentContext();
    if (page != g_cur_page) {
        g_cur_page = page, g_cur_id = 0;
        g_desc_shown.clear(), g_note_shown.clear(), g_rate_shown = Rate();  // (not the page before's: the first row's)
    }
    if (g_cur_id && !g_cur_seen && cx->NavId == g_cur_id && cx->NavCursorVisible && !g_take_first && g_focus_row < 0 && g_page_rows > 0) {
        int end = g_pane_end[g_cur_pane] >= 0 ? g_pane_end[g_cur_pane] : g_page_rows - 1;  // (not into the pane beside it)
        g_focus_row = g_cur_at < end ? g_cur_at : end;
    }
    g_cur_seen = false, g_page_rows = 0;
    for (int &e : g_pane_end) e = -1;
    ImVec2 avail = ImGui::GetContentRegionAvail();
    ImGui::PushID(id);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(16 * scale, 12 * scale));
    ImGui::BeginChild("##rows", ImVec2(avail.x * 0.5f, avail.y), ImGuiChildFlags_AlwaysUseWindowPadding, ImGuiWindowFlags_NavFlattened);
    ImGui::PopStyleVar();
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(ImGui::GetStyle().ItemSpacing.x, 4 * scale));  // (rows close)
    g_desc_first.clear();
    g_ids.clear();
    g_pane = 0;
}

void opt_section(const char *title) {
    std::string t = title;
    upper_utf8(t);
    if (ImGui::GetCursorPosY() > ImGui::GetStyle().WindowPadding.y + 1) ImGui::Dummy(ImVec2(0, 10 * g_scale));
    ImGui::TextColored(ImVec4(0.25f, 0.82f, 0.79f, 1), "%s", t.c_str());  // (section titles in teal)
}

// One row: draws it, handles A / click and left / right while selected. Returns 2 (A / click), -1 / +1 (left / right) or 0.
// arrows: ◀ value ▶ (a choice of several, or a stepper): left / right step it, and the arrows click too
// chevron: a ">" on the right (opt_link); val_w: the width of the widest value this row can show (with arrows)
static int row(const char *label, const std::string &value, bool changed, const char *desc, bool upper = true,
               bool arrows = false, bool chevron = false, float val_w = 0) {
    // a label a row above already has (Save Editor: Bombs, Magic Powder under Equipment and Ammo) gets an id of its
    // own: two rows with one id share the controller's cursor - ImGui kept the later one's place, so Up / Down from
    // the first went on from the second (a row far below, or the edge of the view)
    int dup = g_ids[ImGui::GetID(label)]++;
    ImGui::PushID(label);
    if (dup) ImGui::PushID(dup);
    if (g_indent) ImGui::SetCursorPosX(ImGui::GetCursorPosX() + g_indent * 28 * g_scale);  // (an option of the row above)
    ImVec2 p = ImGui::GetCursorScreenPos();
    float w = ImGui::GetContentRegionAvail().x, h = ImGui::GetFontSize() * 1.9f;
    ImGui::PushStyleColor(ImGuiCol_NavCursor, ImVec4(0, 0, 0, 0));  // (the row's own border shows the selection)
    bool clicked = ui_invisible_button("##row", ImVec2(w, h), ImGuiButtonFlags_EnableNav);
    ImGui::PopStyleColor();
    bool off = g_next_disabled;  // (greyed out: still selectable, so its description shows, but it can't change)
    if (g_take_first && !off) {  // (opt_focus_first: the first row that isn't greyed out)
        g_take_first = false;
        ImGui::SetFocusID(ImGui::GetItemID(), ImGui::GetCurrentWindow());
        ImGui::SetNavCursorVisible(true);
        // the page from its top when the row is in its first screen (its section title shows), else the row at the top
        if (ImGui::GetCursorPosY() < ImGui::GetWindowHeight()) ImGui::SetScrollY(0);
        else ImGui::SetScrollHereY(0);
    }
    if (g_focus_row >= 0 && g_focus_row == (int)g_rows.size()) {  // (opt_focus_row / opt_nav_step)
        g_focus_row = -1;
        ImGui::SetFocusID(ImGui::GetItemID(), ImGui::GetCurrentWindow());
        ImGui::SetNavCursorVisible(true);
        ImGui::GetCurrentContext()->NavHighlightItemUnderNav = true;  // (as ImGui's own steps: the mouse's row counts once it moves again)
        ImGui::ScrollToItem(ImGuiScrollFlags_KeepVisibleEdgeY);
    }
    if (!off && g_row_first < 0) g_row_first = (int)g_rows.size();
    if (ImGui::IsItemFocused()) g_row_focus = (int)g_rows.size(), g_cur_id = ImGui::GetItemID(), g_cur_at = g_page_rows, g_cur_pane = g_pane & 3;
    if (ImGui::GetItemID() == g_cur_id) g_cur_seen = true;
    g_pane_end[g_pane & 3] = g_page_rows++;
    g_rows.push_back(dup ? std::string(label) + " #" + std::to_string(dup + 1) : std::string(label));
    g_row_pane.push_back(g_pane);
    bool mark = g_next_mark, warn = g_next_warn;
    g_next_disabled = g_next_mark = g_next_warn = false;
    bool hov = ImGui::IsItemHovered(), foc = ImGui::IsItemFocused() && ImGui::GetCurrentContext()->NavCursorVisible;
    int step = clicked && !off ? 2 : 0;
    g_held = false;
    if (foc && !off) {
        if (ImGui::IsKeyPressed(ImGuiKey_GamepadDpadLeft) || ImGui::IsKeyPressed(ImGuiKey_GamepadLStickLeft) ||
            ImGui::IsKeyPressed(ImGuiKey_LeftArrow))
            step = -1;
        if (ImGui::IsKeyPressed(ImGuiKey_GamepadDpadRight) || ImGui::IsKeyPressed(ImGuiKey_GamepadLStickRight) ||
            ImGui::IsKeyPressed(ImGuiKey_RightArrow))
            step = 1;
        for (ImGuiKey k : {ImGuiKey_GamepadDpadLeft, ImGuiKey_GamepadDpadRight, ImGuiKey_GamepadLStickLeft,
                           ImGuiKey_GamepadLStickRight, ImGuiKey_LeftArrow, ImGuiKey_RightArrow})
            if (ImGui::GetKeyData(k)->DownDuration > 1.0f) g_held = true;
        // left / right belong to the row (navigation would otherwise try to move sideways)
        for (ImGuiKey k : {ImGuiKey_GamepadDpadLeft, ImGuiKey_GamepadDpadRight, ImGuiKey_LeftArrow, ImGuiKey_RightArrow})
            ImGui::SetKeyOwner(k, ImGui::GetItemID());
    }
    const Rate rate = g_rate_next;
    g_rate_next = Rate();
    if (foc) g_desc_focus = desc ? desc : "", g_note_focus.clear(), g_rate_focus = rate;
    if (hov) g_desc_hover = desc ? desc : "", g_note_hover.clear(), g_rate_hover = rate;
    g_last_first = g_desc_first.empty() && desc;
    if (g_last_first) g_desc_first = desc, g_rate_first = rate;
    g_last_foc = foc, g_last_hov = hov;

    ImDrawList *dl = ImGui::GetWindowDrawList();
    float r = 9 * g_scale, pad = kRowPad * g_scale, fs = ImGui::GetFontSize();
    dl->AddRectFilled(p, ImVec2(p.x + w, p.y + h), hov || foc ? IM_COL32(255, 255, 255, 22) : IM_COL32(0, 0, 0, 40), r);
    dl->AddRect(p, ImVec2(p.x + w, p.y + h), hov || foc ? (off ? IM_COL32(242, 181, 68, 120) : kGold)
                                             : mark ? IM_COL32(242, 181, 68, 130) : IM_COL32(255, 255, 255, off ? 18 : 38),
                r, 0, hov || foc || mark ? 2.0f : 1.0f);
    std::string t = label;
    if (upper)
        upper_utf8(t);
    float ty = p.y + (h - fs) * 0.5f;
    ImU32 label_col = off ? IM_COL32(100, 116, 128, 255) : IM_COL32(238, 243, 246, 255);  // (greyed out: clearly dim)
    dl->AddText(ImVec2(p.x + pad, ty), label_col, t.c_str());
    float lw = ImGui::CalcTextSize(t.c_str()).x;
    g_note_at = ImVec2(p.x + pad + lw + fs * 0.45f, ty);  // (opt_note's mark)
    float right = p.x + w - pad;  // (the value's right edge)
    // A value too long for its row (a small screen, a long language) is drawn smaller, down to 70%, then cut with "..."
    float room = w - 2 * pad - lw - fs * 0.3f - (arrows ? 2 * fs * (0.42f + 0.55f) : 0) - (chevron ? fs * 0.75f : 0);
    float vw = ImGui::CalcTextSize(value.c_str()).x, vfs = fs;  // (the value's width and font size)
    std::string cut;
    const char *shown = value.c_str();
    if (vw > room && room > 0) {
        float k = room / vw > 0.7f ? room / vw : 0.7f;
        if (vw * k > room) {
            cut = value;
            while (!cut.empty() && ImGui::CalcTextSize((cut + "...").c_str()).x * k > room) {
                while (cut.size() > 1 && ((unsigned char)cut.back() & 0xc0) == 0x80) cut.pop_back();  // (a whole UTF-8 character)
                cut.pop_back();
            }
            shown = (cut += "...").c_str();
        }
        vfs = fs * k, vw = ImGui::CalcTextSize(shown).x * k;
    }
    float slot = vw;  // (the room it is centred in)
    if (arrows && !value.empty()) {  // ◀ value ▶, drawn (the fonts have no arrow glyphs); a click on one steps
        float aw = fs * 0.42f, gap = fs * 0.55f, cy = ty + fs * 0.52f;
        // room for the row's widest value, so the arrows stay where they are as it changes (as far as the row has it)
        float most = w - 2 * pad - lw - fs * 1.2f - 2 * (aw + gap);
        slot = val_w > vw ? (val_w < most ? val_w : most > vw ? most : vw) : vw;
        float rx = right - aw, lx = rx - gap - slot - gap - aw;
        ImU32 ac = off ? IM_COL32(100, 116, 128, 255) : hov || foc ? kGold : IM_COL32(159, 179, 194, 255);
        dl->AddTriangleFilled(ImVec2(lx, cy), ImVec2(lx + aw, cy - aw * 0.75f), ImVec2(lx + aw, cy + aw * 0.75f), ac);
        dl->AddTriangleFilled(ImVec2(rx + aw, cy), ImVec2(rx, cy - aw * 0.75f), ImVec2(rx, cy + aw * 0.75f), ac);
        if (clicked && !off) {
            float mx = ImGui::GetIO().MousePos.x, hit = gap;
            if (mx >= lx - hit && mx <= lx + aw + hit) step = -1;
            else if (mx >= rx - hit && mx <= p.x + w) step = 1;  // (up to the row's edge)
        }
        right = rx - gap;
    }
    if (chevron) {  // ">", drawn (as the arrows above)
        float cw = fs * 0.2f, cy = ty + fs * 0.52f;
        ImU32 cc = off ? IM_COL32(110, 110, 100, 255) : hov || foc ? kGold : IM_COL32(205, 205, 195, 255);
        const ImVec2 pts[] = {ImVec2(right - cw, cy - cw * 1.1f), ImVec2(right, cy), ImVec2(right - cw, cy + cw * 1.1f)};
        dl->AddPolyline(pts, 3, cc, 0, 2.6f * g_scale);
        right -= cw + fs * 0.55f;
        if (step == 1) step = 2;  // (Right opens it too)
    }
    if (!value.empty()) {
        float vx = right - vw - (slot - vw) * 0.5f;
        dl->AddText(ImGui::GetFont(), vfs, ImVec2(vx, ty + (fs - vfs) * 0.5f), off ? IM_COL32(100, 116, 128, 255) : warn ? IM_COL32(240, 110, 90, 255)
                                    : changed ? IM_COL32(255, 255, 255, 255) : IM_COL32(194, 209, 219, 255), shown);
    }
    if (dup) ImGui::PopID();
    ImGui::PopID();
    return step;
}

void opt_rate_next(int cpu, int gpu, int ram, int vram) {
    g_rate_next.v[0] = (signed char)cpu, g_rate_next.v[1] = (signed char)gpu;
    g_rate_next.v[2] = (signed char)ram, g_rate_next.v[3] = (signed char)vram;
}

// "CPU none   GPU medium   RAM none   Video memory low": the names dim, the words bright. In words, never by colour alone
static void rate_line(const Rate &r) {
    const char *const what[4] = {"CPU", "GPU", "RAM", UI_TR("Video memory", "Memória de vídeo")};
    const char *const word[] = {UI_TR("less", "menos"), UI_TR("none", "nenhum"), UI_TR("low", "baixo"), UI_TR("medium", "médio"),
                                UI_TR("high", "alto")};  // (from RATE_LESS on)
    const float gap = ImGui::GetFontSize() * 0.3f, right = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x;
    bool any = false;
    for (int i = 0; i < 4; i++) {
        if (r.v[i] < RATE_LESS || r.v[i] > RATE_HIGH) continue;
        const char *w = word[r.v[i] - RATE_LESS];
        if (any) {  // (one that doesn't fit goes to the next line whole)
            ImGui::SameLine(0, gap * 3);
            if (ImGui::GetCursorPosX() + ImGui::CalcTextSize(what[i]).x + gap + ImGui::CalcTextSize(w).x > right) ImGui::NewLine();
        }
        ImGui::TextColored(ImVec4(0.55f, 0.64f, 0.70f, 1), "%s", what[i]);
        ImGui::SameLine(0, gap);
        ImGui::TextUnformatted(w);
        any = true;
    }
    if (any) ImGui::Spacing();
}

void opt_note(const char *text) {
    if (!text || !*text) return;
    ImGui::GetWindowDrawList()->AddText(g_note_at, kGold, "!");
    if (g_last_foc) g_note_focus = text;
    if (g_last_hov) g_note_hover = text;
    if (g_last_first) g_note_first = text;
}

bool opt_toggle(const char *label, bool *v, bool def, const char *desc, const char *on) {
    if (!row(label, *v ? on ? on : UI_TR("On", "Ligado") : UI_TR("Off", "Desligado"), *v != def, desc)) return false;  // (any step flips it)
    *v = !*v;
    return true;
}

bool opt_choice(const char *label, int *v, const char *const *names, int n, int def, const char *desc, bool wrap) {
    int cur = *v >= 0 && *v < n ? *v : 0;
    float vw = 0;
    for (int i = 0; i < n; i++) vw = fmaxf(vw, ImGui::CalcTextSize(names[i]).x);
    int step = row(label, names[cur], cur != def, desc, true, true, false, vw);
    if (!step) return false;
    int nv = cur + (step == 2 ? 1 : step);
    nv = wrap ? (nv + n) % n : nv < 0 ? 0 : nv >= n ? n - 1 : nv;
    if (nv == cur) return false;
    *v = nv;
    return true;
}

bool opt_slider(const char *label, float *v, float lo, float hi, float step, float def, const char *fmt, const char *desc) {
    char buf[32];
    snprintf(buf, sizeof buf, fmt, *v);
    char ends[2][32];
    snprintf(ends[0], sizeof ends[0], fmt, lo), snprintf(ends[1], sizeof ends[1], fmt, hi);
    int s = row(label, buf, fabsf(*v - def) > step * 0.01f, desc, true, true, false,
                fmaxf(ImGui::CalcTextSize(ends[0]).x, ImGui::CalcTextSize(ends[1]).x));
    if (!s) return false;
    float eps = step * 0.01f, n = roundf(*v / step) * step + (s == 2 ? step : s * step);
    if (s == 2 && n > hi + eps) n = lo;  // (A / click past the top wraps to the bottom; left / right stop at the ends)
    *v = n < lo ? lo : n > hi ? hi : n;
    return true;
}

bool opt_int(const char *label, int *v, int lo, int hi, int step, int def, const char *fmt, const char *desc,
             const char *lo_name, const char *zero_name, const char *hi_name) {
    char buf[48];
    if (lo_name && *v == lo) snprintf(buf, sizeof buf, "%s", lo_name);
    else if (zero_name && *v == 0) snprintf(buf, sizeof buf, "%s", zero_name);
    else if (hi_name && *v == hi) snprintf(buf, sizeof buf, "%s", hi_name);
    else snprintf(buf, sizeof buf, fmt, *v);
    char ends[2][48];
    snprintf(ends[0], sizeof ends[0], fmt, lo), snprintf(ends[1], sizeof ends[1], fmt, hi);
    float vw = fmaxf(ImGui::CalcTextSize(ends[0]).x, ImGui::CalcTextSize(ends[1]).x);
    for (const char *name : {lo_name, zero_name, hi_name})
        if (name) vw = fmaxf(vw, ImGui::CalcTextSize(name).x);
    int s = row(label, buf, *v != def, desc, true, true, false, vw);
    if (!s) return false;
    int d = s == 2 ? step : s * step * (g_held && hi - lo > 40 * step ? 10 : 1);
    int n = *v + d;
    if (s == 2 && n > hi) n = lo;  // (A / click past the top wraps; left / right stop at the ends)
    n = n < lo ? lo : n > hi ? hi : n;
    if (n == *v) return false;
    *v = n;
    return true;
}

bool opt_button(const char *label, const char *desc) { return row(label, "", false, desc) == 2; }

bool opt_radio(const char *label, bool selected, const char *desc) {
    bool off = g_next_disabled;
    bool chosen = row(label, "", false, desc) == 2;
    ImVec2 a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
    float r = ImGui::GetFontSize() * 0.32f, cx = b.x - kRowPad * g_scale - r, cy = (a.y + b.y) * 0.5f;
    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImU32 col = off ? IM_COL32(120, 136, 148, 255) : selected ? kGold : IM_COL32(194, 209, 219, 255);
    dl->AddCircle(ImVec2(cx, cy), r, col, 0, 2.0f);
    if (selected) dl->AddCircleFilled(ImVec2(cx, cy), r * 0.55f, col);
    return chosen && !selected;
}

bool opt_action(const char *label, const char *value, const char *desc, bool upper, bool changed) {
    return row(label, value ? value : "", changed, desc, upper) == 2;
}

bool opt_colour(const char *label, CosColour *c, int slot, const char *desc) {
    int prev = c->pick;
    const char *names[N_COL];
    for (int i = 0; i < N_COL; i++) names[i] = g_col_names[i];
    char seed[48];
    int sp = col_pick(c, slot);  // (Default: the seed's own colour, shown as such)
    if (c->pick == COL_DEFAULT && sp != COL_DEFAULT) snprintf(seed, sizeof seed, "Seed: %s", g_col_names[sp]), names[0] = seed;
    bool changed = opt_choice(label, &c->pick, names, N_COL, COL_DEFAULT, desc);
    if (changed && c->pick == COL_CUSTOM && prev != COL_CUSTOM)  // (Custom starts from the colour it was on)
        c->rgb = prev > COL_DEFAULT && prev < COL_RANDOM ? g_col_rgb[prev] : (c->rgb ? c->rgb : 0xF2F0EA);
    if (c->pick != COL_CUSTOM) return changed;
    ImGui::PushID(label);
    char hex[16];
    snprintf(hex, sizeof hex, "#%06X", (unsigned)(c->rgb & 0xFFFFFF));
    opt_indent(1);
    bool open = opt_action("Custom color", hex, "Any color: pick its hue, saturation and brightness.", true, true);
    opt_indent(-1);
    ImVec2 mn = ImGui::GetItemRectMin(), mx = ImGui::GetItemRectMax();
    {   // a swatch of it, left of the value
        float fs = ImGui::GetFontSize(), sw = fs * 1.1f, vw = ImGui::CalcTextSize(hex).x;
        float x1 = mx.x - kRowPad * g_scale - vw - fs * 0.5f, y0 = (mn.y + mx.y - sw) * 0.5f;
        ImU32 col = IM_COL32(c->rgb >> 16 & 255, c->rgb >> 8 & 255, c->rgb & 255, 255);
        ImGui::GetWindowDrawList()->AddRectFilled(ImVec2(x1 - sw, y0), ImVec2(x1, y0 + sw), col, 4 * g_scale);
        ImGui::GetWindowDrawList()->AddRect(ImVec2(x1 - sw, y0), ImVec2(x1, y0 + sw), IM_COL32(255, 255, 255, 90),
                                            4 * g_scale);
    }
    static int test_open = -1;  // LARECOMP_OPEN_PICKER=1 (test): the first Custom row's picker opens by itself
    if (test_open < 0) test_open = getenv("LARECOMP_OPEN_PICKER") != NULL;
    if (test_open) test_open = 0, open = true;
    if (open) ImGui::OpenPopup("##picker");
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14 * g_scale, 14 * g_scale));
    ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, 9 * g_scale);
    ImGui::PushStyleColor(ImGuiCol_Border, kGold);
    ImGui::SetNextWindowPos(ImVec2(mx.x + 12 * g_scale, mn.y), ImGuiCond_Appearing);  // (beside the row, over the description)
    if (ImGui::BeginPopup("##picker")) {
        float f[3] = {(c->rgb >> 16 & 255) / 255.0f, (c->rgb >> 8 & 255) / 255.0f, (c->rgb & 255) / 255.0f};
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 11);
        if (ImGui::ColorPicker3("##colour", f, ImGuiColorEditFlags_PickerHueWheel | ImGuiColorEditFlags_NoSidePreview |
                                                   ImGuiColorEditFlags_DisplayHex | ImGuiColorEditFlags_NoAlpha)) {
            c->rgb = (uint32_t)lroundf(f[0] * 255) << 16 | (uint32_t)lroundf(f[1] * 255) << 8 | (uint32_t)lroundf(f[2] * 255);
            changed = true;
        }
        if (ImGui::Button("Done") || ImGui::IsKeyPressed(ImGuiKey_Escape, false))
            ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }
    ImGui::PopStyleColor();
    ImGui::PopStyleVar(2);
    ImGui::PopID();
    return changed;
}

bool opt_link(const char *label, const char *desc) { return row(label, "", false, desc, true, false, true) == 2; }

static ImGuiID g_text_editing;  // the text row turned into a field (one at a time)
bool opt_text_editing(const char *label) { return g_text_editing && g_text_editing == ImGui::GetID(label); }

bool opt_text(const char *label, char *buf, size_t cap, const char *hint, const char *desc) {
    ImGuiID &editing = g_text_editing;
    static int focus;        // frames left to give it the keyboard focus
    ImGuiID id = ImGui::GetID(label);
    if (editing != id) {
        if (row(label, buf[0] ? buf : (hint ? hint : ""), false, desc) == 2) editing = id, focus = 2;
        return false;
    }
    ImGui::PushID(label);
    ImGui::SetNextItemWidth(-1);
    if (focus > 0) ImGui::SetKeyboardFocusHere(), focus--;
    bool done = ui_input_text("##text", buf, cap, ImGuiInputTextFlags_EnterReturnsTrue, hint, label);
    if (ImGui::IsItemFocused()) g_desc_focus = desc ? desc : "";
    if (done || ui_input_text_cancelled() || (focus == 0 && !ImGui::IsItemActive() && !osk_is_open())) editing = 0;
    ImGui::PopID();
    return done;
}

// the left pane's end: its child window, and the description the right pane shows
static void left_end(void) {
    ImGui::PopStyleVar();
    if (const char *t = getenv("LARECOMP_OPT_SCROLL")) ImGui::SetScrollY(ImGui::GetScrollMaxY() * (float)atof(t));  // (test)
    ImGui::EndChild();
    // the description: the hovered row (mouse) wins, else the selected one (controller), else the last shown
    if (!g_desc_hover.empty()) g_desc_shown = g_desc_hover, g_note_shown = g_note_hover, g_rate_shown = g_rate_hover;
    else if (!g_desc_focus.empty()) g_desc_shown = g_desc_focus, g_note_shown = g_note_focus, g_rate_shown = g_rate_focus;
    else if (g_desc_shown.empty()) g_desc_shown = g_desc_first, g_note_shown = g_note_first, g_rate_shown = g_rate_first;
}

// the right pane's child window, after a gold line between the two
static void right_begin(const char *id, ImGuiWindowFlags flags) {
    ImGui::SameLine(0, 0);
    ImVec2 p = ImGui::GetCursorScreenPos(), avail = ImGui::GetContentRegionAvail();
    float gap = 24 * g_scale;
    ImGui::GetWindowDrawList()->AddLine(ImVec2(p.x + gap * 0.5f, p.y), ImVec2(p.x + gap * 0.5f, p.y + avail.y),
                                        IM_COL32(242, 181, 68, 110), 1.0f);
    ImGui::SetCursorScreenPos(ImVec2(p.x + gap, p.y));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(18 * g_scale, 12 * g_scale));
    ImGui::BeginChild(id, ImVec2(0, avail.y), ImGuiChildFlags_AlwaysUseWindowPadding, flags);
    ImGui::PopStyleVar();
}

void opt_desc_text(void) {
    ImGui::SetWindowFontScale(1.3f);  // (the description reads at a glance)
    ImGui::PushTextWrapPos(0);
    if (!g_note_shown.empty()) {
        ImGui::TextColored(ImVec4(0.95f, 0.71f, 0.27f, 1), "%s", g_note_shown.c_str());
        ImGui::Spacing();
    }
    rate_line(g_rate_shown);
    ImGui::TextUnformatted(g_desc_shown.c_str());
    ImGui::PopTextWrapPos();
    ImGui::SetWindowFontScale(1.0f);
}

void opt_end(void) {
    left_end();
    right_begin("##desc", ImGuiWindowFlags_NoNav);
    opt_desc_text();
    ImGui::EndChild();
    ImGui::PopID();
}

void opt_split(void) {
    left_end();
    right_begin("##right", ImGuiWindowFlags_None);
    g_pane = 1;
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(ImGui::GetStyle().ItemSpacing.x, 4 * g_scale));  // (as the left)
    g_indent = 0;
}

void opt_split_end(void) {
    ImGui::PopStyleVar();
    ImGui::EndChild();
    ImGui::PopID();
}
