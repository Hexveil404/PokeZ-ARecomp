// The player's own shader list (shader_prep.h): every variant this player's game builds that the shipped list doesn't
// have, kept in cache/shader_seen.txt and prepared after the shipped list on the next start.
//
// Hot path (render thread, once per new pipeline / compute program of the process): the record's text form goes into
// an in-memory queue unless this process queued it already. A writer thread (started at the first record) loads what
// is known (the shipped list and the file), drops records already there and appends the rest in batches about a second
// apart; an atexit handler writes what is still queued. No file I/O on the render thread.
//
// The file is in the shipped list's format (G / C lines, shader_rec_format) plus one header line
// "# shader_seen game <id>": the id of the game files' shaders (shader_seen_prep_done), so a game update drops the
// records whose shaders are gone. Records hold no translator id (they are in NVN terms), so a new translator keeps
// them. Only hashes and pipeline state, as in the shipped list: no game data, no paths.
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#include "nvn.h"
#include "shader_prep.h"

#define SEEN_FILE "cache/shader_seen.txt"
#define SEEN_MAX 20000  // records kept at most

bool shader_seen_on(void) {
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("LARECOMP_SHADER_SEEN");
        v = !(e && *e && !atoi(e));
    }
    return v;
}

// ------------------------------------------------------------------ a set of line hashes (open addressing, 0 = empty)
typedef struct { uint64_t *t; size_t cap, n; } HSet;

static uint64_t line_hash(const char *l, size_t n) {
    uint64_t h = shader_code_hash((const uint8_t *)l, n);
    return h ? h : 1;
}

static bool hs_add(HSet *s, uint64_t h) {  // false: already there
    if (s->n * 2 >= s->cap) {
        size_t cap = s->cap ? s->cap * 2 : 4096;
        uint64_t *t = calloc(cap, sizeof *t);
        for (size_t i = 0; i < s->cap; i++)
            if (s->t[i]) {
                size_t j = s->t[i] & (cap - 1);
                while (t[j]) j = (j + 1) & (cap - 1);
                t[j] = s->t[i];
            }
        free(s->t);
        s->t = t, s->cap = cap;
    }
    size_t j = h & (s->cap - 1);
    while (s->t[j]) {
        if (s->t[j] == h) return false;
        j = (j + 1) & (s->cap - 1);
    }
    s->t[j] = h;
    s->n++;
    return true;
}

static bool hs_has(const HSet *s, uint64_t h) {
    if (!s->cap) return false;
    for (size_t j = h & (s->cap - 1); s->t[j]; j = (j + 1) & (s->cap - 1))
        if (s->t[j] == h) return true;
    return false;
}

// Each G / C line of text (trimmed of \r) -> fn
static void each_record(const char *text, void (*fn)(const char *line, size_t n, void *ctx), void *ctx) {
    for (const char *p = text; p && *p;) {
        const char *e = strchr(p, '\n');
        size_t n = e ? (size_t)(e - p) : strlen(p);
        size_t m = n;
        while (m && (p[m - 1] == '\r' || p[m - 1] == ' ')) m--;
        if (m && (p[0] == 'G' || p[0] == 'C')) fn(p, m, ctx);
        p += n + (e != NULL);
    }
}

static void add_line(const char *l, size_t n, void *s) { hs_add(s, line_hash(l, n)); }

static HSet shipped;  // the shipped list's records (built once, read-only after)
static void shipped_load_once(void) { each_record(shader_prep_shipped_list(), add_line, &shipped); }
static void shipped_load(void) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, shipped_load_once);
}

bool shader_seen_shipped(const char *line) {
    shipped_load();
    return hs_has(&shipped, line_hash(line, strlen(line)));
}

static char *read_all(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *d = n >= 0 ? calloc(1, (size_t)n + 1) : NULL;
    if (d && n > 0 && fread(d, 1, (size_t)n, f) != (size_t)n) d[0] = 0;
    fclose(f);
    return d;
}

// ------------------------------------------------------------------ the queue and the writer
static pthread_mutex_t q_lock = PTHREAD_MUTEX_INITIALIZER;   // the queue, the process set
static pthread_cond_t q_cond = PTHREAD_COND_INITIALIZER;
static pthread_mutex_t f_lock = PTHREAD_MUTEX_INITIALIZER;   // the file, the known set
static HSet q_seen;     // queued by this process
static char **q_tab;
static size_t q_n, q_cap;
static bool writer_started;
typedef struct { ShaderCodeHdr h; uint8_t *d; } CodeEnt;  // (shader_seen_code)
static HSet c_queued;   // shaders whose code this process queued
static CodeEnt *c_tab;
static size_t c_n, c_cap;
static HSet c_known;    // (f_lock) the shaders in SHADER_CODE_FILE
static bool c_known_loaded;

static HSet known;      // the shipped list and the file
static bool known_loaded;
static size_t file_n;   // records in the file
static uint64_t game_id;  // (shader_seen_prep_done; 0: not known yet)

static void known_load(void) {  // (f_lock held)
    if (known_loaded) return;
    known_loaded = true;
    shipped_load();
    for (size_t i = 0; i < shipped.cap; i++)
        if (shipped.t[i]) hs_add(&known, shipped.t[i]);
    char *d = read_all(SEEN_FILE);
    size_t before = known.n;
    each_record(d, add_line, &known);
    file_n = known.n - before;
    free(d);
}

static void write_batch(void) {  // (f_lock held) everything queued -> the file
    pthread_mutex_lock(&q_lock);
    char **tab = q_tab;
    size_t n = q_n;
    q_tab = NULL, q_n = q_cap = 0;
    pthread_mutex_unlock(&q_lock);
    if (!n) return;
    known_load();
    FILE *f = NULL;
    for (size_t i = 0; i < n; i++) {
        uint64_t h = line_hash(tab[i], strlen(tab[i]));
        if (file_n < SEEN_MAX && !hs_has(&known, h)) {
            if (!f) {
                struct stat sb;
                mkdir("cache", 0755);
                bool fresh = stat(SEEN_FILE, &sb) != 0 || sb.st_size == 0;
                f = fopen(SEEN_FILE, "ab");
                if (f && fresh && game_id) fprintf(f, "# shader_seen game %016llx\n", (unsigned long long)game_id);
            }
            if (f && fprintf(f, "%s\n", tab[i]) > 0) { hs_add(&known, h); file_n++; }
            if (file_n == SEEN_MAX) LOG("[shader] seen list full (%d records)\n", SEEN_MAX);
        }
        free(tab[i]);
    }
    free(tab);
    if (f) fclose(f);
}

// The shaders in SHADER_CODE_FILE (f_lock held, once). A file cut short (the process ended in the middle of a write)
// is started again: what follows a broken entry couldn't be found.
static void code_known_load(void) {
    if (c_known_loaded) return;
    c_known_loaded = true;
    FILE *f = fopen(SHADER_CODE_FILE, "rb");
    if (!f) return;
    fseek(f, 0, SEEK_END);
    long end = ftell(f), off = 0;
    ShaderCodeHdr h;
    while (off < end && !fseek(f, off, SEEK_SET) && fread(&h, sizeof h, 1, f) == 1 && h.size &&
           h.size <= (uint64_t)(end - off - (long)sizeof h) &&
           (uint64_t)h.const_offset + h.const_size <= h.size) {  // (the constants inside the code)
        hs_add(&c_known, h.hash);
        off += (long)sizeof h + h.size;
    }
    fclose(f);
    if (off != end) {
        LOG("[shader] %s broken at %ld of %ld bytes: started again\n", SHADER_CODE_FILE, off, end);
        remove(SHADER_CODE_FILE);
        free(c_known.t);
        c_known = (HSet){0};
    }
}

static void write_code(void) {  // (f_lock held) the queued shaders' code -> SHADER_CODE_FILE
    pthread_mutex_lock(&q_lock);
    CodeEnt *tab = c_tab;
    size_t n = c_n;
    c_tab = NULL, c_n = c_cap = 0;
    pthread_mutex_unlock(&q_lock);
    if (!n) return;
    code_known_load();
    FILE *f = NULL;
    for (size_t i = 0; i < n; i++) {
        if (hs_add(&c_known, tab[i].h.hash)) {
            if (!f) mkdir("cache", 0755), f = fopen(SHADER_CODE_FILE, "ab");
            if (f) fwrite(&tab[i].h, sizeof tab[i].h, 1, f), fwrite(tab[i].d, 1, tab[i].h.size, f);
        }
        free(tab[i].d);
    }
    free(tab);
    if (f) fclose(f);
}

static void *writer(void *arg) {
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&q_lock);
        while (!q_n && !c_n) pthread_cond_wait(&q_cond, &q_lock);
        pthread_mutex_unlock(&q_lock);
        struct timespec ts = {1, 0};  // (gather a batch: new pipelines come in bursts)
        nanosleep(&ts, NULL);
        pthread_mutex_lock(&f_lock);
        write_batch();
        write_code();
        pthread_mutex_unlock(&f_lock);
    }
    return NULL;
}

static void at_exit(void) {
    if (pthread_mutex_trylock(&f_lock)) return;  // (the writer is at it, or quit came from inside it)
    write_batch();
    write_code();
    pthread_mutex_unlock(&f_lock);
}

static void writer_kick(void) {  // (q_lock held) something queued
    if (!writer_started) {
        writer_started = true;
        pthread_t t;
        if (pthread_create(&t, NULL, writer, NULL) == 0) pthread_detach(t);
        atexit(at_exit);
    }
    pthread_cond_signal(&q_cond);
}

void shader_seen_note(const ShaderRec *r) {
    if (!shader_seen_on() || !r->vs || (r->kind == 'G' && !r->fs && !r->xfb_count[0])) return;
    char line[2048];
    shader_rec_format(r, line, sizeof line);
    pthread_mutex_lock(&q_lock);
    if (hs_add(&q_seen, line_hash(line, strlen(line)))) {
        if (q_n == q_cap) q_tab = rt_grow(q_tab, sizeof *q_tab * (q_cap = q_cap ? q_cap * 2 : 256));
        q_tab[q_n++] = strdup(line);
        writer_kick();
    }
    pthread_mutex_unlock(&q_lock);
}

void shader_seen_code(uint64_t hash, const NvnShaderStage *s) {
    if (!shader_seen_on() || !hash || !s->code_addr || !s->const_offset) return;
    pthread_mutex_lock(&q_lock);
    if (hs_add(&c_queued, hash)) {  // (copied now: the game may reuse that memory before the writer gets to it)
        uint32_t size = s->const_offset + s->const_size;
        uint8_t *d = malloc(size);
        if (d) {
            memcpy(d, (const void *)(uintptr_t)s->code_addr, size);
            if (c_n == c_cap) c_tab = rt_grow(c_tab, sizeof *c_tab * (c_cap = c_cap ? c_cap * 2 : 256));
            c_tab[c_n++] = (CodeEnt){{hash, size, s->const_offset, s->const_size, 0}, d};
            writer_kick();
        }
    }
    pthread_mutex_unlock(&q_lock);
}

// ------------------------------------------------------------------ preparation (shader_prep.c)
char *shader_seen_read(uint64_t *file_game) {
    *file_game = 0;
    if (!shader_seen_on()) return NULL;
    pthread_mutex_lock(&f_lock);
    char *d = read_all(SEEN_FILE);
    pthread_mutex_unlock(&f_lock);
    unsigned long long g;
    if (d && sscanf(d, "# shader_seen game %llx", &g) == 1) *file_game = g;
    return d;
}

void shader_seen_prep_done(uint64_t game, const char *keep) {
    if (!shader_seen_on()) return;
    pthread_mutex_lock(&f_lock);
    game_id = game;
    if (keep) {  // another game: the records whose shaders it still has, under its id
        size_t n = strlen(keep);
        char *d = malloc(n + 64);
        int o = snprintf(d, 64, "# shader_seen game %016llx\n", (unsigned long long)game);
        memcpy(d + o, keep, n);
        shader_cache_write(SEEN_FILE, d, (size_t)o + n);
        free(d);
        if (known_loaded) {  // (written records now gone stay known: this run doesn't add them again)
            HSet k = {0};
            each_record(keep, add_line, &k);
            file_n = k.n;
            free(k.t);
        }
    }
    pthread_mutex_unlock(&f_lock);
}
