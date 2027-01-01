// The layers' files (runtime/services/layer_files.c) against the plain way, a stat of every entry and each file compared
// with all those before it, on folders made by tools/test_layer_files.py
#include "services/layer_files.c"

static char ref_rel[8000][300];
static uint64_t ref_size[8000];
static int ref_layer[8000], ref_n, bad;

static void ref_walk(const char *root, const char *rel, int layer) {
    char dir[1400];
    snprintf(dir, sizeof dir, "%s/%s", root, rel);
    DIR *d = opendir(dir);
    if (!d) return;
    for (struct dirent *e; (e = readdir(d));) {
        if (e->d_name[0] == '.') continue;
        char r[300], p[1700];
        struct stat sb;
        snprintf(r, sizeof r, "%s%s%s", rel, rel[0] ? "/" : "", e->d_name);
        snprintf(p, sizeof p, "%s/%s", root, r);
        if (stat(p, &sb)) continue;
        if (S_ISDIR(sb.st_mode)) { ref_walk(root, r, layer); continue; }
        if (ref_n == 8000) { bad++; break; }
        strcpy(ref_rel[ref_n], r), ref_size[ref_n] = (uint64_t)sb.st_size, ref_layer[ref_n++] = layer;
    }
    closedir(d);
}

static bool first_only(void *ctx, const char *name, bool is_dir) {
    (void)name, (void)is_dir;
    ++*(int *)ctx;
    return false;
}

int main(int argc, char **argv) {
    static char roots[4][1100];
    const char *names[4] = {"one", "missing", "two", "three"};
    for (int i = 0; i < 4; i++) {
        snprintf(roots[i], sizeof roots[i], "%s/%s", argc > 1 ? argv[1] : ".", names[i]);
        ref_walk(roots[i], "", i);
    }
    LayerFile *f;
    const int n = layer_files_list(roots, 4, &f);
    if (n != ref_n || n < 1000) printf("%d files, want %d\n", n, ref_n), bad++;
    for (int i = 0; i < n && i < ref_n; i++)
        if (strcmp(f[i].rel, ref_rel[i]) || f[i].size != ref_size[i] || f[i].layer != ref_layer[i])
            printf("%d: %d %s %llu, want %d %s %llu\n", i, f[i].layer, f[i].rel, (unsigned long long)f[i].size, ref_layer[i], ref_rel[i],
                   (unsigned long long)ref_size[i]), bad++;
    int again = 0;
    f[0].skip = true;  // (a file left out doesn't hide a later layer's)
    layer_files_first(f, n);
    for (int i = 1; i < n && i < ref_n; i++) {
        bool dup = false;
        for (int j = 1; j < i && !dup; j++) dup = !strcmp(ref_rel[j], ref_rel[i]);
        again += dup;
        if (f[i].skip != dup) printf("%s of layer %d: %s\n", f[i].rel, f[i].layer, dup ? "not seen as a repeated one" : "left out"), bad++;
    }
    if (!again) printf("no file is in two layers\n"), bad++;
    layer_files_free(f, n);
    int seen = 0;
    if (list_folder(roots[1], first_only, &seen) || seen) printf("a missing folder was listed\n"), bad++;
    if (!list_folder(roots[0], first_only, &seen) || seen != 1) printf("the listing went on after its stop: %d\n", seen), bad++;
    printf("%d files, %d of them in an earlier layer too: %s\n", n, again, bad ? "FAILED" : "ok");
    return bad != 0;
}
