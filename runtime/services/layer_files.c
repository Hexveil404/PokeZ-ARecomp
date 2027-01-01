// The layers' files (layer_files.h). A mod can have hundreds of thousands: a stat of each, twice in a row, took #599's
// player 48 s. Here a folder's listing tells folders from files, and each file is asked for its size once, on several
// threads (the sizes in a Windows listing can be old ones for hard links, and 0 for links).
#include "layer_files.h"

#include <dirent.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

static bool entry_is_dir(const char *dir, const char *name) {
    char p[2400];
    struct stat sb;
    return snprintf(p, sizeof p, "%s/%s", dir, name) < (int)sizeof p && !stat(p, &sb) && S_ISDIR(sb.st_mode);
}

#ifdef _WIN32
bool list_folder(const char *dir, bool (*entry)(void *, const char *, bool), void *ctx) {
    wchar_t w[1400];
    const int k = MultiByteToWideChar(CP_UTF8, 0, dir, -1, w, 1400 - 2);
    if (k <= 1) return false;
    wcscpy(w + k - 1, L"/*");
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileExW(w, FindExInfoBasic, &fd, FindExSearchNameMatch, NULL, FIND_FIRST_EX_LARGE_FETCH);
    if (h == INVALID_HANDLE_VALUE) return false;
    do {
        char name[MAX_PATH * 3 + 1];
        if (!WideCharToMultiByte(CP_UTF8, 0, fd.cFileName, -1, name, sizeof name, NULL, NULL)) continue;
        if (!strcmp(name, ".") || !strcmp(name, "..")) continue;
        const bool link = fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT;  // (a link, a junction, a OneDrive file)
        if (!entry(ctx, name, link ? entry_is_dir(dir, name) : (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0)) break;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return true;
}
#else
bool list_folder(const char *dir, bool (*entry)(void *, const char *, bool), void *ctx) {
    DIR *d = opendir(dir);
    if (!d) return false;
    for (struct dirent *e; (e = readdir(d));) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        const bool known = e->d_type == DT_DIR || e->d_type == DT_REG;  // (not for links, and some file systems don't say)
        if (!entry(ctx, e->d_name, known ? e->d_type == DT_DIR : entry_is_dir(dir, e->d_name))) break;
    }
    closedir(d);
    return true;
}
#endif

typedef struct {
    const char *root;
    int layer;
    char rel[1024];  // the folder being listed
    size_t len;
    LayerFile *f;
    int n, cap;
} Walk;

static bool walk_entry(void *ctx, const char *name, bool is_dir);
static void walk(Walk *w) {
    char dir[2200];
    snprintf(dir, sizeof dir, "%s/%s", w->root, w->rel);
    list_folder(dir, walk_entry, w);
}
static bool walk_entry(void *ctx, const char *name, bool is_dir) {
    Walk *w = ctx;
    if (name[0] == '.') return true;
    const size_t was = w->len, room = sizeof w->rel - was;
    const int k = snprintf(w->rel + was, room, "%s%s", was ? "/" : "", name);
    if (k > 0 && (size_t)k < room) {
        w->len = was + (size_t)k;
        if (is_dir) walk(w);
        else {
            if (w->n == w->cap) {
                LayerFile *more = realloc(w->f, sizeof *more * (w->cap ? w->cap * 2 : 256));
                if (!more) return false;
                w->f = more, w->cap = w->cap ? w->cap * 2 : 256;
            }
            char *rel = strdup(w->rel);
            if (!rel) return false;
            w->f[w->n++] = (LayerFile){.rel = rel, .layer = w->layer};
        }
    }
    w->len = was, w->rel[was] = 0;
    return true;
}

typedef struct {
    const char (*roots)[1100];
    LayerFile *f;
    int n;
    _Atomic int next;
} Sizes;
static void *sizes_run(void *arg) {
    Sizes *s = arg;
    for (int i; (i = atomic_fetch_add(&s->next, 64)) < s->n;)
        for (int k = i; k < i + 64 && k < s->n; k++) {
            char p[2200];
            struct stat sb;
            snprintf(p, sizeof p, "%s/%s", s->roots[s->f[k].layer], s->f[k].rel);
            if (stat(p, &sb) || S_ISDIR(sb.st_mode)) s->f[k].skip = true;  // (gone, or a link to nothing)
            else s->f[k].size = (uint64_t)sb.st_size;
        }
    return NULL;
}

int layer_files_list(const char (*roots)[1100], int nroots, LayerFile **out) {
    Walk w = {0};
    for (int i = 0; i < nroots; i++) {
        w.root = roots[i], w.layer = i;
        walk(&w);
    }
    Sizes s = {.roots = roots, .f = w.f, .n = w.n};
    pthread_t t[7];
    int nt = 0;
    while (w.n >= 1000 && nt < 7 && !pthread_create(&t[nt], NULL, sizes_run, &s)) nt++;
    sizes_run(&s);
    while (nt) pthread_join(t[--nt], NULL);
    int n = 0;
    for (int i = 0; i < w.n; i++) {
        if (w.f[i].skip) free(w.f[i].rel);
        else w.f[n++] = w.f[i];
    }
    *out = w.f;
    return n;
}

static int by_path(const void *a, const void *b) {  // (the same path: the earlier layer first)
    const LayerFile *x = *(LayerFile *const *)a, *y = *(LayerFile *const *)b;
    const int c = strcmp(x->rel, y->rel);
    return c ? c : (x > y) - (x < y);
}
void layer_files_first(LayerFile *f, int n) {
    LayerFile **s = malloc(sizeof *s * (size_t)(n + 1));
    int k = 0;
    for (int i = 0; s && i < n; i++) if (!f[i].skip) s[k++] = &f[i];
    if (k) qsort(s, k, sizeof *s, by_path);
    for (int i = 1; i < k; i++) if (!strcmp(s[i]->rel, s[i - 1]->rel)) s[i]->skip = true;
    free(s);
}

void layer_files_free(LayerFile *f, int n) {
    for (int i = 0; i < n; i++) free(f[i].rel);
    free(f);
}
