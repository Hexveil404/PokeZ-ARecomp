// Our own screens' third language, Simplified Chinese (#419). Every line is written inline in English and Portuguese
// (TR in runtime/ui/launcher.mm, UI_TR in runtime/settings.h); Chinese looks the English line up in a table built into
// the program (runtime/ui/lang_zh.inc, checked by tools/ui_strings.py and tools/test_ui_strings.py). A line the table
// lacks shows in English.
#pragma once
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

// English text that reaches the screen without TR / UI_TR (a table, a function that picks by language): marked so
// tools/ui_strings.py finds it; it changes nothing.
#define N_(en) en

// The Chinese line for an English one (the same pointer back when the table lacks it, or for NULL).
const char *ui_zh(const char *en);
// Every character the table's Chinese lines use, as ImGui glyph ranges (pairs of first, last; 0 at the end): the start
// screen and the F1 menu add a system CJK font for just these (runtime/ui/launcher.mm, menu.mm).
const unsigned short *ui_zh_glyph_ranges(void);
// A CJK font this system has (Microsoft YaHei / SimHei on Windows, PingFang / Hiragino Sans GB on macOS, Noto Sans CJK /
// WenQuanYi on Linux), and its face number in a .ttc; NULL if none (then the screens stay in English: ui_zh_ready).
const char *ui_zh_font(int *face);
// Chinese can be shown: the setting asks for it and a CJK font was found (logged once otherwise).
bool ui_zh_ready(void);

#ifdef __cplusplus
}
#endif
