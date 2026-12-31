// Shader variant records, the recorder and first-visit counts (see shader_prep.h).
#include <dirent.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#ifdef _WIN32
#include <windows.h>
#endif

#include "nvn.h"
#include "shader_prep.h"
#include "../game_addresses.h"
#include "../settings.h"

uint64_t shader_code_hash(const uint8_t *code, size_t n) {  // FNV-1a, 64-bit
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < n; i++) { h ^= code[i]; h *= 0x100000001B3ull; }
    return h;
}

uint64_t shader_stage_hash(const struct NvnShaderStage *s) {
    if (!s->code_addr || !s->const_offset) return 0;
    return shader_code_hash((const uint8_t *)(uintptr_t)s->code_addr, (size_t)s->const_offset + s->const_size);
}

// ------------------------------------------------------------------ stale-program detector (shader_prep.h)
static uint32_t fp_len(const struct NvnShaderStage *s) { return s->const_offset ? s->const_offset + s->const_size : 0; }

static void fp_sample(const struct NvnShaderStage *s, uint32_t len, uint32_t w[4]) {
    const uint32_t *code = (const uint32_t *)(uintptr_t)s->code_addr;
    uint32_t n = len / 4;  // (len >= 4: checked by the caller)
    w[0] = code[n > 0x20 ? 0x20 : 0];  // the first instruction word (after the NVN header and the program header)
    w[1] = code[n / 3];
    w[2] = code[2 * (n / 3)];
    w[3] = code[n - 1];                // the last word of the constants
}

void shader_fp_check(ShaderFp *fp, const struct NvnShaderStage *s, const char *stage) {
    if (fp->state == 2) return;
    uint32_t len = fp_len(s), w[4];
    if (fp->state == 0) {
        if (!s->code_addr || len < 4) { fp->state = 2; return; }
        fp->hash = shader_stage_hash(s);
        fp->len = len;
        fp_sample(s, len, fp->w);
        fp->state = 1;
        return;
    }
    if (len == fp->len && s->code_addr) {
        fp_sample(s, len, w);
        if (!memcmp(w, fp->w, sizeof w)) return;
    }
    fp->state = 2;  // (reported once per fingerprint: no per-draw rehash after this)
    static _Atomic int logged;
    if (atomic_fetch_add(&logged, 1) < 16)
        LOG("[shader] stale program: code %" PRIx64 " was %016" PRIx64 " now %016" PRIx64 " (stage %s, %#x -> %#x bytes)\n",
            s->code_addr, fp->hash, s->code_addr && len ? shader_stage_hash(s) : 0, stage, fp->len, len);
}

uint8_t shader_topo_class(uint32_t mode) { return mode == 0 ? 0 : mode == 1 || mode == 3 ? 1 : 2; }

// ------------------------------------------------------------------ text form
// G vs=<hash> fs=<hash> f=<flags> a=<attrib,...> s=<stride/divisor,...> c=<format[:view],...> d=<depth> n=<samples>
//   m=<channel mask> b=<blend enables> B=<blend state of each target, 16 hex digits,...> k=<a2c> t=<topology> p=<fill>
// C cs=<hash> l=<x,y,z> [s=<shared memory bytes>]
void shader_rec_format(const ShaderRec *r, char *out, size_t n) {
    size_t o = 0;
#define PUT(...) do { if (o < n) o += (size_t)snprintf(out + o, n - o, __VA_ARGS__); } while (0)
    if (r->kind == 'C') {
        PUT("C cs=%016" PRIx64 " l=%u,%u,%u", r->vs, r->local[0], r->local[1], r->local[2]);
        if (r->shared) PUT(" s=%u", r->shared);  // (decimal; only when there is some: older lines stay as they were)
        return;
    }
    PUT("G vs=%016" PRIx64 " fs=%016" PRIx64 " f=%x a=", r->vs, r->fs, r->flags);
    for (int i = 0; i < r->nattrib; i++) PUT("%s%x", i ? "," : "", r->attrib[i]);
    PUT(" s=");
    for (int i = 0; i < r->nstream; i++) PUT("%s%x/%x", i ? "," : "", r->stream[i][0], r->stream[i][1]);
    PUT(" c=");
    for (int i = 0; i < r->ncolor; i++) {
        PUT("%s%x", i ? "," : "", r->color[i]);
        if (r->cview[i]) PUT(":%x", r->cview[i]);
    }
    PUT(" d=%x n=%u m=%x b=%x B=", r->depth, r->samples, r->channel_mask, r->blend_on);
    bool first = true;
    for (int i = 0; i < 8; i++) {
        if (!((r->blend_on >> i) & 1)) continue;
        PUT("%s", first ? "" : ",");
        first = false;
        for (int k = 0; k < 8; k++) PUT("%02x", r->blend[i][k]);
    }
    PUT(" k=%u t=%u p=%u", r->a2c, r->topo, r->poly_fill);
    if (r->fstencil || r->fsint) PUT(" x=%x/%x", r->fstencil, r->fsint);  // (only then: other records' lines stay as they were)
    for (int i = 0; i < 4 && r->xfb_count[i]; i++) PUT("%s%x/%x", i ? "," : " u=", r->xfb_count[i], r->xfb_stride[i]);
#undef PUT
}

static const char *field(const char *line, const char *name) {  // value after " name=" (or at the start)
    size_t l = strlen(name);
    for (const char *p = line; (p = strstr(p, name)); p++)
        if ((p == line || p[-1] == ' ') && p[l] == '=') return p + l + 1;
    return NULL;
}

static int hex_list(const char *p, uint32_t *out, int max) {  // "a,b,c" (hex) up to a space / the end
    int n = 0;
    while (p && *p && *p != ' ' && *p != '\n' && *p != '\r' && n < max) {
        char *e;
        out[n++] = (uint32_t)strtoul(p, &e, 16);
        if (e == p) return -1;
        p = *e == ',' ? e + 1 : e;
    }
    return n;
}

bool shader_rec_parse(const char *line, ShaderRec *r) {
    memset(r, 0, sizeof *r);
    while (*line == ' ' || *line == '\t') line++;
    if (line[0] != 'G' && line[0] != 'C') return false;
    r->kind = line[0];
    const char *v;
    if (r->kind == 'C') {
        if (!(v = field(line, "cs"))) return false;
        r->vs = strtoull(v, NULL, 16);
        if (!(v = field(line, "l"))) return false;
        for (int i = 0; i < 3; i++) {  // (decimal)
            char *e;
            r->local[i] = (uint32_t)strtoul(v, &e, 10);
            if (e == v) return false;
            v = *e == ',' ? e + 1 : e;
        }
        if ((v = field(line, "s"))) r->shared = (uint32_t)strtoul(v, NULL, 10);
        return r->vs != 0;
    }
    if (!(v = field(line, "vs"))) return false;
    r->vs = strtoull(v, NULL, 16);
    if (!(v = field(line, "fs"))) return false;
    r->fs = strtoull(v, NULL, 16);
    if ((v = field(line, "f"))) r->flags = (uint8_t)strtoul(v, NULL, 16);
    if ((v = field(line, "x"))) {
        char *e;
        r->fstencil = (uint32_t)strtoul(v, &e, 16);
        if (*e == '/') r->fsint = (uint32_t)strtoul(e + 1, NULL, 16);
    }
    int n = (v = field(line, "a")) ? hex_list(v, r->attrib, 16) : 0;
    if (n < 0) return false;
    r->nattrib = (uint8_t)n;
    if ((v = field(line, "s"))) {
        while (*v && *v != ' ' && r->nstream < 16) {
            char *e;
            r->stream[r->nstream][0] = (uint32_t)strtoul(v, &e, 16);
            if (*e != '/') return false;
            r->stream[r->nstream][1] = (uint32_t)strtoul(e + 1, &e, 16);
            r->nstream++;
            v = *e == ',' ? e + 1 : e;
        }
    }
    if ((v = field(line, "c"))) {
        while (*v && *v != ' ' && r->ncolor < 8) {
            char *e;
            r->color[r->ncolor] = (uint32_t)strtoul(v, &e, 16);
            if (*e == ':') r->cview[r->ncolor] = (uint32_t)strtoul(e + 1, &e, 16);
            r->ncolor++;
            v = *e == ',' ? e + 1 : e;
        }
    }
    if ((v = field(line, "d"))) r->depth = (uint32_t)strtoul(v, NULL, 16);
    r->samples = (v = field(line, "n")) ? (uint32_t)strtoul(v, NULL, 16) : 1;
    if (!r->samples) r->samples = 1;
    if ((v = field(line, "m"))) r->channel_mask = (uint32_t)strtoul(v, NULL, 16);
    if ((v = field(line, "b"))) r->blend_on = (uint8_t)strtoul(v, NULL, 16);
    if ((v = field(line, "B"))) {
        for (int i = 0; i < 8; i++) {
            if (!((r->blend_on >> i) & 1)) continue;
            for (int k = 0; k < 8; k++) {
                unsigned b;
                if (sscanf(v, "%2x", &b) != 1) return false;
                r->blend[i][k] = (uint8_t)b;
                v += 2;
            }
            if (*v == ',') v++;
        }
    }
    if ((v = field(line, "k"))) r->a2c = (uint8_t)strtoul(v, NULL, 16);
    r->topo = (v = field(line, "t")) ? (uint8_t)strtoul(v, NULL, 16) : 2;
    r->poly_fill = (v = field(line, "p")) ? (uint8_t)strtoul(v, NULL, 16) : 1;
    v = field(line, "u");
    for (int i = 0; v && i < 4 && *v > ' '; i++) {
        char *e;
        r->xfb_count[i] = (uint8_t)strtoul(v, &e, 16);
        if (*e != '/') return false;
        r->xfb_stride[i] = (uint16_t)strtoul(e + 1, &e, 16);
        v = *e == ',' ? e + 1 : e;
    }
    return r->vs && (r->fs || r->xfb_count[0]);
}

// ------------------------------------------------------------------ recorder (LARECOMP_RECORD_KEYS)
static pthread_mutex_t rec_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t *rec_seen;  // line hashes (open addressing, 0 = empty)
static size_t rec_cap, rec_n;

static bool seen_add(uint64_t h) {  // false: already there
    if (!h) h = 1;
    if (rec_n * 2 >= rec_cap) {
        size_t cap = rec_cap ? rec_cap * 2 : 4096;
        uint64_t *t = calloc(cap, sizeof *t);
        for (size_t i = 0; i < rec_cap; i++)
            if (rec_seen[i]) {
                size_t j = rec_seen[i] & (cap - 1);
                while (t[j]) j = (j + 1) & (cap - 1);
                t[j] = rec_seen[i];
            }
        free(rec_seen);
        rec_seen = t, rec_cap = cap;
    }
    size_t j = h & (rec_cap - 1);
    while (rec_seen[j]) {
        if (rec_seen[j] == h) return false;
        j = (j + 1) & (rec_cap - 1);
    }
    rec_seen[j] = h;
    rec_n++;
    return true;
}

static const char *rec_path(void) {
    static const char *p;
    static int done;
    if (!done) { p = getenv("LARECOMP_RECORD_KEYS"); if (p && !*p) p = NULL; done = 1; }
    return p;
}

bool shader_rec_recording(void) { return rec_path() != NULL || shader_seen_on(); }

void shader_rec_note(const ShaderRec *r) {
    shader_seen_note(r);  // (the player's own list: queued, written off this thread)
    const char *path = rec_path();
    if (!path) return;
    char line[2048];
    shader_rec_format(r, line, sizeof line);
    pthread_mutex_lock(&rec_lock);
    static bool loaded;
    if (!loaded) {  // (an earlier run's records: appended to, never repeated)
        loaded = true;
        FILE *f = fopen(path, "r");
        char l[2048];
        while (f && fgets(l, sizeof l, f)) {
            l[strcspn(l, "\r\n")] = 0;
            if (l[0] == 'G' || l[0] == 'C') seen_add(shader_code_hash((const uint8_t *)l, strlen(l)));
        }
        if (f) fclose(f);
    }
    if (seen_add(shader_code_hash((const uint8_t *)line, strlen(line)))) {
        FILE *f = fopen(path, "a");
        if (f) { fprintf(f, "%s\n", line); fclose(f); }
    }
    pthread_mutex_unlock(&rec_lock);
}

// ------------------------------------------------------------------ first visits
// (once per program / pipeline / compute shader for the process: a reboot into another seed builds them again, from
// the system's shader caches)
void shader_first_visit(const char *what, uint64_t a, uint64_t b, uint64_t id) {
    static _Atomic int n;
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    static uint64_t *seen;
    static size_t cap, cnt;
    uint64_t h = id ^ (uint64_t)(uint8_t)what[1] << 56;
    if (!h) h = 1;
    pthread_mutex_lock(&lock);
    if (cnt * 2 >= cap) {
        size_t nc = cap ? cap * 2 : 1024;
        uint64_t *t = calloc(nc, sizeof *t);
        for (size_t i = 0; i < cap; i++)
            if (seen[i]) {
                size_t j = seen[i] & (nc - 1);
                while (t[j]) j = (j + 1) & (nc - 1);
                t[j] = seen[i];
            }
        free(seen);
        seen = t, cap = nc;
    }
    size_t j = h & (cap - 1);
    while (seen[j] && seen[j] != h) j = (j + 1) & (cap - 1);
    bool fresh = !seen[j];
    if (fresh) seen[j] = h, cnt++;
    pthread_mutex_unlock(&lock);
    if (!fresh) return;
    int k = ++n;
    if (b) LOG("[shader] first visit %d: %s %016" PRIx64 " %016" PRIx64 "\n", k, what, a, b);
    else LOG("[shader] first visit %d: %s %016" PRIx64 "\n", k, what, a);
}

// ------------------------------------------------------------------ index of the game files' shaders
// Every shader in the player's game files, by code hash: the BNSH containers (nn::gfx shader files) in the shader
// archives (*.bfsha), the effects (*.ptcl) and the UI archives (*.arc). Only locations are kept (file, offset).
typedef struct { uint64_t hash; uint32_t file, off, size, const_offset, const_size; } IdxEnt;
static IdxEnt *idx_tab;
static size_t idx_cap, idx_n;
typedef struct { char *path; uint8_t *mem; bool kept; } IdxSrc;  // a game file, or (the main module's read-only data) memory; kept: idx_store's
static IdxSrc *idx_files;
static int idx_nfiles;

static void idx_add(uint64_t h, uint32_t file, uint32_t off, uint32_t size, uint32_t coff, uint32_t csize) {
    if (!h) return;
    if (idx_n * 2 >= idx_cap) {
        size_t cap = idx_cap ? idx_cap * 2 : 16384;
        IdxEnt *t = calloc(cap, sizeof *t);
        for (size_t i = 0; i < idx_cap; i++)
            if (idx_tab[i].hash) {
                size_t j = idx_tab[i].hash & (cap - 1);
                while (t[j].hash) j = (j + 1) & (cap - 1);
                t[j] = idx_tab[i];
            }
        free(idx_tab);
        idx_tab = t, idx_cap = cap;
    }
    size_t j = h & (idx_cap - 1);
    while (idx_tab[j].hash) {
        if (idx_tab[j].hash == h) return;
        j = (j + 1) & (idx_cap - 1);
    }
    idx_tab[j] = (IdxEnt){h, file, off, size, coff, csize};
    idx_n++;
}

static const IdxEnt *idx_find(uint64_t h) {
    if (!idx_cap || !h) return NULL;
    for (size_t j = h & (idx_cap - 1); idx_tab[j].hash; j = (j + 1) & (idx_cap - 1))
        if (idx_tab[j].hash == h) return &idx_tab[j];
    return NULL;
}

static uint32_t rd32(const uint8_t *d, size_t o) { uint32_t v; memcpy(&v, d + o, 4); return v; }
static uint64_t rd64(const uint8_t *d, size_t o) { uint64_t v; memcpy(&v, d + o, 8); return v; }

// Code offsets seen in the current file
static uint64_t *off_tab;
static size_t off_cap, off_n;
static void off_reset(void) { if (off_tab) memset(off_tab, 0, off_cap * sizeof *off_tab); off_n = 0; }
static bool off_add(uint64_t o) {  // false: seen
    o++;  // (0 = empty)
    if (off_n * 2 >= off_cap) {
        size_t cap = off_cap ? off_cap * 2 : 4096;
        uint64_t *t = calloc(cap, sizeof *t);
        for (size_t i = 0; i < off_cap; i++)
            if (off_tab[i]) {
                size_t j = (off_tab[i] * 0x9E3779B97F4A7C15ull >> 20) & (cap - 1);
                while (t[j]) j = (j + 1) & (cap - 1);
                t[j] = off_tab[i];
            }
        free(off_tab);
        off_tab = t, off_cap = cap;
    }
    size_t j = (o * 0x9E3779B97F4A7C15ull >> 20) & (off_cap - 1);
    while (off_tab[j]) {
        if (off_tab[j] == o) return false;
        j = (j + 1) & (off_cap - 1);
    }
    off_tab[j] = o;
    off_n++;
    return true;
}

// (offsets are the file's own 64 bits: added up first, a huge one wrapped around and passed)
static bool within(uint64_t at, uint64_t n, uint64_t size) { return at <= size && n <= size - at; }
// One BNSH container at d[b..]: its shader programs' stage codes. Every offset is checked against the container.
static void idx_bnsh(const uint8_t *d, size_t n, size_t b, uint32_t file) {
    if (b + 0x20 > n || memcmp(d + b + 0xC, "\xff\xfe", 2)) return;
    size_t fsz = rd32(d, b + 0x1C), first;
    if (fsz < 0x40 || b + fsz > n) return;
    first = (size_t)d[b + 0x16] | (size_t)d[b + 0x17] << 8;
    if (first + 0x28 > fsz || memcmp(d + b + first, "grsc", 4)) return;
    size_t c = first + 0x10;                      // container data: variation count +0xC, variations +0x10
    uint32_t nvar = rd32(d, b + c + 0xC);
    uint64_t pvar = rd64(d, b + c + 0x10);
    if (pvar >= fsz || nvar > (fsz - pvar) / 0x40) return;
    for (uint32_t v = 0; v < nvar; v++) {
        uint64_t pbin = rd64(d, b + pvar + (uint64_t)v * 0x40 + 0x10);  // variation: binary program
        if (!pbin || !within(pbin, 0x38, fsz)) continue;
        for (int s = 0; s < 6; s++) {                                     // program: stage codes +8 (VS..CS)
            uint64_t pc = rd64(d, b + pbin + 8 + 8 * (uint64_t)s);
            if (!pc || !within(pc, 0x20, fsz)) continue;
            uint64_t pctl = rd64(d, b + pc + 8), pcode = rd64(d, b + pc + 0x10);
            uint32_t csz = rd32(d, b + pc + 0x18);
            if (!within(pctl, 0x750, fsz) || pcode >= fsz || csz > fsz - pcode) continue;
            uint32_t coff = rd32(d, b + pctl + 0x700), cs = rd32(d, b + pctl + 0x6FC);
            if (!coff || coff > csz || cs > csz - coff) continue;
            uint32_t len = coff + cs;
            if (!off_add(b + pcode)) continue;  // (variations share code: hash each once)
            idx_add(shader_code_hash(d + b + pcode, len), file, (uint32_t)(b + pcode), len, coff, cs);
        }
    }
}

static void idx_file(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *d = n > 0 && n < 0x7FFFFFFF ? malloc((size_t)n) : NULL;
    if (d && fread(d, 1, (size_t)n, f) == (size_t)n) {
        uint32_t file = (uint32_t)idx_nfiles;
        bool any = false;
        off_reset();
        for (size_t i = 0; i + 8 <= (size_t)n; i += 8)  // (containers are aligned)
            if (!memcmp(d + i, "BNSH\0\0\0\0", 8)) { any = true; idx_bnsh(d, (size_t)n, i, file); }
        if (any) {
            idx_files = rt_grow(idx_files, sizeof *idx_files * (size_t)(idx_nfiles + 1));
            idx_files[idx_nfiles++] = (IdxSrc){strdup(path), NULL};
        }
    }
    free(d);
    fclose(f);
}

// The main module (exefs/main, an NSO) holds a few shaders of its own in its data (LZ4-compressed in the file): its
// read-only and read-write data segments are kept decompressed for the run when they have any
size_t rt_lz4_decompress(const uint8_t *src, size_t srclen, uint8_t *dst, size_t dstlen);
static void idx_nso(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *raw = n > 0x100 && n < 0x7FFFFFFF ? malloc((size_t)n) : NULL;
    if (raw && fread(raw, 1, (size_t)n, f) == (size_t)n && !memcmp(raw, "NSO0", 4)) {
        uint32_t flags = rd32(raw, 0xC);
        for (int sg = 1; sg < 3; sg++) {  // header: segment {file offset, memory offset, size} at 0x10 + 16 * i,
            uint32_t foff = rd32(raw, 0x10 + 16 * sg), size = rd32(raw, 0x18 + 16 * sg), csize = rd32(raw, 0x60 + 4 * sg);
            uint8_t *seg = size && size < (256u << 20) ? malloc(size) : NULL;  // file sizes at 0x60 + 4 * i
            bool ok = seg && (uint64_t)foff + csize <= (uint64_t)n;
            if (ok && (flags & (1u << sg))) ok = rt_lz4_decompress(raw + foff, csize, seg, size) == size;
            else if (ok) ok = csize >= size, memcpy(seg, raw + foff, ok ? size : 0);
            bool any = false;
            uint32_t file = (uint32_t)idx_nfiles;
            off_reset();
            for (size_t i = 0; ok && i + 8 <= size; i += 8)
                if (!memcmp(seg + i, "BNSH\0\0\0\0", 8)) { any = true; idx_bnsh(seg, size, i, file); }
            if (any) {
                idx_files = rt_grow(idx_files, sizeof *idx_files * (size_t)(idx_nfiles + 1));
                idx_files[idx_nfiles++] = (IdxSrc){NULL, seg};
            } else free(seg);
        }
    }
    free(raw);
    fclose(f);
}

// The shaders' code this player's runs kept (shader_seen.c shader_seen_code: Pokémon Z-A's are in no file the index
// reads). Read by header only; a broken tail is left out (shader_seen.c starts such a file again)
static void idx_store(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return;
    fseek(f, 0, SEEK_END);
    long end = ftell(f), off = 0;
    uint32_t file = (uint32_t)idx_nfiles;
    bool any = false;
    ShaderCodeHdr h;
    while (off < end && !fseek(f, off, SEEK_SET) && fread(&h, sizeof h, 1, f) == 1 && h.size &&
           h.size <= (uint64_t)(end - off - (long)sizeof h) &&
           (uint64_t)h.const_offset + h.const_size <= h.size) {  // (the constants inside the code)
        idx_add(h.hash, file, (uint32_t)(off + (long)sizeof h), h.size, h.const_offset, h.const_size);
        any = true;
        off += (long)sizeof h + h.size;
    }
    fclose(f);
    if (any) {
        idx_files = rt_grow(idx_files, sizeof *idx_files * (size_t)(idx_nfiles + 1));
        idx_files[idx_nfiles++] = (IdxSrc){strdup(path), NULL, true};
    }
}

static void idx_dir(const char *dir, int depth) {
    DIR *dd = depth < 8 ? opendir(dir) : NULL;
    if (!dd) return;
    struct dirent *e;
    while ((e = readdir(dd))) {
        if (e->d_name[0] == '.') continue;
        char p[1024];
        snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
        size_t l = strlen(e->d_name);
        const char *ext = l > 5 ? e->d_name + l - 5 : "";
        if (!strcmp(ext, "bfsha") || !strcmp(ext, ".ptcl") || (l > 4 && !strcmp(e->d_name + l - 4, ".arc"))) idx_file(p);
        else {
            struct stat sb;
            if (stat(p, &sb) == 0 && S_ISDIR(sb.st_mode)) idx_dir(p, depth + 1);
        }
    }
    closedir(dd);
}

// The shader's code (+ its constants), read from the game files; NULL: not there
static uint8_t *blob_read(const IdxEnt *e, ShaderBlob *b, FILE **files) {
    uint8_t *d = calloc(1, (size_t)e->size + 0x100);  // (zero padding past the constants)
    if (idx_files[e->file].mem) memcpy(d, idx_files[e->file].mem + e->off, e->size);
    else {
        FILE **f = &files[e->file];
        if (!*f && !(*f = fopen(idx_files[e->file].path, "rb"))) { free(d); return NULL; }
        if (fseek(*f, (long)e->off, SEEK_SET) || fread(d, 1, e->size, *f) != e->size) { free(d); return NULL; }
        // (the hash of a kept shader stands beside it, read as it is: a damaged one would be built as the good one)
        if (idx_files[e->file].kept && shader_code_hash(d, e->size) != e->hash) {
            static atomic_int told;
            if (atomic_fetch_add(&told, 1) < 3) LOG("[shader] %s: %016" PRIx64 " is damaged, left out\n", idx_files[e->file].path, e->hash);
            free(d);
            return NULL;
        }
    }
    *b = (ShaderBlob){d, e->size, NULL, e->const_offset, e->const_size};
    return d;
}

// ------------------------------------------------------------------ cache tags
#ifndef SHADER_TRANSLATOR_ID
#define SHADER_TRANSLATOR_ID "dev"
#endif
const char *larecomp_version(void);  // runtime/ui/launcher.mm

void shader_cache_tag(char *out, size_t n, const char *gpu) {
    snprintf(out, n, "%s translator %s cache %d | %s", larecomp_version(), SHADER_TRANSLATOR_ID, SHADER_CACHE_VERSION, gpu);
}

bool shader_cache_tag_ok(const char *tag_path, const char *tag) {
    FILE *f = fopen(tag_path, "rb");
    if (!f) return false;
    char have[1024];
    size_t got = fread(have, 1, sizeof have - 1, f);
    fclose(f);
    have[got] = 0;
    return !strcmp(have, tag);
}

bool shader_cache_write(const char *path, const void *data, size_t n) {
    char tmp[1100];
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    mkdir("cache", 0755);
    FILE *f = fopen(tmp, "wb");
    if (!f) return false;
    bool ok = fwrite(data, 1, n, f) == n;
    ok &= fclose(f) == 0;
    if (ok) {
#ifdef _WIN32  // (rename doesn't replace on Windows; the old file stays when the new one can't take its place)
        ok = MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING) != 0;
#else
        ok = rename(tmp, path) == 0;
#endif
    }
    if (!ok) remove(tmp);
    return ok;
}

void shader_cache_tag_write(const char *tag_path, const char *tag) { shader_cache_write(tag_path, tag, strlen(tag)); }

// ------------------------------------------------------------------ the run
static const char shipped_list[] =
#include "shader_variants.inc"
    ;
static const char shipped_list_za[] =  // (Pokémon Z-A: its code comes from SHADER_GAME_CODE_FILE)
#include "shader_variants_za.inc"
    ;

static const char files_list_za[] =
#include "shader_variants_za_files.inc"
    ;

const char *shader_prep_files_list_za(void) { return files_list_za; }
const char *shader_prep_shipped_list(void) { return g_game_is_la ? shipped_list : shipped_list_za; }
const char *shader_prep_shipped_list_za(void) { return shipped_list_za; }

// The game files' shaders as one id (order-independent): another game version has another
static uint64_t idx_game_id(void) {
    uint64_t g = idx_n;
    for (size_t i = 0; i < idx_cap; i++)
        if (idx_tab[i].hash) g += (idx_tab[i].hash ^ (idx_tab[i].hash >> 31)) * 0x9E3779B97F4A7C15ull;
    return g ? g : 1;
}

static bool boot_files;  // (the game's files' pairs are being prepared: shader_prep_boot's notice says so)
static double ms_now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}

// <game files>/exefs/main, next to romfs, from the parent's name: with an installed romfs.bin there is no romfs folder,
// and Linux and macOS open no path through a folder that isn't there ("romfs/..").
static void main_nso_path(char *out, size_t n, const char *romfs) {
    const char *end = romfs + strlen(romfs);
    while (end > romfs && end[-1] != '/' && end[-1] != '\\') end--;
    snprintf(out, n, "%.*sexefs/main", (int)(end - romfs), romfs);
}

// The list out of the game's own files (SHADER_FILES_DONE): a pair of shaders a line, with the numbers of its states
#define FILES_STATES 2048
static const char *files_state[FILES_STATES];
static int files_nstates;
#define FILES_BLOCK 512
typedef struct { const char *pairs; int total, had, from, tries; char tag[1200]; } FilesList;
static bool digit(char c) { return c >= '0' && c <= '9'; }
static int files_line_states(const char *line, bool ahead) {  // (0: not a pair's line) ahead: only those before a ';'
    int n = 0;
    if (strnlen(line, 35) < 35 || line[0] == '#' || line[0] == '=') return 0;
    for (const char *p = line + 33; *p && *p != '\n' && !(ahead && *p == ';'); p++) n += digit(*p) && !digit(p[-1]);
    return n;
}
static int files_line_records(const char *line, bool ahead, ShaderRec *r) {  // r: files_line_states(line, ahead) of them
    int n = 0;
    for (const char *p = line + 33; *p && *p != '\n' && !(ahead && *p == ';'); p++) {
        if (!digit(*p) || digit(p[-1])) continue;
        char rec[2048];
        const int s = atoi(p);
        if (s >= files_nstates) continue;
        snprintf(rec, sizeof rec, "G vs=%.16s fs=%.16s %.*s", line, line + 17, (int)strcspn(files_state[s], "\n"), files_state[s]);
        n += shader_rec_parse(rec, &r[n]);
    }
    return n;
}
#define FILES_NEXT(p) ((p) = strchr((p), '\n') ? strchr((p), '\n') + 1 : (p) + strlen(p))

// ---- way ahead of its first draw (shader_prep.h shader_prep_program): an effect's or a layout's program, as the game
// makes it. Which pairs have states to make then, by their hashes; made_size: the sizes of their shaders' code, so that
// the 14000 programs of the game's start (all materials) cost a look at a bit each and no hash.
typedef struct { uint64_t vs, fs; const char *line; _Atomic bool made; } MadePair;
#define MADE_TAB 32768
static MadePair *made_tab;
static uint8_t made_size[8192];
static _Atomic bool made_ready;
static uint32_t made_slot(uint64_t vs, uint64_t fs) { return (uint32_t)((vs ^ (fs * 0x9E3779B97F4A7C15ull)) >> 40) & (MADE_TAB - 1); }
static uint32_t size_bit(uint32_t vs, uint32_t fs) { return (vs * 0x9E3779B1u ^ fs * 0x85EBCA77u) >> 16; }
static void made_add(const char *line) {
    if (atomic_load(&made_ready) || !files_line_states(line, true)) return;
    const uint64_t vs = strtoull(line, NULL, 16), fs = strtoull(line + 17, NULL, 16);
    const IdxEnt *ev = idx_find(vs), *ef = idx_find(fs);
    if (!ev || !ef) return;
    if (!made_tab) made_tab = calloc(MADE_TAB, sizeof *made_tab);
    uint32_t i = made_slot(vs, fs), n = 0;
    while (made_tab[i].line && n++ < MADE_TAB / 2) i = (i + 1) & (MADE_TAB - 1);
    if (made_tab[i].line) return;
    made_tab[i].vs = vs, made_tab[i].fs = fs, made_tab[i].line = line;
    const uint32_t b = size_bit(ev->size, ef->size);
    made_size[b >> 3] |= (uint8_t)(1u << (b & 7));
}

typedef struct { uint8_t *code[2]; uint32_t size[2], const_offset[2], const_size[2]; } MadeJob;
static void made_job(void *arg) {  // (on a build thread)
    MadeJob *j = arg;
    const uint64_t vs = shader_code_hash(j->code[0], j->size[0]), fs = shader_code_hash(j->code[1], j->size[1]);
    uint32_t i = made_slot(vs, fs);
    while (made_tab[i].line && (made_tab[i].vs != vs || made_tab[i].fs != fs)) i = (i + 1) & (MADE_TAB - 1);
    if (made_tab[i].line && !atomic_exchange(&made_tab[i].made, true)) {
        ShaderRec *r = malloc((size_t)files_line_states(made_tab[i].line, true) * sizeof *r);
        const int n = files_line_records(made_tab[i].line, true, r);
        ShaderBlob b[2];
        for (int s = 0; s < 2; s++) b[s] = (ShaderBlob){j->code[s], j->size[s], NULL, j->const_offset[s], j->const_size[s]};
        if (n) renderer_prepare_made(r, n, &b[0], &b[1]);
        free(r);
    }
    free(j->code[0]), free(j->code[1]), free(j);
}
void shader_prep_program(const struct NvnProgram *p) {
    if (!atomic_load(&made_ready) || p->stage_mask != 3) return;
    const struct NvnShaderStage *st[2] = {&p->stages[0], &p->stages[1]};
    const uint32_t size[2] = {fp_len(st[0]), fp_len(st[1])}, b = size_bit(size[0], size[1]);
    if (size[0] < 4 || size[1] < 4 || !(made_size[b >> 3] >> (b & 7) & 1)) return;
    // (the same program again, at another address or not: a menu makes its own each time it opens)
    uint32_t w[8];
    fp_sample(st[0], size[0], w), fp_sample(st[1], size[1], w + 4);
    uint64_t h = shader_code_hash((const uint8_t *)w, sizeof w) ^ ((uint64_t)size[0] << 32 | size[1]);
    static uint64_t had[4096];
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&lock);
    const bool again = had[h & 4095] == h;
    had[h & 4095] = h;
    pthread_mutex_unlock(&lock);
    if (again) return;
    MadeJob *j = calloc(1, sizeof *j);
    for (int s = 0; s < 2; s++) {  // (its own copy: the game may free the code before the job gets to it)
        j->size[s] = size[s], j->const_offset[s] = st[s]->const_offset, j->const_size[s] = st[s]->const_size;
        memcpy(j->code[s] = calloc(1, (size_t)size[s] + 0x100), (const void *)(uintptr_t)st[s]->code_addr, size[s]);
    }
    renderer_prepare_job(made_job, j);
}

// What is left to do of it: l->total states, from pair l->from on (none: all done by an earlier start), after l->had
static void files_open(FilesList *l) {
    const char *e = getenv("LARECOMP_SHADER_FILES");
    // (the list is from 2.0.2's files, never checked on the older versions: there only the first list, as in v0.1.34,
    // and no longer first start)
    if (g_game_is_la || !game_is_202() || !renderer_prepare_pair || (e && !atoi(e))) return;
    const bool first = !files_nstates;
    int missing = 0, npairs = 0;
    uint64_t list = 0xcbf29ce484222325ull;
    for (const char *p = files_list_za; *p; FILES_NEXT(p)) {
        if (first && *p == '=' && files_nstates < FILES_STATES) files_state[files_nstates++] = p + 2;
        if (!files_line_states(p, false)) continue;
        made_add(p);
        if (!npairs++) l->pairs = p;
        missing += !idx_find(strtoull(p, NULL, 16)) || !idx_find(strtoull(p + 17, NULL, 16));
    }
    for (const char *p = files_list_za; *p; p++) list = (list ^ (uint8_t)*p) * 0x100000001B3ull;
    for (size_t i = 0; i < sizeof g_settings.gpu_compat; i++)  // (F1 > Compatibility: other GPU features, other pipelines)
        list = (list ^ ((const uint8_t *)g_settings.gpu_compat)[i]) * 0x100000001B3ull;
    // (without: the pairs whose code isn't there. Done again once the player's game files gave it)
    char tag[1024], have[1200] = {0};
    renderer_prepare_tag(tag, sizeof tag);
    snprintf(l->tag, sizeof l->tag, "%s | list %016" PRIx64 " without %d\n", tag, list, missing);
    if (missing == npairs) return;  // (their code isn't taken out of the game files yet)
    FILE *f = fopen(SHADER_FILES_DONE, "rb");
    if (f) {
        if (fread(have, 1, sizeof have - 1, f) && !strncmp(have, l->tag, strlen(l->tag))) sscanf(have + strlen(l->tag), "%d %d", &l->from, &l->tries);
        fclose(f);
    }
    if (l->tries >= 3) {  // (a crash, or no memory, each time: not at every start from now on)
        LOG("[shader] from the game's files: three starts ended after pair %d, the next %d are left out\n", l->from, FILES_BLOCK);
        l->from += FILES_BLOCK, l->tries = 0;
    }
    atomic_store(&made_ready, made_tab != NULL);
    int i = 0;
    for (const char *p = l->pairs; p && *p; FILES_NEXT(p)) *(i++ >= l->from ? &l->total : &l->had) += files_line_states(p, false);
}

// from: how many pairs are done; tries: the starts that ended in the middle of the next ones
static void files_done(const FilesList *l, int from, int tries) {
    char s[1300];
    snprintf(s, sizeof s, "%s%d %d\n", l->tag, from, tries);
    shader_cache_write(SHADER_FILES_DONE, s, strlen(s));
}

// Skipped by the player, or the game is being stopped (Quit to Start Screen, Restart: they wait for this thread)
static bool stopped(const volatile int *cancel) {
    extern volatile int g_rt_unwind;  // (runtime/rt.h)
    return g_rt_unwind || (cancel && *cancel);
}

static bool files_wait(int done, int total, void (*progress)(int done, int total), const volatile int *cancel) {
    while (renderer_prepare_pending()) {
        if (stopped(cancel)) return false;
        if (progress) progress(done, total);
        nanosleep(&(struct timespec){0, 2000000}, NULL);
    }
    return true;
}

// true: all of it is done. (Few ahead: each holds its code. Pairs don't finish in their order: they are written down as
// done a block at a time, once all of it is built, so a skip repeats less than one block.)
static bool files_run(const FilesList *l, FILE **files, int before, int total, void (*progress)(int done, int total), const volatile int *cancel) {
    enum { AHEAD = 64 };
    int i = 0, n = 0, done = 0, cap = 0, saved = l->from;
    ShaderRec *r = NULL;
    double t_saved = ms_now(), t0 = t_saved;
    const char *p = l->pairs;
    bool no_mem = false;
    boot_files = true;
    renderer_prepare_no_mem();  // (forgets an earlier one)
    files_done(l, saved, l->tries + 1);
    for (; *p && !stopped(cancel); FILES_NEXT(p)) {
        if (!(n = files_line_states(p, false)) || i++ < l->from) continue;
        if (n > cap) r = rt_grow(r, (size_t)(cap = n) * sizeof *r);
        const int got = files_line_records(p, false, r);
        const IdxEnt *ev = got ? idx_find(r[0].vs) : NULL, *ef = got ? idx_find(r[0].fs) : NULL;
        ShaderBlob bv = {0}, bf = {0};
        uint8_t *dv = ev && ef ? blob_read(ev, &bv, files) : NULL, *df = dv ? blob_read(ef, &bf, files) : NULL;
        if (df) renderer_prepare_pair(r, got, &bv, &bf);
        free(dv);
        free(df);
        done += n;
        while (renderer_prepare_pending() > AHEAD && !stopped(cancel)) {
            if (progress) progress(before + done, total);
            nanosleep(&(struct timespec){0, 2000000}, NULL);
        }
        if (progress && !(i & 7)) progress(before + done, total);
        if (i - saved < FILES_BLOCK && ms_now() - t_saved < 5000) continue;
        if (!files_wait(before + done, total, progress, cancel) || (no_mem = renderer_prepare_no_mem())) break;
        t_saved = ms_now(), files_done(l, saved = i, 1);  // (1: this start is at the next ones now)
    }
    const bool all = !*p && !no_mem && files_wait(before + done, total, progress, cancel) && !(no_mem = renderer_prepare_no_mem());
    if (all) files_done(l, saved = i, 0);
    else if (!no_mem) files_done(l, saved, 0);
    free(r);
    boot_files = false;
    int pipes, failed;
    renderer_prepare_pairs_built(&pipes, &failed);
    LOG("[shader] from the game's files: pairs %d to %d%s, %d pipelines built (%d programs failed) in %.0f ms\n", l->from, saved,
        all ? "" : no_mem ? " (no memory left: the rest at the next start)" : " (cut short: the rest at the next start)", pipes, failed, ms_now() - t0);
    return all;
}

// What is left for the next boot in this process after one that was cut short: the two lists, or only the game's files
static bool lists_ready;  // (or skipped by the player)
static bool prep_cut;
static bool prep_run_locked(const char *romfs, void (*progress)(int done, int total), const volatile int *cancel);
bool shader_prep_run(const char *romfs, void (*progress)(int done, int total), const volatile int *cancel) {
    static pthread_mutex_t one = PTHREAD_MUTEX_INITIALIZER;  // (one run at a time: the index, the translator)
    pthread_mutex_lock(&one);
    bool ok = prep_run_locked(romfs, progress, cancel);
    pthread_mutex_unlock(&one);
    return ok;
}

// How many of the lines read are built. (A line is one to three jobs, and its pipelines are queued only once its program
// is built: lines less what is queued stood at 0 % for half of the time.)
static int lists_built(int lines) {
    return renderer_prepare_part ? (int)((float)lines * renderer_prepare_part()) : lines - renderer_prepare_pending();
}
static bool prep_run_locked(const char *romfs, void (*progress)(int done, int total), const volatile int *cancel) {
    double t0 = ms_now();
    char *list = NULL;
    if (getenv("LARECOMP_SHADER_LIST")) {
        FILE *f = fopen(getenv("LARECOMP_SHADER_LIST"), "rb");
        if (f) {
            fseek(f, 0, SEEK_END);
            long n = ftell(f);
            fseek(f, 0, SEEK_SET);
            list = calloc(1, (size_t)(n > 0 ? n : 0) + 1);
            if (n > 0 && fread(list, 1, (size_t)n, f) != (size_t)n) list[0] = 0;
            fclose(f);
        }
    } else list = strdup(shader_prep_shipped_list());
    if (!list || !*list) { free(list); LOG("[shader] preparation: no variant list\n"); return false; }
    if (!renderer_prepare_begin()) { free(list); LOG("[shader] preparation: no GPU device yet\n"); return false; }
    if (renderer_prepare_all_cores) renderer_prepare_all_cores(true);
    uint64_t seen_game;
    char *seen = shader_seen_read(&seen_game);  // (the player's own list: after the shipped one)
    int total = 0;
    for (char *p = list; *p; p++) total += *p == '\n';
    for (char *p = seen; p && *p; p++) total += *p == '\n';
    if (progress) progress(0, total + 1);
    if (!idx_n) {
        idx_dir(romfs, 0);
        char main_nso[1100];
        main_nso_path(main_nso, sizeof main_nso, romfs);
        idx_nso(main_nso);
        idx_store(SHADER_CODE_FILE);
        idx_store(SHADER_GAME_CODE_FILE);
    }
    double t_idx = ms_now() - t0;
    FilesList more = {0};
    if (!getenv("LARECOMP_SHADER_LIST")) files_open(&more);
    const int had = more.total ? more.had : 0;  // (done by an earlier start: the percentage goes on from there)
    total += more.total + had;
    if (idx_n) {  // (the player's list of other game files - none yet, or an update: only what this game has)
        uint64_t game = idx_game_id();
        char *keep = NULL;
        if (seen && seen_game != game) {
            size_t n = 0;
            keep = calloc(1, strlen(seen) + 1);
            for (char *line = seen, *next; *line; line = next) {
                next = strchr(line, '\n');
                size_t l = next ? (size_t)(next - line) : strlen(line);
                next = next ? next + 1 : line + l;
                char one[2048];
                ShaderRec r;
                if (l >= sizeof one) continue;
                memcpy(one, line, l), one[l] = 0;
                if (!shader_rec_parse(one, &r) || !idx_find(r.vs) || (r.fs && !idx_find(r.fs))) continue;
                memcpy(keep + n, line, l), n += l, keep[n++] = '\n';
            }
            free(seen);
            seen = strdup(keep);
        }
        shader_seen_prep_done(game, keep);
        free(keep);
    }
    FILE **files = calloc((size_t)idx_nfiles + 1, sizeof *files);
    int done = 0, prepared = 0, missing = 0, failed = 0, prepared_seen = 0;
    double t_read = 0, t_make = 0, t_said = ms_now();  // (this runs inside the game's device setup: where a slow one went, #111 #112)
    for (int own = 0; own < 2; own++)  // the shipped list, then the player's own
    for (char *line = lists_ready ? NULL : own ? seen : list, *next; line && *line && !stopped(cancel); line = next) {
        next = strchr(line, '\n');
        if (next) *next++ = 0;
        else next = line + strlen(line);
        ShaderRec r;
        if (!shader_rec_parse(line, &r)) continue;
        if (own && !getenv("LARECOMP_SHADER_LIST") && shader_seen_shipped(line)) continue;  // (prepared already)
        const IdxEnt *ev = idx_find(r.vs), *ef = r.fs ? idx_find(r.fs) : NULL;
        ShaderBlob bv = {0}, bf = {0};
        double t_a = ms_now();
        uint8_t *dv = ev ? blob_read(ev, &bv, files) : NULL, *df = ef ? blob_read(ef, &bf, files) : NULL;
        double t_b = ms_now();
        if (!dv || (r.fs && !df)) missing++;
        else if (renderer_prepare(&r, &bv, &bf)) *(own ? &prepared_seen : &prepared) += 1;
        else failed++;
        double t_c = ms_now();
        t_read += t_b - t_a, t_make += t_c - t_b;
        if (t_c - t_said > 5000) {
            t_said = t_c;
            LOG("[shader] preparing: %d of %d lines, %d building, %.0f ms reading, %.0f ms translating\n", prepared + prepared_seen + missing + failed,
                total, renderer_prepare_pending(), t_read, t_make);
        }
        free(dv);
        free(df);
        if (progress && (++done & 7) == 0) progress(had + lists_built(done), total + 1);
    }
    double t_builds = ms_now();
    while (!stopped(cancel) && renderer_prepare_pending()) {  // (the last builds)
        if (progress) progress(had + lists_built(done), total + 1);
        struct timespec ts = {0, 5000000};
        nanosleep(&ts, NULL);
    }
    prep_cut = stopped(cancel);
    if (!prep_cut) {
        if (!lists_ready) renderer_prepare_end();
        lists_ready = true;
        prep_cut = more.total && !files_run(&more, files, total - more.total, total + 1, progress, cancel);
    }
    if (prep_cut && renderer_prepare_drop) renderer_prepare_drop(!lists_ready);  // (Metal: what is left builds beside the game)
    extern volatile int g_rt_unwind;
    if (!g_rt_unwind) lists_ready = true;  // (skipped: a game draws now, with what the tables get from here on. Never let go again)
    if (renderer_prepare_all_cores) renderer_prepare_all_cores(false);
    if (progress && !prep_cut) progress(total + 1, total + 1);
    for (int i = 0; i < idx_nfiles; i++) if (files[i]) fclose(files[i]);
    free(files);
    free(list);
    free(seen);
    LOG("[shader] prepared %d + %d seen before, not found %d%s%s (%d failed; index %zu shaders in %.0f ms, total %.0f ms: reading %.0f, translating %.0f, waiting for builds %.0f)\n",
        prepared, prepared_seen, missing, prep_cut ? ", " : "", prep_cut ? "cut short" : "", failed, idx_n, t_idx, ms_now() - t0,
        t_read, t_make, ms_now() - t_builds);
    return true;
}

// (at the game's GPU device setup) Pokémon Z-A: always - the start screen can't prepare its shaders (vulkan/exec.c
// renderer_prepare_begin), and here, during its logos, the ones its earlier runs kept (shader_seen_code) take well
// under a second with warm caches. LARECOMP_SHADER_PREP=0: not; =1: Link's Awakening too (tests).
// The preparation's progress on screen (a black frame with a notice line: vulkan/device.c backend_notice_frame), once
// it has taken over 1.5 s - with warm caches it is done in well under a second and nothing shows. After a driver or
// ZA Recomp update it can take minutes on a slow driver (#291: 338 s on an Intel HD 520) with the window black, and
// players closed it as a hang (#291 #297). Ten frames a second at most.
// The first start takes minutes (SHADER_FILES_DONE): + held for a second, at any moment, leaves the rest to the next one.
static bool boot_shown;
static volatile int boot_skip;
static double boot_t0;
static _Atomic bool boot_running;
static void boot_progress(int done, int total) {
    extern void backend_notice_frame(void) __attribute__((weak));  // (Vulkan only: Metal shows nothing)
    extern void menu_notice(const char *text, int seconds);
    extern bool input_plus_held(void);  // (runtime/hle/input.c)
    extern const char *input_plus_name(void);
    extern void rq_hang_watch_again(void);  // (rqueue.c)
    static double last, held;
    static int was;
    double now = ms_now();
    if (!boot_t0) boot_t0 = held = now;
    if (done != was) was = done, rq_hang_watch_again();  // (it goes on: "no frame presented" isn't a hang)
    if (!boot_shown || !input_plus_held()) held = now;  // (once the notice says so)
    else if (now - held > 1000) boot_skip = 1;
    static double after = -1;  // (LARECOMP_PREP_NOTICE_MS: from how long; 0 at once, tests)
    if (after < 0) after = getenv("LARECOMP_PREP_NOTICE_MS") ? atof(getenv("LARECOMP_PREP_NOTICE_MS")) : 1500;
    if (!backend_notice_frame || now - boot_t0 < after || now - last < 100) return;
    last = now, boot_shown = true;
    char s[320];
    int pct = total > 0 ? (int)(100.0 * (done < 0 ? 0 : done) / total) : 0;
    if (pct > 100) pct = 100;
    if (boot_files)
        snprintf(s, sizeof s, UI_TR("Preparing the game's shaders: %d%% (only once). Hold %s to play now",
                                    "Preparando os shaders do jogo: %d%% (só uma vez). Segure %s para jogar agora"), pct, input_plus_name());
    else
        snprintf(s, sizeof s, UI_TR("Preparing the game's shaders: %d%%. Hold %s to play now",
                                    "Preparando os shaders do jogo: %d%%. Segure %s para jogar agora"), pct, input_plus_name());
    menu_notice(s, 2);
    backend_notice_frame();
}

// The window was closed: the preparation ends as with + (its marker says it wasn't a crash). Two seconds at most.
void shader_prep_boot_stop(void) {
    boot_skip = 1;
    for (int i = 0; i < 200 && atomic_load(&boot_running); i++) nanosleep(&(struct timespec){0, 10000000}, NULL);
}

void shader_prep_boot(const char *romfs) {
    extern int g_game_is_la;  // (runtime/rt.h)
    // (Pokémon Z-A only; F1 > Compatibility)
    const bool prep = gpu_feature_on(GPU_SHADER_PREP, "LARECOMP_SHADER_PREP");
    if (!g_game_is_la) gpu_compat_note(GPU_SHADER_PREP, prep);
    if (g_game_is_la || !prep) {
        const char *e = getenv("LARECOMP_SHADER_PREP");
        if (!(e && atoi(e))) return;  // (=1 still forces it, Link's Awakening included)
    }
    static bool once;
    if (once && !prep_cut) return;  // (a reboot: all is there. Not after one that cut it short)
    once = true;
    boot_skip = 0, boot_t0 = 0, boot_shown = false;
    while (renderer_prepare_pending()) nanosleep(&(struct timespec){0, 2000000}, NULL);  // (shader_prep_program's of the game before)
    atomic_store(&boot_running, true);
    shader_prep_run(romfs, boot_progress, &boot_skip);
    atomic_store(&boot_running, false);
    if (boot_shown && !prep_cut) {
        extern void menu_notice(const char *text, int seconds);
        menu_notice(UI_TR("Shaders ready.", "Shaders prontos."), 2);
    }
}
