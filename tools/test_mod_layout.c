// Where a mod's files are (runtime/services/mod_layout.c), on empty folders made here: tools/test_mod_layout.py
#include "services/mod_layout.c"

#ifdef _WIN32
#include <direct.h>
#define mkdir(p, m) _mkdir(p)
#endif

static int bad;
static char root[600];

static void make(const char *path) {  // (every folder on the way)
    char p[1100];
    snprintf(p, sizeof p, "%s/%s", root, path);
    for (char *c = p + strlen(root) + 1; *c; c++)
        if (*c == '/') { *c = 0; mkdir(p, 0755); *c = '/'; }
    mkdir(p, 0755);
}

static void want(const char *mod, const char *rel) {  // (rel: inside mod, NULL: not a mod)
    char dir[1100], out[1100] = "", exp[1200] = "";
    snprintf(dir, sizeof dir, "%s/%s", root, mod);
    if (rel) snprintf(exp, sizeof exp, "%s%s%s", dir, *rel ? "/" : "", rel);
    bool got = mod_romfs_dir(dir, out, sizeof out);
    if (got != (rel != NULL) || (got && strcmp(out, exp))) printf("%s: got '%s', want '%s'\n", mod, got ? out : "none", rel ? exp : "none"), bad++;
}

int main(int argc, char **argv) {
    snprintf(root, sizeof root, "%s", argc > 1 ? argv[1] : ".");
    make("plain/romfs/world"), want("plain", "romfs");
    make("switch/atmosphere/contents/0100f43008c44000/romfs"), want("switch", "atmosphere/contents/0100f43008c44000/romfs");
    make("down/My Mod/romfs"), want("down", "My Mod/romfs");
    make("loose/world/ik_data"), want("loose", "");
    make("loose2/ik_pokemon/data"), want("loose2", "");
    make("loose3/My Mod/param_chr"), make("loose3/__MACOSX/My Mod/param_chr"), want("loose3", "My Mod");
    make("both/ui"), make("both/romfs/arc"), want("both", "romfs");  // (a romfs folder goes first)
    make("mac/__MACOSX/world"), want("mac", NULL);
    make("two/One/world"), make("two/Two/world"), want("two", NULL);  // (which of them?)
    make("other/pictures"), want("other", NULL);
    make("off/romfs.off/world"), want("off", NULL);  // (turned off by renaming)
    make("off2/disabled_ROMFS/arc"), want("off2", NULL);
    make("off3/_My Mod/world"), want("off3", NULL);
    make("off4/disabled/world"), want("off4", NULL);
    make("off5/Off/arc"), want("off5", NULL);
    make("music/audio/wwise"), want("music", "");
    make("code/exefs"), want("code", NULL);
    make("file"), want("file", NULL);
    char p[700];
    snprintf(p, sizeof p, "%s/file/world", root);
    FILE *f = fopen(p, "w");  // (a file by that name isn't the folder)
    if (f) fclose(f);
    want("file", NULL);
    want("missing", NULL);
    if (!mod_skip_folder("__MACOSX") || !mod_skip_folder(".git") || mod_skip_folder("world")) puts("mod_skip_folder"), bad++;
    puts(bad ? "mod_layout: FAILED" : "mod_layout: ok");
    return bad != 0;
}
