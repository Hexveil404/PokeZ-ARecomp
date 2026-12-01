// Small services: parental control, add-on content, and other mostly-stubbed interfaces.
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../hle.h"
#include "../ipc.h"
#include "../platform.h"
#include "../settings.h"

static void ok_logger(Service *s, IpcReq *req, IpcResp *resp) {
    LOG("[svc] %s cmd %u (ok)\n", s->name, req->cmd);
    resp_size(resp, 0x10);
}

static uint32_t new_event_handle(void) {
    uint32_t w, r;
    kernel_create_event_pair(&w, &r);
    return r;
}

// ------------------------------------------------------------------ pctl
static void pctl_service(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    switch (req->cmd) {
    case 1031: case 1035: case 1018: OUT(uint8_t, 0) = 0; resp_size(resp, 1); break;  // restrictions off
    case 1032: OUT(uint32_t, 0) = 0; resp_size(resp, 4); break;
    default: LOG("[pctl] IParentalControlService cmd %u (ok)\n", req->cmd); resp_size(resp, 0x10);
    }
}

static void pctl_root(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    if (req->cmd == 0 || req->cmd == 1)
        ipc_return_object(resp, service_new("IParentalControlService", pctl_service, NULL));
}
SERVICE("pctl", pctl) { pctl_root(s, req, resp); }
SERVICE("pctl:s", pctl_s) { pctl_root(s, req, resp); }
SERVICE("pctl:a", pctl_a) { pctl_root(s, req, resp); }
SERVICE("pctl:r", pctl_r) { pctl_root(s, req, resp); }

// ------------------------------------------------------------------ nifm:u
// A console with no connection. The game asks for it before anything online (Link Play > Mystery Gift > Get via Internet,
// #107): nn::nifm::Initialize keeps a request from the start, and the logging stub returned no IGeneralService, so
// RequestClient's constructor called through a null pointer. The request never goes on hold (state 2: the only one
// SubmitAndWait waits in) and is never available (3): the game goes back to its list, with no message (a console shows
// the connection applet's error there).
#define NIFM_NO_NETWORK MAKE_RESULT(110, 1111)

// Mystery Gift (g_settings.mystery_gift, LARECOMP_MYSTERY_GIFT=1): a connection, so Link Play > Mystery Gift goes on to
// its downloads, which bcat.c serves from mystery_gift/. Nothing else reaches the PC's network from this: the game's
// sockets stay the console's stubs (net.c / hle/net_socket.c), so anything that really needs a server fails as it would
// on a console whose connection dropped.
// Only on a build of the game whose login step is found (hle/mystery_gift.c mg_login_find): on another one the game
// would go on to log in to its servers and crash there (#316), so it sees no connection, as with the setting off.
bool nifm_online(void) {  // (acc.c: the account steps of going online)
    extern bool mystery_gift_supported(void);
    static int env = -1;
    if (env < 0) env = getenv("LARECOMP_MYSTERY_GIFT") && atoi(getenv("LARECOMP_MYSTERY_GIFT")) ? 1 : 0;
    if (!env && !g_settings.mystery_gift) return false;
    if (mystery_gift_supported()) return true;
    return false;  // (mg_login_find has said why in the log)
}

static void nifm_request(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    switch (req->cmd) {
    case 0:  // GetRequestState: 3 accepted (a connection) / 1 free
        OUT(uint32_t, 0) = nifm_online() ? 3 : 1;
        {   // (polled: logged when it changes)
            static int last = -1;
            extern volatile int g_mg_trace;
            extern void mystery_gift_hooks_install(void);
            extern volatile int g_fnprof, g_mg_fn;
            if (nifm_online()) {
                mystery_gift_hooks_install();
                // LARECOMP_MG_TRACE=1: the Mystery Gift diagnostics (dispatch.c mg_trace, fnprof.c mg_fn): every call
                // in its code to logs/mystery_gift_*.log. Slow (indirect calls uncached, every function entry seen).
                if (getenv("LARECOMP_MG_TRACE") && atoi(getenv("LARECOMP_MG_TRACE"))) g_mg_trace = 1, g_mg_fn = 1, g_fnprof = 1;
            }
            if (last != nifm_online()) LOG("[nifm] request state -> %s\n", nifm_online() ? "accepted (Mystery Gift)" : "no network");
            last = nifm_online();
        }
        resp_size(resp, 4);
        break;
    case 1:  // GetResult
        if (nifm_online()) break;
        resp->result = NIFM_NO_NETWORK;
        break;
    case 21:  // GetAppletInfo: failing, HandleNetworkRequestResult opens no connection applet (we have none) and doesn't retry
        resp->result = NIFM_NO_NETWORK;
        break;
    case 2:  // GetSystemEventReadableHandles: never signalled, nothing waits on them
        resp->copy_handles[resp->ncopy++] = new_event_handle();
        resp->copy_handles[resp->ncopy++] = new_event_handle();
        break;
    default:  // (Cancel, Submit and the requirement setters)
        LOG("[nifm] IRequest cmd %u (ok)\n", req->cmd);
    }
}

static void nifm_general(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    switch (req->cmd) {
    case 1: {  // GetClientId: not 0, which reads as invalid
        IpcBuf *b = out_buf(req, 0);
        if (b && b->size >= 4) *(uint32_t *)(uintptr_t)b->addr = 1;
        OUT(uint32_t, 0) = 1;
        resp_size(resp, 4);
        break;
    }
    case 4:  // CreateRequest
        ipc_return_object(resp, service_new("nifm:IRequest", nifm_request, NULL));
        break;
    case 5: case 12: case 15: case 18:  // GetCurrentNetworkProfile, GetCurrentIpAddress, GetCurrentIpConfigInfo, GetInternetConnectionStatus
        if (!nifm_online()) { resp->result = NIFM_NO_NETWORK; break; }
        if (req->cmd == 12) OUT(uint32_t, 0) = 0x0100007F;  // 127.0.0.1
        if (req->cmd == 18) { OUT(uint8_t, 0) = 2; OUT(uint8_t, 1) = 3; OUT(uint8_t, 2) = 4; }  // ethernet, full, connected
        resp_size(resp, 0x10);  // (the profile, a buffer: left zeroed)
        break;
    case 21:  // IsAnyInternetRequestAccepted
        OUT(uint8_t, 0) = nifm_online();
        resp_size(resp, 4);
        break;
    default:
        LOG("[nifm] IGeneralService cmd %u (ok)\n", req->cmd);
        resp_size(resp, 0x10);  // (IsAnyInternetRequestAccepted and the like: false)
    }
}

SERVICE("nifm:u", nifm_u) {
    (void)s;
    if (req->cmd == 4 || req->cmd == 5) {  // CreateGeneralServiceOld, CreateGeneralService
        ipc_return_object(resp, service_new("nifm:IGeneralService", nifm_general, NULL));
        return;
    }
    LOG("[nifm] IStaticService cmd %u (ok)\n", req->cmd);
}

// ------------------------------------------------------------------ csrng
// GenerateRandomBytes (cmd 0) into the output buffer. Z-A asks it for the seeds of its rolls, hundreds of times a
// session; the logging stub left the buffer as it was, so every roll came out the same - each ball caught (#61).
SERVICE("csrng", csrng) {
    (void)s;
    IpcBuf *b = req->cmd == 0 ? out_buf(req, 0) : NULL;
    if (!b) { LOG("[csrng] cmd %u (ok)\n", req->cmd); return; }
    uint8_t *p = (uint8_t *)(uintptr_t)b->addr;
    for (uint64_t i = 0; i < b->size; i += 4) {
        uint32_t r = arc4random();
        memcpy(p + i, &r, b->size - i < 4 ? b->size - i : 4);
    }
}

// ------------------------------------------------------------------ aoc:u
// Add-on content (DLC): the game root's aoc/<title id, 16 hex digits>.bin files, each the DLC's RomFS image (fs.c
// OpenDataStorageByDataId serves them). Their title ids share the base (application id + 0x1000); the game sees
// their indices (title id - base). Sorted so the indices do not depend on the host directory order (the Switch 2
// Edition add-on ...5001 is index 1, the Mega Dimension DLC ...5002 index 2). None: no DLC.
static int cmp_u64(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}

static int aoc_ids(uint64_t *ids, int max) {
    char dir[1100];
    snprintf(dir, sizeof dir, "%s", g_romfs_dir ? g_romfs_dir : "extracted/romfs");
    char *slash = strrchr(dir, '/');
    snprintf(slash ? slash + 1 : dir, sizeof dir - (slash ? (size_t)(slash + 1 - dir) : 0), "aoc");
    DIR *d = opendir(dir);
    int n = 0;
    for (struct dirent *e; d && (e = readdir(d)) && n < max;) {
        unsigned long long id;
        char ext[8] = "";
        if (strlen(e->d_name) == 20 && sscanf(e->d_name, "%16llx.%3s", &id, ext) == 2 && !strcmp(ext, "bin")) ids[n++] = id;
    }
    if (d) closedir(d);
    if (n > 1) qsort(ids, (size_t)n, sizeof ids[0], cmp_u64);
    return n;
}

// #341 ("Downloadable content purchased" on the title screen instead of "ready", the Mega Dimension mission never
// starting): what the game was given. Each aoc/ file: size, FNV-1a 64, whether it is the known Mega Dimension DLC data
// (the official package's RomFS: one empty keyfile.dat, 604 bytes) and the files its RomFS lists; files in aoc/ left out
// (a name that isn't <16 hex digits>.bin); aoc/<id>.src (zaimport: the package it came from).
#define AOC_MEGA_DIMENSION_FNV 0xcc1b6f8f17bba8d6ull
static void aoc_dir(char *dir, size_t n) {
    snprintf(dir, n, "%s", g_romfs_dir ? g_romfs_dir : "extracted/romfs");
    char *slash = strrchr(dir, '/');
    snprintf(slash ? slash + 1 : dir, n - (slash ? (size_t)(slash + 1 - dir) : 0), "aoc");
}
static void aoc_report_file(const char *dir, uint64_t id) {
    char path[1200];
    snprintf(path, sizeof path, "%s/%016llx.bin", dir, (unsigned long long)id);
    FILE *f = fopen(path, "rb");
    if (!f) { LOG("[aoc] %016llx: can't open %s\n", (unsigned long long)id, path); return; }
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *d = size > 0 && size <= (64 << 20) ? malloc((size_t)size) : NULL;
    if (d && fread(d, 1, (size_t)size, f) != (size_t)size) { free(d); d = NULL; }
    fclose(f);
    uint64_t h = 0xCBF29CE484222645ull;
    for (long i = 0; d && i < size; i++) h = (h ^ d[i]) * 0x100000001B3ull;
    LOG("[aoc] %016llx: %ld bytes, FNV-1a %016llx%s\n", (unsigned long long)id, size, (unsigned long long)h,
        id == 0x0100F43008C45002ull ? (h == AOC_MEGA_DIMENSION_FNV ? " = the official Mega Dimension DLC data"
                                                                    : " - NOT the official Mega Dimension DLC data (#341)")
                                    : "");
    // RomFS: header u64 size, then (offset, size) of dir hash, dir meta, file hash, file meta, then the data offset;
    // file meta entries: u32 parent, u32 sibling, u64 data offset, u64 size, u32 hash sibling, u32 name length, name
    if (d && size >= 0x50) {
        uint64_t fm, fms, data;
        memcpy(&fm, d + 0x38, 8), memcpy(&fms, d + 0x40, 8), memcpy(&data, d + 0x48, 8);
        int nf = 0;
        for (uint64_t o = fm; o + 0x20 <= fm + fms && o + 0x20 <= (uint64_t)size && nf < 16; nf++) {
            uint64_t fo, fsz;
            uint32_t nl;
            memcpy(&fo, d + o + 8, 8), memcpy(&fsz, d + o + 0x10, 8), memcpy(&nl, d + o + 0x1C, 4);
            if (nl > 255 || o + 0x20 + nl > (uint64_t)size) break;
            LOG("[aoc]   RomFS file %.*s: %llu bytes at %#llx\n", (int)nl, (const char *)d + o + 0x20,
                (unsigned long long)fsz, (unsigned long long)(data + fo));
            o += (0x20 + nl + 3) & ~3ull;
        }
        if (!nf) LOG("[aoc]   RomFS lists no files (not a RomFS image?)\n");
    }
    free(d);
    snprintf(path, sizeof path, "%s/%016llx.src", dir, (unsigned long long)id);
    if ((f = fopen(path, "rb"))) {
        char src[512];
        size_t k = fread(src, 1, sizeof src - 1, f);
        fclose(f);
        src[k] = 0;
        while (k && (src[k - 1] == '\n' || src[k - 1] == '\r')) src[--k] = 0;
        LOG("[aoc]   imported from %s\n", src);
    } else
        LOG("[aoc]   (no %016llx.src: imported before v0.1.29 or copied by hand)\n", (unsigned long long)id);
}
static void aoc_report(void) {
    char dir[1100];
    aoc_dir(dir, sizeof dir);
    LOG("[aoc] add-on folder %s\n", dir);
    DIR *d = opendir(dir);
    uint64_t ids[64];
    int n = 0;
    for (struct dirent *e; d && (e = readdir(d));) {
        if (e->d_name[0] == '.') continue;
        unsigned long long id;
        char ext[8] = "";
        size_t len = strlen(e->d_name);
        if (len == 20 && sscanf(e->d_name, "%16llx.%3s", &id, ext) == 2 && !strcmp(ext, "bin")) {
            if (n < 64) ids[n++] = id;
        } else if (!(len == 20 && !strcmp(e->d_name + 16, ".src")))
            LOG("[aoc] left out (not <title id>.bin): %s\n", e->d_name);
    }
    if (d) closedir(d);
    if (n > 1) qsort(ids, (size_t)n, sizeof ids[0], cmp_u64);
    for (int i = 0; i < n; i++) aoc_report_file(dir, ids[i]);
}
// the guest's call chain at an IPC request: lr, then the return addresses of the frame records ([fp + 8])
const char *aoc_guest_chain(void) {
    static __thread char out[160];
    Cpu *c = kernel_current_cpu();
    if (!c) return "?";
    int k = snprintf(out, sizeof out, "lr %llx", (unsigned long long)c->x[30]);
    uint64_t fp = c->x[29];
    for (int i = 0; i < 5 && fp >= GUEST_LO && fp < GUEST_HI && !(fp & 7) && k < (int)sizeof out - 20; i++, fp = LD64(fp))
        k += snprintf(out + k, sizeof out - k, " < %llx", (unsigned long long)LD64(fp + 8));
    return out;
}

SERVICE("aoc:u", aoc_u) {
    (void)s;
    uint64_t ids[64];
    int n = aoc_ids(ids, 64);
    uint64_t base = n ? ids[0] & ~0xFFFull : 0x01006BB00C6F1000ull;
    // Pokémon Z-A 1.0.0 (main 7222e13ecf6adb32) with the Mega Dimension DLC's file: the DLC needs the 2.0.0 update (the
    // console makes you install it), and 1.0.0 offered it stopped the game at its own check, 2002-6065, when a DLC
    // Pokémon spawned (#304: Honedge). Not offered to 1.0.0; its file stays where it is for an update.
    extern uint8_t g_main_build_id[8];
    static const uint8_t za100[8] = {0x72, 0x22, 0xe1, 0x3e, 0xcf, 0x6a, 0xdb, 0x32};
    bool hidden = n && !memcmp(g_main_build_id, za100, 8);
    static int logged;
    if (!logged++) {
        LOG("[aoc] %d add-on content(s) installed", n);
        for (int i = 0; i < n; i++) LOG(" %016llx", (unsigned long long)ids[i]);
        LOG(hidden ? " - not offered: game 1.0.0, the DLC needs the 2.0.0 or 2.0.2 update (#304)\n" : "\n");
        aoc_report();
    }
    if (hidden) n = 0;
    static int ncalls;  // (#341: each request the game makes, with where in the game it came from)
    if (ncalls++ < 64) {
        char args[64] = "";
        if (req->cmd == 3) snprintf(args, sizeof args, " offset %u count %u", IN(uint32_t, 0), IN(uint32_t, 4));
        LOG("[aoc] request %u%s (%s)\n", req->cmd, args, aoc_guest_chain());
    }
    switch (req->cmd) {
    case 2:  // CountAddOnContent
        OUT(uint32_t, 0) = (uint32_t)n;
        resp_size(resp, 4);
        if (ncalls <= 64) LOG("[aoc]   -> %d\n", n);
        break;
    case 3: {  // ListAddOnContent(offset, count) -> their indices
        uint32_t off = IN(uint32_t, 0), cnt = IN(uint32_t, 4), k = 0;
        IpcBuf *b = out_buf(req, 0);
        for (int i = (int)off; i < n && k < cnt && b && (k + 1) * 4 <= b->size; i++, k++)
            ((uint32_t *)(uintptr_t)b->addr)[k] = (uint32_t)(ids[i] - base);
        OUT(uint32_t, 0) = k;
        if (ncalls <= 64) {
            LOG("[aoc]   -> %u index(es):", k);
            for (uint32_t i = 0; i < k; i++) LOG(" %u", ((uint32_t *)(uintptr_t)b->addr)[i]);
            LOG("\n");
        }
        resp_size(resp, 4);
        break;
    }
    case 5: OUT(uint64_t, 0) = base; resp_size(resp, 8); break;  // GetAddOnContentBaseId
    case 7: break;  // PrepareAddOnContent
    case 50: break;  // CheckAddOnContentMountStatus
    case 8: case 10: resp->copy_handles[resp->ncopy++] = new_event_handle(); break;  // GetAddOnContentListChangedEvent(WithProcessId)
    default: ok_logger(s, req, resp);
    }
}

// ------------------------------------------------------------------ Mystery Gift: what going online asks next
// (only with Mystery Gift on: nifm_online). nsd:a GetEnvironmentIdentifier -> "lp1" (the retail servers' name); ntc's
// network clock check: done at once, success (the PC's clock is the console's clock here). ssl:s CreateContext fails:
// nothing here speaks TLS, so the game gets a clean "couldn't connect" from its own code instead of a missing object.
SERVICE("nsd:a", nsd_a) {
    (void)s;
    IpcBuf *b = out_buf(req, 0);
    if (req->cmd == 11 && b && b->size) {  // GetEnvironmentIdentifier
        memset((void *)(uintptr_t)b->addr, 0, (size_t)b->size);
        memcpy((void *)(uintptr_t)b->addr, "lp1", b->size < 3 ? (size_t)b->size : 3);
        return;
    }
    LOG("[nsd] cmd %u (ok)\n", req->cmd);
    resp_size(resp, 0x10);
}
SERVICE("nsd:u", nsd_u) { nsd_a(s, req, resp); }

static void ntc_ensure(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    switch (req->cmd) {
    case 0: break;  // StartTask
    case 1: {       // GetFinishNotificationEvent: signalled
        uint32_t w, r;
        KEvent *e = kernel_create_event_pair(&w, &r);
        pthread_mutex_lock(&g_klock);
        kernel_signal(e);
        pthread_mutex_unlock(&g_klock);
        resp->copy_handles[resp->ncopy++] = r;
        break;
    }
    case 2: break;  // GetResult: success
    case 3: break;  // Cancel
    case 4: OUT(uint8_t, 0) = 0; resp_size(resp, 1); break;  // IsProcessing
    default: LOG("[ntc] IEnsureNetworkClockAvailabilityService cmd %u (ok)\n", req->cmd); resp_size(resp, 0x10);
    }
}
SERVICE("ntc", ntc) {
    (void)s;
    if (req->cmd == 0) {  // OpenEnsureNetworkClockAvailabilityService
        LOG("[ntc] network clock: available\n");
        ipc_return_object(resp, service_new("ntc:IEnsureNetworkClockAvailabilityService", ntc_ensure, NULL));
        return;
    }
    LOG("[ntc] cmd %u (ok)\n", req->cmd);
    resp_size(resp, 0x10);
}

#define SSL_NO_TLS MAKE_RESULT(123, 4)
SERVICE("ssl:s", ssl_s) {
    (void)s;
    if (req->cmd == 0) {  // CreateContext
        LOG("[ssl] CreateContext: refused (no TLS here)\n");
        resp->result = SSL_NO_TLS;
        return;
    }
    LOG("[ssl] cmd %u (ok)\n", req->cmd);
    resp_size(resp, 0x10);
}
SERVICE("ssl", ssl_u) { ssl_s(s, req, resp); }

// sfdnsres: with Mystery Gift on, names don't resolve (nothing here reaches the internet): the lookups fail with an
// error code instead of the logging stub's zeroed "success" (the game read a result that wasn't there).
SERVICE("sfdnsres", sfdnsres) {
    (void)s;
    switch (req->cmd) {
    case 2: case 3: case 6: case 8: case 10: case 12: case 14:  // GetHostByName / GetHostByAddr / GetAddrInfo (+ WithOptions)
        LOG("[dns] lookup (cmd %u): no network, fails\n", req->cmd);
        OUT(int32_t, 0) = 8;   // EAI_NONAME / HOST_NOT_FOUND
        OUT(uint32_t, 4) = 0;  // errno
        OUT(uint32_t, 8) = 0;  // nothing written
        resp_size(resp, 0x10);
        break;
    default:
        LOG("[dns] cmd %u (ok)\n", req->cmd);
        resp_size(resp, 0x10);
    }
}

// prepo (play reports): logged, not sent. A report is an event name (an x buffer) and a MessagePack map of values
// (an a buffer): printed as text with the bytes that aren't, so Mystery Gift's reports (its result codes) are readable.
static void prepo_log(IpcReq *req) {
    char line[1024];
    size_t n = 0;
    for (int k = 0; k < req->nx + req->na && n < sizeof line - 8; k++) {
        IpcBuf *b = k < req->nx ? &req->x[k] : &req->a[k - req->nx];
        const uint8_t *p = (const uint8_t *)(uintptr_t)b->addr;
        n += (size_t)snprintf(line + n, sizeof line - n, "%s[", k ? " " : "");
        for (uint64_t i = 0; i < b->size && i < 400 && n < sizeof line - 8; i++)
            n += (size_t)(p[i] >= 0x20 && p[i] < 0x7f ? snprintf(line + n, sizeof line - n, "%c", p[i])
                                                       : snprintf(line + n, sizeof line - n, "\\x%02x", p[i]));
        n += (size_t)snprintf(line + n, sizeof line - n, "]");
    }
    LOG("[prepo] report (cmd %u): %s\n", req->cmd, line);
    extern void mg_trace_mark(const char *what);
    mg_trace_mark(line);
}
SERVICE("prepo:u", prepo_u) { (void)s; prepo_log(req); resp_size(resp, 0x10); }
SERVICE("prepo:a", prepo_a) { (void)s; prepo_log(req); resp_size(resp, 0x10); }
