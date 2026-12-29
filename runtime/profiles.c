// Player profiles (#371): runtime/profiles.h.
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include "platform.h"
#include "profiles.h"
#include "ui_lang.h"
#include "rt.h"

#define DIR_ "profiles"
#define CURRENT DIR_ "/.current"  // (a leading dot: no profile can be named so)
#define MAIN_TOKEN "<main>"       // (LARECOMP_PROFILE / --profile: the main profile; '<' can't be in a name)

static char g_name[RT_PROFILE_NAME_MAX + 1];  // "" = main
static char g_save[64 + RT_PROFILE_NAME_MAX], g_ini[64 + RT_PROFILE_NAME_MAX];

static bool is_dir(const char *p) {
    struct stat st;
    return stat(p, &st) == 0 && S_ISDIR(st.st_mode);
}

static void set_paths(void) {
    if (!g_name[0]) {
        snprintf(g_save, sizeof g_save, "save");
        snprintf(g_ini, sizeof g_ini, "larecomp.ini");
    } else {
        snprintf(g_save, sizeof g_save, DIR_ "/%s/save", g_name);
        snprintf(g_ini, sizeof g_ini, DIR_ "/%s/larecomp.ini", g_name);
    }
}

const char *rt_profile(void) { return g_name; }
const char *rt_save_root(void) {
    const char *e = getenv("LARECOMP_SAVE_DIR");  // (test runs: a scratch copy)
    return e && *e ? e : g_save[0] ? g_save : "save";
}
const char *rt_settings_path(void) {
    const char *e = getenv("LARECOMP_SETTINGS");  // (test runs never touch the player's settings)
    return e && *e ? e : g_ini[0] ? g_ini : "larecomp.ini";
}
const char *rt_profile_label(const char *name, bool pt) {
    return name && *name ? name : pt ? "Principal" : N_("Main");
}

// (spaces around a name typed on the start screen don't count)
static void trimmed(const char *in, char *out, size_t n) {
    while (*in == ' ') in++;
    snprintf(out, n, "%s", in);
    size_t l = strlen(out);
    while (l && out[l - 1] == ' ') out[--l] = 0;
}

const char *rt_profile_name_problem(const char *raw, bool pt) {
    char name[256];
    trimmed(raw ? raw : "", name, sizeof name);
    size_t l = strlen(name);
    if (!l) return pt ? "Escreva um nome." : N_("Type a name.");
    if (l > RT_PROFILE_NAME_MAX) return pt ? "Nome comprido demais (até 32 letras)." : N_("Too long (32 letters at most).");
    for (const unsigned char *c = (const unsigned char *)name; *c; c++)
        if (*c < 0x20 || strchr("/\\:*?\"<>|", *c))
            return pt ? "O nome não pode ter / \\ : * ? \" < > |" : N_("A name can't have / \\ : * ? \" < > |");
    if (name[0] == '.' || name[l - 1] == '.') return pt ? "O nome não pode começar ou terminar com ponto."
                                                        : N_("A name can't start or end with a dot.");
    // (names Windows keeps for devices, with or without an extension)
    static const char *const dev[] = {"CON", "PRN", "AUX", "NUL", "COM1", "COM2", "COM3", "COM4", "COM5", "COM6",
                                      "COM7", "COM8", "COM9", "LPT1", "LPT2", "LPT3", "LPT4", "LPT5", "LPT6",
                                      "LPT7", "LPT8", "LPT9"};
    for (size_t i = 0; i < sizeof dev / sizeof *dev; i++) {
        size_t dl = strlen(dev[i]);
        if (!strncasecmp(name, dev[i], dl) && (name[dl] == 0 || name[dl] == '.'))
            return pt ? "Esse nome é reservado pelo Windows." : N_("Windows keeps that name for itself.");
    }
    if (!strcasecmp(name, "Main") || !strcasecmp(name, "Principal"))
        return pt ? "Esse é o nome do perfil principal." : "That's the main profile's name.";
    char names[RT_PROFILES_MAX][RT_PROFILE_NAME_MAX + 1];
    int n = rt_profile_list(names, RT_PROFILES_MAX);
    for (int i = 1; i < n; i++)
        if (!strcasecmp(names[i], name)) return pt ? "Já existe um perfil com esse nome." : "There's a profile with that name already.";
    if (n >= RT_PROFILES_MAX) return pt ? "Limite de 16 perfis." : "16 profiles at most.";
    return NULL;
}

static int by_name(const void *a, const void *b) { return strcasecmp((const char *)a, (const char *)b); }

int rt_profile_list(char names[][RT_PROFILE_NAME_MAX + 1], int max) {
    if (max < 1) return 0;
    int n = 0;
    names[n++][0] = 0;  // (the main one)
    DIR *d = opendir(DIR_);
    if (!d) return n;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.' || strlen(e->d_name) > RT_PROFILE_NAME_MAX || n >= max) continue;
        char p[64 + RT_PROFILE_NAME_MAX * 4];
        snprintf(p, sizeof p, DIR_ "/%s", e->d_name);
        if (!is_dir(p)) continue;
        snprintf(names[n++], RT_PROFILE_NAME_MAX + 1, "%s", e->d_name);
    }
    closedir(d);
    qsort(names + 1, (size_t)(n - 1), sizeof *names, by_name);
    return n;
}

static bool copy_file(const char *from, const char *to) {
    FILE *in = fopen(from, "rb");
    if (!in) return false;
    FILE *out = fopen(to, "wb");
    if (!out) { fclose(in); return false; }
    char buf[16384];
    size_t k;
    bool ok = true;
    while ((k = fread(buf, 1, sizeof buf, in)) > 0)
        if (fwrite(buf, 1, k, out) != k) { ok = false; break; }
    fclose(in);
    if (fclose(out) != 0) ok = false;
    return ok;
}

static bool make_profile(const char *name, char *why, size_t n) {
    char p[64 + RT_PROFILE_NAME_MAX * 4];
    mkdir(DIR_, 0755);
    snprintf(p, sizeof p, DIR_ "/%s", name);
    if (mkdir(p, 0755) != 0 && !is_dir(p)) { snprintf(why, n, "can't create %s", p); return false; }
    snprintf(p, sizeof p, DIR_ "/%s/save", name);
    if (mkdir(p, 0755) != 0 && !is_dir(p)) { snprintf(why, n, "can't create %s", p); return false; }
    // (the settings of the profile in use: this PC's video, controller and language choices)
    snprintf(p, sizeof p, DIR_ "/%s/larecomp.ini", name);
    const char *from = rt_settings_path();
    if (access(p, F_OK) != 0 && access(from, F_OK) == 0 && !copy_file(from, p)) {
        snprintf(why, n, "can't copy the settings to %s", p);
        return false;
    }
    rt_launcher_log("[profile] created \"%s\" (settings from %s)\n", name, from);
    return true;
}

bool rt_profile_create(const char *raw, char *why, size_t n) {
    char name[256];
    trimmed(raw ? raw : "", name, sizeof name);
    const char *bad = rt_profile_name_problem(name, false);
    if (bad) { snprintf(why, n, "%s", bad); return false; }
    return make_profile(name, why, n);
}

bool rt_profile_choose(const char *name) {
    mkdir(DIR_, 0755);
    FILE *f = fopen(CURRENT, "wb");
    bool ok = f && fputs(name, f) >= 0;
    if (f && fclose(f) != 0) ok = false;
    setenv("LARECOMP_PROFILE", *name ? name : MAIN_TOKEN, 1);  // (the restart: over a --profile)
    rt_launcher_log("[profile] chosen: %s%s\n", *name ? name : "main", ok ? "" : " (couldn't remember it in " CURRENT ")");
    return ok;
}

void rt_profile_init(const char *arg) {
    const char *env = getenv("LARECOMP_PROFILE");
    char want[256] = "", from[32] = "";
    if (env && *env) snprintf(want, sizeof want, "%s", env), snprintf(from, sizeof from, "LARECOMP_PROFILE");
    else if (arg) snprintf(want, sizeof want, "%s", arg), snprintf(from, sizeof from, "--profile");
    else {
        FILE *f = fopen(CURRENT, "rb");
        if (f) {
            if (!fgets(want, sizeof want, f)) want[0] = 0;
            fclose(f);
            want[strcspn(want, "\r\n")] = 0;
            snprintf(from, sizeof from, "last chosen");
        }
    }
    char name[256];
    trimmed(want, name, sizeof name);
    if (!strcmp(name, MAIN_TOKEN)) name[0] = 0;
    if (name[0]) {
        char p[64 + 256];
        snprintf(p, sizeof p, DIR_ "/%s", name);
        if (!is_dir(p)) {
            char why[200] = "";
            // (named by a shortcut or the environment and not there yet: made, as a new player's)
            if (!strcmp(from, "last chosen") || rt_profile_name_problem(name, false) || !make_profile(name, why, sizeof why)) {
                rt_launcher_log("[profile] \"%s\" (%s) isn't there%s%s: the main profile\n", name, from, why[0] ? ", " : "", why);
                name[0] = 0;
            }
        }
    }
    snprintf(g_name, sizeof g_name, "%s", name);
    set_paths();
    if (g_name[0] || from[0])
        rt_launcher_log("[profile] %s (%s): save %s, settings %s\n", g_name[0] ? g_name : "main", from[0] ? from : "default",
                        rt_save_root(), rt_settings_path());
}
