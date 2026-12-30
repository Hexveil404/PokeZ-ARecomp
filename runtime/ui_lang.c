// Simplified Chinese for our own screens (runtime/ui_lang.h): the English line looked up in runtime/ui/lang_zh.inc.
#include "ui_lang.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "rt.h"
#include "settings.h"

typedef struct { const char *en, *zh; } ZhLine;
static ZhLine g_lines[] = {
#include "ui/lang_zh.inc"
};
enum { N_LINES = sizeof g_lines / sizeof *g_lines };
static unsigned short *g_ranges;
static pthread_once_t g_once = PTHREAD_ONCE_INIT;

static int by_en(const void *a, const void *b) { return strcmp(((const ZhLine *)a)->en, ((const ZhLine *)b)->en); }

// UTF-8 -> code point (BMP; anything else is skipped)
static unsigned next_cp(const unsigned char **s) {
    const unsigned char *p = *s;
    unsigned c = *p++;
    if (c >= 0xE0 && c < 0xF0 && p[0] && p[1]) c = (c & 15) << 12 | (p[0] & 63) << 6 | (p[1] & 63), p += 2;
    else if (c >= 0xC0 && c < 0xE0 && p[0]) c = (c & 31) << 6 | (p[0] & 63), p += 1;
    else if (c >= 0xF0) { c = 0; while (*p >= 0x80 && *p < 0xC0) p++; }
    *s = p;
    return c;
}

static void setup(void) {
    qsort(g_lines, N_LINES, sizeof *g_lines, by_en);
    // the glyphs: every non-Latin-1 character the Chinese lines use, plus the language switch's 中文 and the CJK
    // punctuation, as ranges
    static unsigned char used[0x10000 / 8];
    const char *extra = "中文，。：；？！（）、“”‘’《》…—·～【】";
    for (int i = 0; i <= N_LINES; i++) {
        const unsigned char *s = (const unsigned char *)(i < N_LINES ? g_lines[i].zh : extra);
        while (*s) {
            unsigned c = next_cp(&s);
            if (c > 0xFF && c < 0x10000) used[c >> 3] |= 1 << (c & 7);
        }
    }
    int n = 0;
    for (unsigned c = 0x100; c < 0x10000; c++)
        if ((used[c >> 3] >> (c & 7) & 1) && !(used[(c - 1) >> 3] >> ((c - 1) & 7) & 1)) n++;
    g_ranges = (unsigned short *)calloc((size_t)n * 2 + 1, sizeof *g_ranges);
    int k = 0;
    for (unsigned c = 0x100; c < 0x10000; c++) {
        bool on = used[c >> 3] >> (c & 7) & 1, was = used[(c - 1) >> 3] >> ((c - 1) & 7) & 1;
        if (on && !was) g_ranges[k++] = (unsigned short)c;
        if (on && (c == 0xFFFF || !(used[(c + 1) >> 3] >> ((c + 1) & 7) & 1))) g_ranges[k++] = (unsigned short)c;
    }
}

const char *ui_zh(const char *en) {
    if (!en || !*en) return en;
    pthread_once(&g_once, setup);
    ZhLine key = {en, NULL};
    const ZhLine *l = (const ZhLine *)bsearch(&key, g_lines, N_LINES, sizeof *g_lines, by_en);
    return l ? l->zh : en;
}

const unsigned short *ui_zh_glyph_ranges(void) {
    pthread_once(&g_once, setup);
    return g_ranges;
}

static bool exists(const char *p) {
    FILE *f = fopen(p, "rb");
    if (f) fclose(f);
    return f != NULL;
}

const char *ui_zh_font(int *face) {
    static char found[1024];
    static int found_face, tried, looked;
    // (once Chinese is picked the whole search, fontconfig included; before that the usual places, once, for the
    // language switch's 中文)
    if (!found[0] && (!tried || (!looked && settings_ui_chinese()))) {
        tried = 1, looked = settings_ui_chinese();
        const char *e = getenv("LARECOMP_CJK_FONT");  // (a font of the player's choice, or tests: "" = none)
        if (e) {
            if (*e && exists(e)) snprintf(found, sizeof found, "%s", e);
        } else {
#ifdef _WIN32
            static const char *const paths[] = {"C:/Windows/Fonts/msyh.ttc", "C:/Windows/Fonts/msyh.ttf",
                                                "C:/Windows/Fonts/simhei.ttf", "C:/Windows/Fonts/Deng.ttf",
                                                "C:/Windows/Fonts/simsun.ttc"};
            static const int faces[] = {0, 0, 0, 0, 0};
#elif defined(__APPLE__)
            static const char *const paths[] = {"/System/Library/Fonts/PingFang.ttc", "/System/Library/Fonts/Hiragino Sans GB.ttc",
                                                "/System/Library/Fonts/STHeiti Medium.ttc", "/System/Library/Fonts/STHeiti Light.ttc",
                                                "/Library/Fonts/Arial Unicode.ttf"};
            static const int faces[] = {0, 0, 0, 0, 0};
#else
            // fontconfig knows the fonts that cover Chinese wherever the distribution put them (and which face of a
            // .ttc): a sans one first
            FILE *p = looked ? popen("fc-list ':lang=zh-cn' -f '%{file}|%{index}\\n' 2>/dev/null", "r") : NULL;
            if (p) {
                char l[1200];
                while (fgets(l, sizeof l, p)) {
                    l[strcspn(l, "\r\n")] = 0;
                    char *bar = strrchr(l, '|');
                    if (!bar) continue;
                    *bar = 0;
                    bool sans = strstr(l, "Sans") || strstr(l, "sans") || strstr(l, "Hei") || strstr(l, "hei");
                    if (exists(l) && (!found[0] || (sans && !strstr(found, "Sans"))))
                        snprintf(found, sizeof found, "%s", l), found_face = atoi(bar + 1);
                }
                pclose(p);
            }
            // (no fontconfig: the usual places) Noto Sans CJK's .ttc: JP KR SC TC HK, SC is face 2
            static const char *const paths[] = {"/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc",
                                                "/usr/share/fonts/noto-cjk/NotoSansCJK-Regular.ttc",
                                                "/usr/share/fonts/google-noto-cjk/NotoSansCJK-Regular.ttc",
                                                "/usr/share/fonts/opentype/noto/NotoSansCJKsc-Regular.otf",
                                                "/usr/share/fonts/truetype/wqy/wqy-microhei.ttc",
                                                "/usr/share/fonts/wenquanyi/wqy-microhei/wqy-microhei.ttc",
                                                "/usr/share/fonts/truetype/droid/DroidSansFallbackFull.ttf"};
            static const int faces[] = {2, 2, 2, 0, 0, 0, 0};
#endif
            for (size_t i = 0; !found[0] && i < sizeof paths / sizeof *paths; i++)
                if (exists(plat_font(paths[i]))) snprintf(found, sizeof found, "%s", plat_font(paths[i])), found_face = faces[i];
        }
    }
    if (face) *face = found_face;
    return found[0] ? found : NULL;
}

bool ui_zh_ready(void) {
    if (!settings_ui_chinese()) return false;
    static int told;
    int face;
    const char *f = ui_zh_font(&face);
    if (!told) {
        told = 1;
        if (f) LOG("[ui] Chinese: font %s (face %d)\n", f, face);
        else LOG("[ui] Chinese: no CJK font found on this system (Microsoft YaHei / PingFang / Noto Sans CJK; "
                 "LARECOMP_CJK_FONT=<file> picks one): the screens stay in English\n");
    }
    return f != NULL;
}
