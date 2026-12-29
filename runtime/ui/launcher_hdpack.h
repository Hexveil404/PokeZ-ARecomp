// Included by launcher.mm: Settings / F1 > Video > the HD texture pack, made on this PC from the player's own game files
// by zaprompts --hdpack (tools/za/hd_pack.py) into textures/hd/made, with two programs that are not part of ZA Recomp:
// texconv (Microsoft) and realesrgan-ncnn-vulkan (with its models), and for the city a model by Philip Hofmann. Nothing
// is downloaded or made before the player said yes to a question that names them, the size and the time. There is no
// texconv for Linux: its part is done there by our own hd_encode (tools/za/hd_encode.cpp), which comes with zaprompts.
//
// Only from the start screen: the pack maker and the game both want the whole graphics card. Play stops it, and it goes
// on from there the next time (each texture is a file that is whole or not there). In game the rows say so, greyed out.
// Windows and Linux (x86-64, as the upscaler's own build). Not under Wine, which has neither curl nor tar, and not on
// macOS, where nobody has tried it: its upscaler is another download, whose SHA-256 isn't below.
//
// Every file the pack maker will run or read is checked against the SHA-256 below, before each run and not only after
// the download. The zip's own is not known (its page gives none), so what comes out of it is checked instead.
//
// Two qualities (hd_pack.py --quality): "great" enlarges the city with the slow model, "good" with the fast one, and encodes
// all of the pack faster, in a third of the time. The pack remembers which one it was begun with (.recipe), and for each
// file whether "great" would make it better (.models). The other one chosen: what is there from "good" is made again as
// "great"; what is there from "great" stays, it is better.
//
// cache/hdtools: what was downloaded. cache/hdpack.want: the choices ("all good"); .src: the game files it was made from
// (their size and time: others need textures the pack hasn't); .log, .progress: this run's.
// textures/hd/made/.recipe: our mark - without it the folder is somebody else's pack, and neither made into nor removed.
// .made: there once a run finished, "<data size> <revision> <made> <failed> <ui|all|part> <languages> <made with another
// model than wanted> <great|good>" (these are read in hdpack_files.h). cache/hdpack.lock, textures/hd/made.lock: HdpLock.
#include "../cache_sha256.h"
#include "hdpack_files.h"
#if defined(_WIN32) || (defined(__linux__) && defined(__x86_64__))
#define HDP_HERE 1  // (it can be made on this system)
#else
#define HDP_HERE 0
#endif
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <share.h>
#elif HDP_HERE
#include <fcntl.h>
#include <sys/file.h>
#endif
namespace fs = std::filesystem;  // (launcher.mm has it on Windows alone)

#define HDP_DIR "textures/hd/made"
#define HDP_TOOLS "cache/hdtools"
#define HDP_WORK "cache/hdpack.work"
#define HDP_REV "hd2"  // (tools/za/hd_pack.py REVISION)
#ifdef _WIN32
#define HDP_ZIP "realesrgan-ncnn-vulkan-20220424-windows.zip"
#else
#define HDP_ZIP "realesrgan-ncnn-vulkan-20220424-ubuntu.zip"
#endif
#define HDP_UP "realesrgan-ncnn-vulkan" PLAT_EXE_SUFFIX
#define HDP_NOMOS "4xNomosWebPhoto_esrgan_fp16"

enum { HDP_IDLE, HDP_DOWNLOAD, HDP_UNPACK, HDP_SCAN, HDP_MAKE, HDP_REMOVE };  // what the thread does now
enum { HDE_NONE, HDE_NET, HDE_SUM, HDE_UNPACK, HDE_GONE, HDE_SPACE, HDE_GPU, HDE_ENC, HDE_FOREIGN, HDE_HELPER, HDE_WRITE, HDE_REMOVE, HDE_NAME, HDE_BUSY, HDE_LEFT, HDE_CURL, HDE_OTHER };

struct HdpStatus : HdpfPack {  // (and what is on the disk. ready: also from the game files there are now)
    int err;                  // HDE_*: how the last run ended
    std::string file;         // the file it is about (HDE_NET, _SUM, _UNPACK, _GONE, _HELPER, _WRITE)
    long long need_mb, free_mb;  // (HDE_SPACE)
    int code;                 // (HDE_OTHER: zaprompts' exit code; HDE_NET: the server's answer, 404, or curl's exit code)
    long long done, total;    // textures, or bytes while downloading
    long long stay;           // (HDE_LEFT: so many files)
    int pct;                  // of the whole pack
    long long left = -1;      // seconds to go (-1: not known yet)
    bool plain;               // (this run) the city's model could not be had: made with the upscaler's own
    bool foreign;             // textures/hd/made has textures, and not our mark
};
static std::atomic<int> g_hdp_now{HDP_IDLE};
static std::atomic<bool> g_hdp_stop{false};
static std::atomic<bool> g_hdp_finished{false};  // (a run just finished: Textures goes to HD, hdp_frame)
static HdpStatus g_hdp;                          // (g_hdp_lock)
static pthread_mutex_t g_hdp_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_hdp_want = 1;  // 0 menus, portraits and icons; 1 everything
static int g_hdp_good;  // 0 great, 1 good (the city's: only asked with everything)
// This run: the choice above, or what a pack that is repaired was made for (or its .made would say less than it holds)
static struct HdpRun {
    bool all, good;
    bool redo;  // those of the stand-in, or of "good", are made again as "great"
    std::string langs;
} g_hdp_run;
static bool g_hdp_looked;
static bool g_hdp_cursor;  // (started from the question: the cursor goes back to the row)

static HdpStatus hdp_status(void) {
    pthread_mutex_lock(&g_hdp_lock);
    HdpStatus s = g_hdp;
    pthread_mutex_unlock(&g_hdp_lock);
    return s;
}

// The game's text language, as the game's files name it (English is always made too: hd_pack.py)
static const char *hdp_lang(void) {
    static const char *const map[][2] = {{"ja", "jpn"}, {"es", "spa"}, {"fr", "fre"}, {"de", "ger"}, {"it", "ita"},
                                         {"ko", "kor"}, {"zh-Hans", "sch"}, {"zh-Hant", "tch"}};
    for (auto &m : map)
        if (!strcmp(settings_language(), m[0])) return m[1];
    return "eng";
}

// The game files' size and time, as the other helpers' .src files have them
static std::string hdp_source(void) {
    std::string romfs = romfs_source();
    struct stat sb;
    char b[64] = "";
    if (!romfs.empty() && !stat((romfs + (is_dir(romfs) ? "/arc/data.trpfs" : "")).c_str(), &sb))
        snprintf(b, sizeof b, "%lld %lld", (long long)sb.st_size, (long long)sb.st_mtime);
    return b;
}

#if HDP_HERE
// One program at a time downloads, makes or removes: two on one data folder took each other's files away. Two files that
// only one of them can have open, this one's and the one hd_pack.py holds while it runs (its Lock; also when it was started
// by hand). Windows closes and deletes them however the program ends, so none is ever left locked. Linux: flock, which the
// system lets go of the same way (the files stay, empty and unlocked: deleting one lets two programs lock two files of
// the same name).
struct HdpLock {
    int here, made;  // -1: in use, -2: no such folder, or one that can't be written to
    static int open_one(const char *path, int tries) {
        for (;;) {
#ifdef _WIN32
            int fd = _sopen(path, _O_CREAT | _O_RDWR | _O_TEMPORARY | _O_NOINHERIT, _SH_DENYRW, _S_IREAD | _S_IWRITE);
            if (fd >= 0) return fd;
            const bool used = _doserrno == 32;  // (ERROR_SHARING_VIOLATION)
#else
            int fd = open(path, O_CREAT | O_RDWR | O_CLOEXEC, 0644);  // (O_CLOEXEC: or zaprompts would hold it too)
            if (fd >= 0 && !flock(fd, LOCK_EX | LOCK_NB)) return fd;
            const bool used = fd >= 0 && errno == EWOULDBLOCK;
            if (fd >= 0) close(fd);
#endif
            if (--tries <= 0) return used ? -1 : -2;
            SDL_Delay(100);  // (a program just ended, or one that only looks)
        }
    }
    explicit HdpLock(int tries) : here(open_one("cache/hdpack.lock", tries)), made(here == -1 ? -1 : open_one(HDP_DIR ".lock", tries)) {}
    HdpLock(const HdpLock &) = delete;
    ~HdpLock() { let_maker(); if (here >= 0) close(here); }
    void let_maker(void) { if (made >= 0) close(made); made = -2; }  // (it takes its own)
    bool used(void) const { return here == -1 || made == -1; }
};
#endif

// What is on the disk: a finished pack, a part of one (how much of it), the choice made last time
static void hdp_look(void) {
    char what[16] = "", stage[16] = "";
    long long failed = 0, done = 0, total = 0;
    int pct = 0;
    HdpStatus s = hdp_status();
    (HdpfPack &)s = hdpf_look(HDP_DIR, HDP_REV, getenv("LARECOMP_HDPACK_SAMPLE") != NULL);  // (the test's packs are of --sample: hdp_make)
    s.foreign = false;
    if (DIR *d = s.ours ? NULL : opendir(HDP_DIR)) {
        for (struct dirent *e; (e = readdir(d));) {
            const char *x = strrchr(e->d_name, '.');
            s.foreign |= x && (!strcasecmp(x, ".dds") || !strcasecmp(x, ".png"));
        }
        closedir(d);
    }
    if (!g_hdp_looked) {
        if (FILE *f = fopen("cache/hdpack.want", "rb")) {
            char how[16] = "";
            const int n = fscanf(f, "%15s %15s", what, how);
            if (n >= 1) g_hdp_want = !strcmp(what, "all");
            g_hdp_good = n >= 2 ? !strcmp(how, "good") : s.good;
            fclose(f);
        } else {  // (no choice yet: everything. A pack that is there stays what it was made for)
            g_hdp_good = s.good;
            if (s.ready) g_hdp_want = s.what;
        }
#if HDP_HERE
        // what a run that was ended with the program left behind, unless it is another program's that is at it now
        HdpLock lock(1);
        if (lock.used()) s.err = HDE_BUSY;
        else {
            plat_remove_tree(HDP_WORK), plat_remove_tree(HDP_TOOLS "/unpack");
            remove(HDP_TOOLS "/download.part"), remove(HDP_TOOLS "/" HDP_ZIP);
        }
#endif
    }
    bool same = true;
    if (FILE *f = fopen("cache/hdpack.src", "rb")) {
        char src[64] = "";
        size_t n = fread(src, 1, sizeof src - 1, f);
        src[n] = 0;
        same = hdp_source() == src;
        fclose(f);
    }
    s.ready = s.ready && same;
    s.pct = 0;
    if (!s.ready && s.ours)
        if (FILE *f = fopen("cache/hdpack.progress", "rb")) {
            if (fscanf(f, "%15s %lld %lld %lld %d", stage, &done, &total, &failed, &pct) == 5 && !strcmp(stage, "make")) s.pct = pct;
            fclose(f);
        }
    s.wrong = same ? s.wrong : 0;
    pthread_mutex_lock(&g_hdp_lock);
    g_hdp = s;
    pthread_mutex_unlock(&g_hdp_lock);
    g_hdp_looked = true;
}

#if HDP_HERE
struct HdpFile { const char *name, *sha; };
// What every pack needs, under HDP_TOOLS: HDP_NCONV files from Microsoft (Windows only), the others from the zip. The one
// after them is for the city, and it can be made without. The models are the same files in both systems' zips
#ifdef _WIN32
#define HDP_NCONV 1
#define HDP_NFILES 7
#else
#define HDP_NCONV 0
#define HDP_NFILES 5
#endif
static const HdpFile k_hdp_files[HDP_NFILES + 1] = {
#ifdef _WIN32
    {"texconv.exe", "0b45ededa2cd2ef99e90bdbbc4c201ed96e1cf6497ce188c8a6aedca91f7fa3c"},
    {"realesrgan/realesrgan-ncnn-vulkan.exe", "07e49f7cbb4ede01ae4dd4c399d3a7e5846e3d2085c3128eff881e55cb7b1a0c"},
    {"realesrgan/vcomp140.dll", "8f72ef2e483465444b2059fc6744d6cb22cd8d8a27f6fa56befd2a42dcd0f78b"},
#else
    {"realesrgan/realesrgan-ncnn-vulkan", "22c2296a39b40cc43ac92615c827ab6d4b60b7142e8cee59f718e3f8e2cdbda9"},
#endif
    {"realesrgan/models/realesr-animevideov3-x2.bin", "548a36f9c3f4ab8da56cd3b13badf23968bee207b396dad14d04b830e5f2ab2d"},
    {"realesrgan/models/realesr-animevideov3-x2.param", "b88ff4f00ebf019a7fdac17fdd45a7fd3665d37509efc5baf2e4da2e24420a04"},
    {"realesrgan/models/realesrgan-x4plus.bin", "713ee713b0353afaa27976f0563a64a5043bd70b9bd8936c2e26e25ebcdbcddf"},
    {"realesrgan/models/realesrgan-x4plus.param", "35330ececcea33b6c397a72548e788d5d53becee4734c50b7fada36e89f10a86"},
    // 4xNomosWebPhoto_esrgan by Philip Hofmann, CC BY 4.0. Its weights alone: hd_pack.py writes the .param (Tools.param)
    {"realesrgan/models/" HDP_NOMOS ".bin", "99df8408f2a6efd21e008c23256f29ddc93311a9a01dab57c4fa66f1a821f267"},
};
#define HDP_TEXCONV_URL "https://github.com/microsoft/DirectXTex/releases/download/dec2026/"
#define HDP_ZIP_URL "https://github.com/xinntao/Real-ESRGAN/releases/download/v0.2.5.0/"
#define HDP_TEXCONV_SIZE 969536ll
#ifdef _WIN32
#define HDP_ZIP_SIZE 45474481ll
#else
#define HDP_ZIP_SIZE 46931474ll
#endif
#define HDP_NOMOS_URL "https://github.com/Phhofm/models/releases/download/4xNomosWebPhoto_esrgan/"
#define HDP_NOMOS_SIZE 33424520ll

struct HdpStopped {};  // (thrown out of the thread's steps: Stop, Play)
struct HdpError { int err; std::string file; int code = 0; };

// 0 as it should be, 1 not there (or not readable), 2 something else
static int hdp_check(const std::string &path, const char *sha) {
    FILE *f = fopen(path.c_str(), "rb");
    if (!f) return 1;
    std::vector<unsigned char> buf(1 << 20);
    CacheSha256 h;
    size_t n;
    while ((n = fread(buf.data(), 1, buf.size(), f)) > 0) h.add(buf.data(), n);
    bool ok = !ferror(f);
    fclose(f);
    return !ok ? 1 : h.finish() == sha ? 0 : 2;
}

// A helper run to its end, its lines into cache/hdpack.log; each: called every 1/5 s meanwhile. -> its exit code
template <class F> static int hdp_call(const std::vector<std::string> &args, F each) {
    std::vector<const char *> av;
    for (auto &a : args) av.push_back(a.c_str());
    av.push_back(NULL);
    PlatProc p = plat_spawn(av.data(), "cache/hdpack.log", true);
    if (!p) return -1;
    for (int r;;) {
        if ((r = plat_proc_wait(p, false)) >= 0) return r;
        if (g_hdp_stop) { plat_proc_kill(p); throw HdpStopped(); }
        each();
        SDL_Delay(200);
    }
}
static std::string hdp_curl(void) {  // (the system's, as for the update check)
#ifdef _WIN32
    const char *sr = getenv("SystemRoot");
    return std::string(sr ? sr : "C:\\Windows") + "\\System32\\curl.exe";
#else
    return "/usr/bin/curl";
#endif
}
static std::string hdp_maker(void) {  // (zaprompts)
    char tool[1100];
    if (!rt_resource("zaprompts/zaprompts" PLAT_EXE_SUFFIX, "build/helper/zaprompts/zaprompts" PLAT_EXE_SUFFIX, tool, sizeof tool))
        throw HdpError{HDE_HELPER, "zaprompts" PLAT_EXE_SUFFIX};
    return tool;
}
// The zip into a folder. Windows' own tar reads zips; GNU tar doesn't, and unzip or bsdtar are not on every Linux, so
// there it is zaprompts (Python), which has to be here anyway. -> its exit code
static int hdp_unzip(const std::string &zip, const std::string &to) {
    // (only what is needed: the zip has demo pictures and, on Windows, a debug library of Microsoft's as well)
#ifdef _WIN32
    const char *sr = getenv("SystemRoot");
    return hdp_call({std::string(sr ? sr : "C:\\Windows") + "\\System32\\tar.exe", "-xf", zip, "-C", to, "*" HDP_UP, "*vcomp140.dll",
                     "*models/realesr-animevideov3-x2.*", "*models/realesrgan-x4plus.*"}, [] {});
#else
    return hdp_call({hdp_maker(), "--unzip", zip, "--out", to, "--unzip-what", "*" HDP_UP,
                     "--unzip-what", "*models/realesr-animevideov3-x2.*", "--unzip-what", "*models/realesrgan-x4plus.*"}, [] {});
#endif
}
static void hdp_count(long long done, long long total, int pct = -1, long long left = -1) {
    pthread_mutex_lock(&g_hdp_lock);
    g_hdp.done = done, g_hdp.total = total, g_hdp.left = left;
    if (pct >= 0) g_hdp.pct = pct;
    pthread_mutex_unlock(&g_hdp_lock);
}

// The server's answer to the last download (curl's -w, in the log): its exit code 22 is any from 400 on
static int hdp_http(void) {
    int code = 0;
    char l[512];
    if (FILE *f = fopen("cache/hdpack.log", "rb")) {
        while (fgets(l, sizeof l, f))
            if (const char *p = strstr(l, "[http ")) code = atoi(p + 6);
        fclose(f);
    }
    return code;
}
static bool hdp_full(void) {
    std::error_code ec;
    const fs::space_info i = fs::space(HDP_TOOLS, ec);
    return !ec && i.available < (64u << 20);
}

// before: the bytes of what came before it, of all there is to download
static void hdp_download(const char *base, const char *name, const std::string &to, long long before, long long all) {
    g_hdp_now = HDP_DOWNLOAD;
    // (test) LARECOMP_HDPACK_URL=http://127.0.0.1:<port>/: both files from there. They are checked the same way
    const char *test = getenv("LARECOMP_HDPACK_URL");
    std::string url = std::string(test ? test : base) + name;
    rt_launcher_log("[hdpack] downloading %s\n", url.c_str());
    std::vector<std::string> av = {hdp_curl(), "-fsSL", "--retry", "2", "--connect-timeout", "30", "--speed-limit", "1000",
                                   "--speed-time", "60", "--max-time", "7200", "-A", "LASRecomp/" LARECOMP_VERSION};
    if (!test) av.insert(av.end(), {"--proto", "=https"});  // (redirects too)
    av.insert(av.end(), {"-w", "[http %{http_code}]\\n", "-o", to, url});
    int r = hdp_call(av, [&] {
        struct stat st;
        hdp_count(before + (stat(to.c_str(), &st) ? 0 : (long long)st.st_size), all);
    });
#ifndef _WIN32  // (part of Windows)
    if (r < 0) throw HdpError{HDE_CURL};  // (it didn't start: not installed)
#endif
    if (r == 23) throw hdp_full() ? HdpError{HDE_SPACE} : HdpError{HDE_WRITE, HDP_TOOLS, r};  // (it couldn't write the file)
    if (r) throw HdpError{HDE_NET, name, r == 22 ? hdp_http() : r};
}

static std::string hdp_file(int i) { return std::string(HDP_TOOLS "/") + k_hdp_files[i].name; }
static void hdp_move(const fs::path &from, const std::string &to) {  // (over an old one)
    std::error_code ec;
    fs::create_directories(fs::path(to).parent_path(), ec);
    fs::rename(from, to, ec);
    if (ec) throw HdpError{HDE_WRITE, HDP_TOOLS};
}

// What a run needs, as it should be, in HDP_TOOLS: what is missing or different is downloaded (again)
static void hdp_tools(void) {
    std::error_code ec;
    remove(HDP_TOOLS "/realesrgan/models/" HDP_NOMOS ".param");  // (made again for each run, from a checked file)
    bool conv = !HDP_NCONV || hdp_check(hdp_file(0), k_hdp_files[0].sha) == 0, up = true, city = !g_hdp_run.all || g_hdp_run.good;
    for (int i = HDP_NCONV; i < HDP_NFILES; i++) up = up && !hdp_check(hdp_file(i), k_hdp_files[i].sha);
    city = city || !hdp_check(hdp_file(HDP_NFILES), k_hdp_files[HDP_NFILES].sha);
    if (conv && up && city) return;
    const std::string part = HDP_TOOLS "/download.part", zip = HDP_TOOLS "/" HDP_ZIP, un = HDP_TOOLS "/unpack";
    fs::create_directories(HDP_TOOLS, ec);
    if (ec) throw HdpError{HDE_WRITE, HDP_TOOLS};
    const long long all = (conv ? 0 : HDP_TEXCONV_SIZE) + (up ? 0 : HDP_ZIP_SIZE) + (city ? 0 : HDP_NOMOS_SIZE);
    long long before = 0;
    // (whatever happens below, nothing that wasn't checked stays)
    struct Clean { std::string a, b, c; ~Clean() { remove(a.c_str()), remove(b.c_str()), plat_remove_tree(c.c_str()); } } clean{part, zip, un};
    if (!conv) {
        hdp_download(HDP_TEXCONV_URL, "texconv.exe", part, before, all);
        if (int bad = hdp_check(part, k_hdp_files[0].sha)) throw HdpError{bad == 1 ? HDE_GONE : HDE_SUM, "texconv.exe"};
        hdp_move(part, hdp_file(0));
        before += HDP_TEXCONV_SIZE;
    }
    if (!up) {
        hdp_download(HDP_ZIP_URL, HDP_ZIP, zip, before, all);
        g_hdp_now = HDP_UNPACK;
        plat_remove_tree(un.c_str());
        fs::create_directories(un, ec);
        int r = hdp_unzip(zip, un);
        if (r) throw hdp_full() ? HdpError{HDE_SPACE} : HdpError{HDE_UNPACK, HDP_ZIP, r};
        fs::path from = un;  // (at its top, or in one folder)
        for (auto it = fs::directory_iterator(un, ec); !ec && it != fs::directory_iterator(); it.increment(ec))
            if (fs::exists(it->path() / HDP_UP)) from = it->path();
        for (int i = HDP_NCONV; i < HDP_NFILES; i++) {
            const char *rel = strchr(k_hdp_files[i].name, '/') + 1;
            if (int bad = hdp_check((from / rel).u8string(), k_hdp_files[i].sha)) throw HdpError{bad == 1 ? HDE_GONE : HDE_SUM, rel};
        }
#ifndef _WIN32
        chmod((from / HDP_UP).c_str(), 0755);
#endif
        for (int i = HDP_NCONV; i < HDP_NFILES; i++) hdp_move(from / (strchr(k_hdp_files[i].name, '/') + 1), hdp_file(i));
        before += HDP_ZIP_SIZE;
    }
    if (city) return;
    remove(hdp_file(HDP_NFILES).c_str());
    // Not there any more (404, 410), or another file by now: trying again changes nothing, and without it the city is made
    // with the upscaler's own model (the row says so, and hd_pack.py writes down which: those can be made again). Any other
    // answer (429, 503) is a download to try again, as for the other files
    bool ok = true;
    try { hdp_download(HDP_NOMOS_URL, HDP_NOMOS ".bin", part, before, all); } catch (const HdpError &e) {
        if (e.err != HDE_NET || (e.code != 404 && e.code != 410)) throw;
        ok = false;
    }
    g_hdp_now = HDP_UNPACK;
    if (ok && !hdp_check(part, k_hdp_files[HDP_NFILES].sha)) { hdp_move(part, hdp_file(HDP_NFILES)); return; }
    rt_launcher_log("[hdpack] " HDP_NOMOS ".bin %s: the city is made without it\n", ok ? "is another file" : "is not there any more");
    pthread_mutex_lock(&g_hdp_lock);
    g_hdp.plain = true;
    pthread_mutex_unlock(&g_hdp_lock);
}

static std::string g_hdp_romfs;  // (set before the thread starts)
static void hdp_make(void) {
    remove("cache/hdpack.progress");
    std::vector<std::string> av = {hdp_maker(), "--romfs", g_hdp_romfs, "--mods", "mods", "--hdpack", HDP_DIR, "--tools", HDP_TOOLS, "--work", HDP_WORK,
                                   "--progress", "cache/hdpack.progress", "--lang", g_hdp_run.langs};
    if (!g_hdp_run.all) av.insert(av.end(), {"--only", "ui"});
    else av.insert(av.end(), {"--quality", g_hdp_run.good ? "good" : "great"});
    if (g_hdp_run.redo) av.push_back("--redo");
    if (const char *t = getenv("LARECOMP_HDPACK_SAMPLE")) av.insert(av.end(), {"--sample", t});  // (test) so many textures
    g_hdp_now = HDP_SCAN;
    long long a = 0, b = 0, c = 0;
    auto look = [&] {
        char stage[16] = "";
        int pct = 0;
        long long left = -1;
        FILE *f = fopen("cache/hdpack.progress", "rb");
        if (!f) return;
        if (fscanf(f, "%15s %lld %lld %lld %d %lld", stage, &a, &b, &c, &pct, &left) >= 5) {
            if (!strcmp(stage, "scan")) hdp_count(pct, 100);
            if (!strcmp(stage, "make")) hdp_count(a, b, pct, left), g_hdp_now = HDP_MAKE;
        }
        fclose(f);
    };
    int r = hdp_call(av, look);
    rt_launcher_log("[hdpack] zaprompts: exit %d (cache/hdpack.log)\n", r);
    if ((r == 0 || r == 2) && file_exists(HDP_DIR "/.made")) return;  // (written at the end of a finished run)
    a = b = c = 0;
    look();
    if (r < 0) throw HdpError{HDE_HELPER, "zaprompts" PLAT_EXE_SUFFIX};
    if (r == 3) {
        pthread_mutex_lock(&g_hdp_lock);
        g_hdp.need_mb = b, g_hdp.free_mb = c;
        pthread_mutex_unlock(&g_hdp_lock);
        throw HdpError{HDE_SPACE};
    }
    for (int i = 0; r == 4 && i < HDP_NFILES; i++)
        if (!file_exists(hdp_file(i))) throw HdpError{HDE_GONE, k_hdp_files[i].name};
    throw HdpError{r == 5 ? HDE_GPU : r == 6 ? HDE_ENC : r == 7 ? HDE_FOREIGN : r == 8 ? HDE_NAME : r == 9 ? HDE_BUSY : HDE_OTHER, "", r};
}

static pthread_t g_hdp_thread;
static bool g_hdp_joinable;
static void *hdp_thread(void *remove_it) {
    HdpError e{HDE_NONE};
    bool stopped = false;
    std::error_code ec;
    fs::create_directories("textures/hd", ec);  // (for the lock)
    HdpLock lock(15);
    if (lock.used()) {
        e.err = HDE_BUSY;
        rt_launcher_log("[hdpack] another program is at it\n");
    } else if (lock.here < 0 || lock.made < 0) {
        e.err = HDE_WRITE, e.file = lock.here < 0 ? "cache" : "textures/hd";
        rt_launcher_log("[hdpack] %s can't be written to\n", e.file.c_str());
    } else if (remove_it) {
        g_hdp_now = HDP_REMOVE;
        const HdpfRemoved r = hdpf_remove(HDP_DIR, [] { return g_hdp_stop.load(); });
        if (!r.stopped) e.err = !r.ok ? HDE_REMOVE : r.left ? HDE_LEFT : HDE_NONE;
        rt_launcher_log("[hdpack] " HDP_DIR " %s, %lld files not made here stay\n", r.stopped ? "stopped" : r.ok ? "removed" : "could not be removed completely", r.left);
        pthread_mutex_lock(&g_hdp_lock);
        g_hdp.stay = r.left;
        pthread_mutex_unlock(&g_hdp_lock);
    } else {
        try {
            hdp_tools();
            const std::string src = hdp_source();
            lock.let_maker();
            hdp_make();
            if (FILE *f = fopen("cache/hdpack.src", "wb")) fputs(src.c_str(), f), fclose(f);
            g_hdp_finished = true;
        } catch (const HdpStopped &) {
            stopped = true;
        } catch (const HdpError &x) {
            e = x;
        } catch (const std::exception &x) {
            rt_launcher_log("[hdpack] %s\n", x.what());
            e.err = HDE_OTHER;
        }
        plat_remove_tree(HDP_WORK);
        rt_launcher_log("[hdpack] %s (%d %s %d)\n", stopped ? "stopped" : e.err ? "failed" : "finished", e.err, e.file.c_str(), e.code);
    }
    pthread_mutex_lock(&g_hdp_lock);
    g_hdp.err = e.err, g_hdp.file = e.file, g_hdp.code = e.code;
    pthread_mutex_unlock(&g_hdp_lock);
    hdp_look();
    g_hdp_now = HDP_IDLE;
    return NULL;
}
#endif

// Stopped, and waited for (its helpers end at once): Play, deleting the game files
static void hdp_stop_wait(void) {
#if HDP_HERE
    if (!g_hdp_joinable) return;
    g_hdp_stop = true;
    pthread_join(g_hdp_thread, NULL);
    g_hdp_joinable = false;
#endif
}
static void hdp_start(bool remove_it) {
#if HDP_HERE
    if (g_hdp_now != HDP_IDLE) return;
    hdp_stop_wait();
    g_hdp_stop = false;
    mkdir("cache", 0755);
    remove("cache/hdpack.log");
    if (!remove_it)
        if (FILE *f = fopen("cache/hdpack.want", "wb")) fprintf(f, "%s %s\n", g_hdp_want ? "all" : "ui", g_hdp_good ? "good" : "great"), fclose(f);
    g_hdp_romfs = romfs_source();
    pthread_mutex_lock(&g_hdp_lock);
    g_hdp.err = HDE_NONE, g_hdp.file.clear(), g_hdp.done = g_hdp.total = 0, g_hdp.left = -1, g_hdp.plain = false;
    g_hdp.need_mb = g_hdp.free_mb = 0;
    pthread_mutex_unlock(&g_hdp_lock);
    g_hdp_now = remove_it ? HDP_REMOVE : HDP_UNPACK;
    g_hdp_joinable = !pthread_create(&g_hdp_thread, NULL, hdp_thread, remove_it ? (void *)1 : NULL);
    if (!g_hdp_joinable) g_hdp_now = HDP_IDLE;
#else
    (void)remove_it;
#endif
}

// ", about 2 hours left", rounded so that it doesn't jump about ("" not known yet)
static std::string hdp_left(long long s) {
    char b[80] = "";
    const int m = (int)(s < 0 ? 0 : s / 60), round = m < 10 ? m : (m + 2) / 5 * 5;
    if (s < 0) return b;
    if (m < 2) snprintf(b, sizeof b, "%s", UI_TR(", about a minute left", ", falta cerca de 1 minuto"));
    else if (round < 55) snprintf(b, sizeof b, UI_TR(", about %d minutes left", ", faltam cerca de %d minutos"), round);
    else if (m < 90) snprintf(b, sizeof b, "%s", UI_TR(", about an hour left", ", falta cerca de 1 hora"));
    else snprintf(b, sizeof b, UI_TR(", about %d hours left", ", faltam cerca de %d horas"), (m + 30) / 60);
    return b;
}

// "" while nothing runs; brief: the row's value, else a sentence
static std::string hdp_doing(bool brief) {
    HdpStatus s = hdp_status();
    char b[200] = "";
    switch (g_hdp_now) {
    case HDP_DOWNLOAD:
        if (brief) snprintf(b, sizeof b, "%s", UI_TR("Downloading", "Baixando"));
        else snprintf(b, sizeof b, UI_TR("Downloading: %lld of %lld MB.", "Baixando: %lld de %lld MB."),
                      s.done / 1000000, (s.total + 999999) / 1000000);
        break;
    case HDP_UNPACK:
        snprintf(b, sizeof b, "%s", brief ? UI_TR("Checking", "Conferindo") : UI_TR("Checking the downloaded files.", "Conferindo os arquivos baixados."));
        break;
    case HDP_SCAN:
        if (brief) snprintf(b, sizeof b, "%s", UI_TR("Reading", "Lendo"));
        else snprintf(b, sizeof b, UI_TR("Reading your game files: %lld%%.", "Lendo seus arquivos do jogo: %lld%%."), s.done);
        break;
    case HDP_MAKE:
        if (brief) snprintf(b, sizeof b, "%d%%", s.pct);
        else snprintf(b, sizeof b, UI_TR("Making the textures: %lld of %lld (%d%%)%s.", "Fazendo as texturas: %lld de %lld (%d%%)%s."), s.done, s.total, s.pct, hdp_left(s.left).c_str());
        break;
    case HDP_REMOVE: snprintf(b, sizeof b, "%s", UI_TR("Removing", "Removendo")); break;
    default: break;
    }
    return b;
}

// 2.4 or 2,4
static std::string hdp_num(double v, int digits = 1) {
    char b[32];
    snprintf(b, sizeof b, "%.*f", digits, v);
    if (char *dot = settings_ui_portuguese() ? strchr(b, '.') : NULL) *dot = ',';
    return b;
}

// How the last run ended, in the player's words ("" fine)
static std::string hdp_trouble(const HdpStatus &s) {
    char b[500] = "";
    const char *f = s.file.c_str();
    switch (s.err) {
    case HDE_NET:
        if (s.code == 404 || s.code == 410)
            snprintf(b, sizeof b, UI_TR("%s is no longer where ZA Recomp looks for it on GitHub. A newer ZA Recomp may know its new place.",
                                        "%s não está mais onde o ZA Recomp procura no GitHub. Um ZA Recomp mais novo talvez saiba o novo lugar."), f);
        else if (s.code >= 400)
            snprintf(b, sizeof b, UI_TR("GitHub does not hand out %s right now (answer %d). Try again later.",
                                        "O GitHub não está entregando %s agora (resposta %d). Tente de novo mais tarde."), f, s.code);
        else snprintf(b, sizeof b, UI_TR("The download of %s did not finish. Check your internet connection and try again.",
                                    "O download de %s não terminou. Confira sua internet e tente de novo."), f);
        break;
    case HDE_SUM:
        snprintf(b, sizeof b, UI_TR("%s is not the file ZA Recomp expects (its SHA-256 is different). It was deleted and never "
                                    "used. Try again. If it happens again, please report it.",
                                    "%s não é o arquivo que o ZA Recomp espera (o SHA-256 é diferente). Ele foi apagado e nunca "
                                    "foi usado. Tente de novo. Se acontecer outra vez, avise a gente."), f);
        break;
    case HDE_UNPACK:
        snprintf(b, sizeof b, UI_TR("The downloaded file %s is damaged and could not be unpacked. Try again.",
                                    "O arquivo baixado %s está danificado e não pôde ser aberto. Tente de novo."), f);
        break;
    case HDE_GONE:
        snprintf(b, sizeof b, UI_TR("The file %s is missing. An antivirus may have removed it. Try again: it is downloaded again.",
                                    "Falta o arquivo %s. Um antivírus pode ter removido ele. Tente de novo: ele é baixado outra vez."), f);
        break;
    case HDE_SPACE:
        if (s.need_mb) snprintf(b, sizeof b, UI_TR("Not enough space on this drive: %s GB are needed and %s GB are free.",
                                                   "Falta espaço neste disco: são necessários %s GB e há %s GB livres."), hdp_num(s.need_mb / 1e3).c_str(), hdp_num(s.free_mb / 1e3).c_str());
        else snprintf(b, sizeof b, "%s", UI_TR("The drive is full. Free some space and resume from here.", "O disco está cheio. Libere espaço e continue daqui."));
        break;
    case HDE_GPU:
        snprintf(b, sizeof b, "%s", UI_TR("The program that enlarges the textures makes no usable pictures with this graphics card. A newer "
                                          "graphics driver may help. Your game is not changed.",
                                          "O programa que amplia as texturas não gera imagens que sirvam com esta placa de vídeo. Um driver de "
                                          "vídeo mais novo pode ajudar. Seu jogo não foi alterado."));
        break;
    case HDE_CURL:
        snprintf(b, sizeof b, "%s", UI_TR("curl, the system's download program, does not start. Install the package curl and try again.",
                                          "O curl, o programa de download do sistema, não abre. Instale o pacote curl e tente de novo."));
        break;
    case HDE_ENC:
#ifndef _WIN32  // (texconv's part is our own program's there)
        snprintf(b, sizeof b, "%s", UI_TR("hd_encode, the part of ZA Recomp that packs the textures, writes no usable files here. The details "
                                          "are in cache/hdpack.log.",
                                          "O hd_encode, a parte do ZA Recomp que compacta as texturas, não grava arquivos que sirvam aqui. Os "
                                          "detalhes estão em cache/hdpack.log."));
#else
        snprintf(b, sizeof b, "%s", UI_TR("texconv, the program that packs the textures, writes no files here. An antivirus may block it. The "
                                          "details are in cache/hdpack.log.",
                                          "O texconv, o programa que compacta as texturas, não grava arquivos aqui. Um antivírus pode estar "
                                          "bloqueando. Os detalhes estão em cache/hdpack.log."));
#endif
        break;
    case HDE_FOREIGN:
        snprintf(b, sizeof b, "%s", UI_TR("The folder " HDP_DIR " has textures that were not made here, so it is left alone. Rename it to make a pack.",
                                          "A pasta " HDP_DIR " tem texturas que não foram feitas aqui, então ela fica como está. Mude o nome dela para fazer um pacote."));
        break;
    case HDE_HELPER:
        snprintf(b, sizeof b, UI_TR("%s, a part of ZA Recomp, is missing or does not start. An antivirus may have removed it. "
                                    "Download ZA Recomp again.",
                                    "%s, uma parte do ZA Recomp, sumiu ou não abre. Um antivírus pode ter removido. Baixe o ZA "
                                    "Recomp de novo."), f);
        break;
    case HDE_WRITE:
        snprintf(b, sizeof b, UI_TR("The folder %s cannot be written to. Check the space on the drive and the folder's permissions.",
                                    "Não dá para gravar na pasta %s. Confira o espaço no disco e as permissões da pasta."), f);
        break;
    case HDE_REMOVE:
        snprintf(b, sizeof b, "%s", UI_TR("Some files in " HDP_DIR " could not be deleted. Close the programs that use them and try again.",
                                          "Alguns arquivos em " HDP_DIR " não puderam ser apagados. Feche os programas que usam eles e tente de novo."));
        break;
    case HDE_LEFT:
        snprintf(b, sizeof b, UI_TR("The pack is removed. Files that stay in " HDP_DIR ": %lld. They were not made here, or that is not certain.",
                                    "O pacote foi removido. Arquivos que ficam em " HDP_DIR ": %lld. Não foram feitos aqui, ou não há certeza."), s.stay);
        break;
    case HDE_NAME:
        snprintf(b, sizeof b, "%s", UI_TR("Real-ESRGAN cannot write to this folder, because Windows' own character set lacks letters in its "
                                          "name. Move ZA Recomp to a folder with plain letters, such as C:\\Games.",
                                          "O Real-ESRGAN não consegue gravar nesta pasta, porque o nome dela tem letras que o conjunto de "
                                          "caracteres do Windows não tem. Mova o ZA Recomp para uma pasta com letras simples, como C:\\Jogos."));
        break;
    case HDE_BUSY:
        snprintf(b, sizeof b, "%s", UI_TR("Another ZA Recomp is making the HD pack right now. Wait until it is done, or stop it there.",
                                          "Outro ZA Recomp está fazendo o pacote HD agora. Espere ele terminar ou pare por lá."));
        break;
    case HDE_OTHER:
        snprintf(b, sizeof b, UI_TR("It stopped with an error (code %d). The details are in cache/hdpack.log. Trying again resumes from there.",
                                    "Parou com um erro (código %d). Os detalhes estão em cache/hdpack.log. Tentar de novo continua de onde parou."), s.code);
        break;
    default: break;
    }
    return b;
}

static const double k_hdp_gb[2] = {2.4, 7.9};  // (hd_pack.py --count --lang eng: 2.39 and 7.93)
static const char *hdp_time(int what, int good) {  // (hd_pack.py on an RTX 4070 with nothing else to do: 6, 32 and 9 minutes)
    return !what ? UI_TR("about 10 minutes", "cerca de 10 minutos")
           : good ? UI_TR("10 to 15 minutes", "de 10 a 15 minutos") : UI_TR("30 to 40 minutes", "de 30 a 40 minutos");
}

// (ImGui's own BulletText never breaks a line: the time's ran out of the window at 720p)
static void hdp_bullet(const char *fmt, ...) {
    va_list a;
    va_start(a, fmt);
    ImGui::Bullet();
    ImGui::TextV(fmt, a);
    va_end(a);
}

// The question before anything is downloaded or made
static void hdp_question(float s) {
#if HDP_HERE
    static double free_gb, have_gb;
    static long long bytes;  // (to download)
    if (!begin_question("##hdpack", s)) return;
    if (ImGui::IsWindowAppearing()) {
        std::error_code ec;
        const char *t = getenv("LARECOMP_HDPACK_FREE_GB");  // (test) so much free space
        free_gb = t ? atof(t) : (double)fs::space(".", ec).available / 1e9;
        have_gb = 0;
        for (auto it = fs::directory_iterator(HDP_DIR, ec); !ec && it != fs::directory_iterator(); it.increment(ec)) {
            std::error_code e2;
            const auto n = it->path().filename().u8string();
            if (hdpf_hash(std::string(n.begin(), n.end()), ".dds")) have_gb += (double)it->file_size(e2) / 1e9;
        }
        bool up = true;
        for (int i = HDP_NCONV; i < HDP_NFILES; i++) up = up && file_exists(hdp_file(i));
        bytes = (!HDP_NCONV || file_exists(hdp_file(0)) ? 0 : HDP_TEXCONV_SIZE) + (up ? 0 : HDP_ZIP_SIZE) +
                (!g_hdp_run.all || g_hdp_run.good || file_exists(hdp_file(HDP_NFILES)) ? 0 : HDP_NOMOS_SIZE);
    }
    const int w = g_hdp_run.all, good = w && g_hdp_run.good;
    double left = hdpf_left(hdp_status(), k_hdp_gb[w], have_gb, hdp_lang()), need = left + 1.3 + (bytes ? 0.2 : 0);  // (1.3: hd_pack.py's work files)
    bool room = free_gb >= need;
    const HdpStatus st = hdp_status();
    const bool mend = hdpf_plan(st, g_hdp_want, g_hdp_good, hdp_lang()).mend;
    char what[200];
    snprintf(what, sizeof what, UI_TR("Makes only the small textures that are wrong or missing (%d). The rest of the pack stays as it is.", "Faz só as texturas pequenas erradas ou que faltam (%d). O resto do pacote fica como está."), st.wrong);
    ImGui::PushTextWrapPos(0);
    ImGui::TextColored(ImVec4(1, 0.72f, 0.4f, 1), "%s", mend ? UI_TR("Repair the HD texture pack?", "Reparar o pacote de texturas HD?") : UI_TR("Make the HD texture pack?", "Fazer o pacote de texturas HD?"));
    ImGui::Spacing();
    ImGui::TextUnformatted(mend ? what
                           : !w ? UI_TR("Menus, portraits and icons.", "Menus, retratos e ícones.")
                           : good ? UI_TR("Everything: menus, portraits, icons, the characters, and the city in good quality.", "Tudo: menus, retratos, ícones, os personagens e a cidade em qualidade boa.")
                                  : UI_TR("Everything: menus, portraits, icons, the characters, and the city in great quality.", "Tudo: menus, retratos, ícones, os personagens e a cidade em qualidade ótima."));
    ImGui::Spacing();
    if (!bytes) hdp_bullet("%s", UI_TR("Download: nothing, what is needed is here already", "Download: nada, o necessário já está aqui"));
    else hdp_bullet(UI_TR("Download: %lld MB, only once", "Download: %lld MB, só uma vez"), (bytes + 500000) / 1000000);
    hdp_bullet(UI_TR("Disk space: %s GB, and %s GB more while it is made (%s GB free)", "Espaço em disco: %s GB, e mais %s GB enquanto é feito (%s GB livres)"),
                      hdp_num(left).c_str(), hdp_num(need - left).c_str(), hdp_num(floor(free_gb), 0).c_str());
    if (have_gb > 0.01 && !mend) hdp_bullet(g_hdp_run.redo ? UI_TR("Already made: %s GB", "Já feito: %s GB")
                                                     : UI_TR("Already made: %s GB. It resumes from there", "Já feito: %s GB. Continua daí"), hdp_num(have_gb).c_str());
    if (g_hdp_run.redo) hdp_bullet("%s", UI_TR("What was made in lower quality is made again. Each texture stays until its new one is there",
                                                  "O que foi feito em qualidade menor é refeito. Cada textura fica até a nova estar pronta"));
    if (mend) hdp_bullet("%s", UI_TR("Time: about a minute", "Tempo: cerca de um minuto"));
    else hdp_bullet(UI_TR("Time: %s with a fast graphics card, %s with a slower one",
                            "Tempo: %s com uma placa de vídeo rápida, %s com uma mais lenta"),
                      hdp_time(w, good), w && !good ? UI_TR("several hours", "várias horas") : UI_TR("much longer", "bem mais"));
    if (!mend) hdp_bullet("%s", UI_TR("The card is fully used meanwhile. You can stop at any time and resume later",
                                  "A placa fica toda ocupada. Dá para parar a qualquer momento e continuar depois"));
    ImGui::Spacing();
    if (!room) ImGui::TextColored(ImVec4(0.94f, 0.43f, 0.35f, 1), UI_TR("Not enough space on this drive: %s GB are needed.", "Falta espaço neste disco: são necessários %s GB."), hdp_num(need).c_str());
    ImGui::PushFont(g_font_small);
    ImGui::TextDisabled("%s%s%s",
#ifdef _WIN32
                        UI_TR("Two free programs do the work, downloaded from their makers' pages on GitHub and checked before they are used: "
                              "Microsoft's texconv (github.com/microsoft/DirectXTex, MIT) and Real-ESRGAN (github.com/xinntao/Real-ESRGAN, "
                              "BSD 3-Clause, its ncnn program MIT). With it comes vcomp140.dll, a part of Microsoft's Visual C++ (not open source).",
                              "Dois programas gratuitos fazem o trabalho, baixados das páginas dos autores no GitHub e conferidos antes do uso: "
                              "texconv, da Microsoft (github.com/microsoft/DirectXTex, MIT), e Real-ESRGAN (github.com/xinntao/Real-ESRGAN, "
                              "BSD 3-Clause, o programa ncnn MIT). Junto vem vcomp140.dll, parte do Visual C++ da Microsoft (não é código aberto)."),
#else
                        UI_TR("A free program does the work, downloaded from its makers' page on GitHub and checked before it is used: "
                              "Real-ESRGAN (github.com/xinntao/Real-ESRGAN, BSD 3-Clause, its ncnn program MIT).",
                              "Um programa gratuito faz o trabalho, baixado da página dos autores no GitHub e conferido antes do uso: "
                              "Real-ESRGAN (github.com/xinntao/Real-ESRGAN, BSD 3-Clause, o programa ncnn MIT)."),
#endif
                        w && !good ? UI_TR(" For the city also the model 4xNomosWebPhoto_esrgan by Philip Hofmann (github.com/Phhofm/models, CC BY 4.0).",
                                  " Para a cidade, também o modelo 4xNomosWebPhoto_esrgan, de Philip Hofmann (github.com/Phhofm/models, CC BY 4.0).") : "",
                        UI_TR(" The textures come from your own game files. Nothing is sent from this PC.",
                              " As texturas vêm dos seus próprios arquivos do jogo. Nada sai deste PC."));
    ImGui::PopFont();
    ImGui::PopTextWrapPos();
    ImGui::Dummy(ImVec2(0, 10 * s));
    ImGui::BeginDisabled(!room);
    if (ImGui::Button(!bytes ? mend ? UI_TR("Repair", "Reparar") : UI_TR("Make it", "Fazer") : mend ? UI_TR("Download and repair", "Baixar e reparar") : UI_TR("Download and make it", "Baixar e fazer"), ImVec2(320 * s, 44 * s))) {
        hdp_start(false);
        g_hdp_cursor = true;
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    const bool no = ImGui::Button(UI_TR("Not now", "Agora não"), ImVec2(220 * s, 44 * s));
    ImGui::SetItemDefaultFocus();  // (a button pressed twice must not start a download)
    if (no || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) ||
        ImGui::IsKeyPressed(ImGuiKey_Escape, false))
        ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
#else
    (void)s;
#endif
}
static void hdp_remove_question(float s) {
    if (!begin_question("##hdpackrm", s)) return;
    ImGui::PushTextWrapPos(0);
    ImGui::TextUnformatted(UI_TR("Remove the HD texture pack?", "Remover o pacote de texturas HD?"));
    ImGui::TextDisabled("%s", UI_TR("Deletes the textures made here (" HDP_DIR "). Packs you put in textures/hd yourself stay, and so does "
                                    "what was downloaded (" HDP_TOOLS "), for the next time.",
                                    "Apaga as texturas feitas aqui (" HDP_DIR "). Os pacotes que você mesmo pôs em textures/hd ficam, e o que "
                                    "foi baixado (" HDP_TOOLS ") também, para a próxima vez."));
    ImGui::PopTextWrapPos();
    ImGui::Dummy(ImVec2(0, 10 * s));
    if (ImGui::Button(UI_TR("Remove", "Remover"), ImVec2(220 * s, 44 * s))) {
        hdp_start(true);
        ImGui::CloseCurrentPopup();
    }
    ImGui::SameLine();
    const bool no = ImGui::Button(UI_TR("Cancel", "Cancelar"), ImVec2(220 * s, 44 * s));
    ImGui::SetItemDefaultFocus();
    if (no || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) ||
        ImGui::IsKeyPressed(ImGuiKey_Escape, false))
        ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
}

// Why it can't be made here and now (NULL: it can)
static const char *hdp_blocked(bool in_game) {
#ifdef _WIN32
    const bool here = !plat_wine_version();
#else
    const bool here = HDP_HERE;
#endif
    if (here) {
        if (in_game)
            return UI_TR("Only from the start screen: making it needs the whole graphics card, and so does the game. "
                         "Quit > Quit to Start Screen, then Settings > Advanced.",
                         "Só na tela inicial: fazer o pacote usa a placa de vídeo inteira, e o jogo também. "
                         "Sair > Sair para a tela inicial, depois Configurações > Avançado.");
        if (!check_copied_files(g_root).empty())
            return UI_TR("Set the game up first: the textures come from your game files.",
                         "Prepare o jogo primeiro: as texturas vêm dos seus arquivos do jogo.");
        return NULL;
    }
#ifdef _WIN32
    return UI_TR("Not under Wine or Proton: ZA Recomp's own Linux version can make it.",
                 "Não no Wine ou no Proton: a versão do ZA Recomp para Linux consegue fazer.");
#else
    return UI_TR("Only on Windows and Linux (x86-64) for now.", "Só no Windows e no Linux (x86-64) por enquanto.");
#endif
}

// menu.mm, the Video page under Textures: always these four rows (rows that come and go would move the others)
void hdpack_rows(bool in_game) {
    const bool busy = g_hdp_now != HDP_IDLE;
    if (!g_hdp_looked && !busy) hdp_look();
    HdpStatus st = hdp_status();
#if HDP_HERE
    static Uint64 next;
    if (st.err == HDE_BUSY && !busy && SDL_GetTicks() >= next) {  // (is the other program still at it?)
        next = SDL_GetTicks() + 2000;
        if (!HdpLock(1).used()) {
            pthread_mutex_lock(&g_hdp_lock);
            g_hdp.err = HDE_NONE;
            pthread_mutex_unlock(&g_hdp_lock);
        }
        hdp_look();  // (how far it is)
        st = hdp_status();
    }
#endif
    const char *no = hdp_blocked(in_game);
    const char *cost = UI_TR("\nCPU: none. GPU: low. Video memory: about 150 MB more for menus, portraits and icons, 350 MB for everything.",
                             "\nCPU: nenhum. GPU: baixo. Memória de vídeo: cerca de 150 MB a mais com menus, retratos e ícones, 350 MB com tudo.");
    const char *names[] = {UI_TR("Menus only", "Só os menus"), UI_TR("Everything", "Tudo")};
    std::string d = std::string(UI_TR("What the HD texture pack holds.\n\n"
                                      "Menus only: the portraits and icons too, clearly sharper on screens above 1080p. About 10 minutes, 2.4 GB.\n\n"
                                      "Everything: the city and the characters too, where the difference is small. 10 to 40 minutes (see HD pack quality), 8 GB.\n\n"
                                      "Changing this does not start anything.",
                                      "O que o pacote de texturas HD contém.\n\n"
                                      "Só os menus: também os retratos e ícones, bem mais nítidos em telas acima de 1080p. Cerca de 10 minutos, 2,4 GB.\n\n"
                                      "Tudo: também a cidade e os personagens, onde a diferença é pequena. De 10 a 40 minutos (veja Qualidade do pacote), 8 GB.\n\n"
                                      "Mudar isto não inicia nada.")) + cost;
    int w = g_hdp_want;
    if (no || busy) opt_disable_next();
    if (opt_choice(UI_TR("HD pack contents", "Conteúdo do pacote"), &w, names, 2, 0, d.c_str())) g_hdp_want = w;
    if (no) opt_note(no);

    const char *hows[] = {UI_TR("Great", "Ótima"), UI_TR("Good (faster)", "Boa (mais rápida)")};
    d = std::string(UI_TR("How the city in the HD pack is made. Only for a pack with everything: menus, portraits, icons and characters "
                          "look the same with both.\n\n"
                          "Great: stone, wood and soil get a finer grain. 30 to 40 minutes with a fast graphics card.\n\n"
                          "Good: the edges are as sharp and signs as clear, but stone, wood and plaster look softer up close. 10 to 15 minutes.\n\n"
                          "Great chosen after Good: what is made as Good is made again. Good chosen after Great: what is made as Great stays, only the "
                          "rest is made as Good. Changing this does not start anything.",
                          "Como a cidade do pacote HD é feita. Só para um pacote com tudo: menus, retratos, ícones e personagens "
                          "ficam iguais com as duas.\n\n"
                          "Ótima: pedra, madeira e terra ganham um grão mais fino. De 30 a 40 minutos com uma placa de vídeo rápida.\n\n"
                          "Boa: contornos e placas ficam igualmente nítidos, mas pedra, madeira e reboco ficam mais suaves de perto. De 10 a 15 minutos.\n\n"
                          "Ótima escolhida depois de Boa: o que foi feito como Boa é refeito. Boa escolhida depois de Ótima: o que foi feito como Ótima fica, só "
                          "o resto é feito como Boa. Mudar isto não inicia nada.")) + cost;
    int q = g_hdp_good;
    if (no || busy || !g_hdp_want) opt_disable_next();
    if (opt_choice(UI_TR("HD pack quality", "Qualidade do pacote"), &q, hows, 2, 0, d.c_str())) g_hdp_good = q;

    const HdpfPlan plan = hdpf_plan(st, g_hdp_want, g_hdp_good, hdp_lang());
    const bool have = plan.have, part = plan.part, redo = have && plan.redo;
    HdpStatus say = st;
    if (st.foreign && st.err != HDE_LEFT) say.err = HDE_FOREIGN;
    const std::string bad = busy ? "" : hdp_trouble(say);
    std::string value, label, note;
    char b[300];
    if (busy) label = g_hdp_now == HDP_REMOVE ? UI_TR("Make the HD pack", "Fazer o pacote HD") : UI_TR("Stop making the HD pack", "Parar de fazer o pacote HD"), value = hdp_doing(true);
    else if (redo) label = st.lower ? UI_TR("Make it again as Great", "Refazer como Ótima") : UI_TR("Make the city again", "Refazer a cidade"), value = UI_TR("Ready", "Pronto");
    else if (have && bad.empty()) label = UI_TR("Make the HD pack", "Fazer o pacote HD"), value = UI_TR("Ready", "Pronto");
    else if (plan.mend) label = UI_TR("Repair the HD pack", "Reparar o pacote HD"), value = UI_TR("Needed", "Necessário"), opt_warn_next();
    else if (part) snprintf(b, sizeof b, "%d%%", st.pct), label = UI_TR("Resume making the HD pack", "Continuar o pacote HD"), value = b;
    else snprintf(b, sizeof b, "%s", g_hdp_want ? "8 GB" : UI_TR("2.4 GB", "2,4 GB")), label = UI_TR("Make the HD pack", "Fazer o pacote HD"), value = b;
    if (!bad.empty()) value = say.err == HDE_BUSY ? UI_TR("In use", "Em uso") : say.err == HDE_LEFT ? UI_TR("Removed", "Removido") : UI_TR("Failed", "Falhou"), opt_warn_next();
    if (busy)
        d = UI_TR("Stops it. What is made stays, and it resumes from there the next time. Play stops it as well.",
                  "Para agora. O que já foi feito fica, e da próxima vez continua daí. Jogar também para.");
    else if (have && bad.empty() && !no) {
        snprintf(b, sizeof b, st.failed ? UI_TR("Ready: %lld textures. You see them when you press Play. %lld could not be made and stay the game's own.",
                                                "Pronto: %lld texturas. Elas aparecem quando você apertar Jogar. %lld não puderam ser feitas e continuam as do jogo.")
                                        : UI_TR("Ready: %lld textures. You see them when you press Play.",
                                                "Pronto: %lld texturas. Elas aparecem quando você apertar Jogar."), st.made, st.failed);
        d = b;
        if (g_hdp_want && g_hdp_good && !st.good)
            d += UI_TR(" The city in it is made in great quality, which stays.", " A cidade dele foi feita em qualidade ótima, que fica.");
        if (redo && st.lower)
            d += UI_TR(" This makes what was made in good quality, the city above all, again in great quality. Each texture stays until its "
                       "new one is there. You are asked first.",
                       " Isto refaz em qualidade ótima o que foi feito em qualidade boa, sobretudo a cidade. Cada textura fica até a nova estar "
                       "pronta. Antes, você confirma.");
        else if (redo) {
            snprintf(b, sizeof b, UI_TR(" %lld of the city were made with Real-ESRGAN's own model, because the city's could not be used. "
                                        "This makes them again if it can be now. You are asked first.",
                                        " %lld da cidade foram feitas com o modelo do próprio Real-ESRGAN, porque o da cidade não pôde ser usado. "
                                        "Isto refaz essas, se agora der. Antes, você confirma."), st.other);
            d += b;
        }
    } else if (plan.mend) {
        snprintf(b, sizeof b, UI_TR("An older version made %d small textures of the pack wrong, or they are missing. They are for the colours of the "
                                    "moves in battles and the rings on the map. This makes only these again, in about a minute. You are asked first.",
                                    "Uma versão anterior fez %d texturas pequenas do pacote erradas, ou elas faltam. São das cores dos golpes nas "
                                    "batalhas e dos anéis no mapa. Isto refaz só essas, em cerca de um minuto. Antes, você confirma."), st.wrong);
        d = b;
    } else {
        snprintf(b, sizeof b, UI_TR("Makes the pack on this PC, from your own game files: %s with a fast graphics card. You are asked first.",
                                    "Faz o pacote neste PC, com seus próprios arquivos do jogo: %s com uma placa de vídeo rápida. Antes, você confirma."), hdp_time(g_hdp_want, g_hdp_good));
        d = b;
        if (plan.redo)
            d += UI_TR(" It resumes from what is made already, but what was made in good quality is made again in great quality.",
                       " Continua do que já foi feito, mas o que foi feito em qualidade boa é refeito em qualidade ótima.");
        else if (part) d += UI_TR(" What is made already stays: it resumes from there.", " O que já foi feito fica: continua daí.");
    }
    d += cost;
    if (no || st.foreign || g_hdp_now == HDP_REMOVE || (have && !redo && !busy && bad.empty())) opt_disable_next();
    // (a row is known by its label: when that changes, the cursor would be on no row, and what is being done not be shown)
    static std::string last;
    static bool on;
    if (label != last && (on || g_hdp_cursor)) opt_focus_row(opt_row_count());
    if (label != last) g_hdp_cursor = false;
    last = label;
    static bool ask, ask_rm;
    if (opt_action(label.c_str(), value.c_str(), d.c_str())) {
        if (busy) g_hdp_stop = true;
        else {
            ask = true;
            if (plan.mend) g_hdp_run = {st.what == 1, !st.great, false, st.langs};
            else g_hdp_run = {g_hdp_want == 1, g_hdp_good == 1, plan.redo, hdp_lang()};
        }
    }
    on = opt_focused_row() == opt_row_count() - 1;
    if (busy) note = hdp_doing(false) + (st.plain ? UI_TR(" The city's own model could not be downloaded, so Real-ESRGAN's is used.",
                                                          " O modelo da cidade não pôde ser baixado, então é usado o do Real-ESRGAN.") : "");
    else if (!bad.empty()) note = bad;
    else if (no) note = no;
    opt_note(note.c_str());

    if (no || busy || !st.ours) opt_disable_next();
    if (opt_action(UI_TR("Remove the HD pack", "Remover o pacote HD"), "",
                   UI_TR("Deletes the pack made here (" HDP_DIR ") and frees its space. Packs you put in textures/hd yourself stay.\n"
                         "CPU: none. GPU: none. Video memory: as without a pack.",
                         "Apaga o pacote feito aqui (" HDP_DIR ") e libera o espaço. Os pacotes que você mesmo pôs em textures/hd ficam.\n"
                         "CPU: nenhum. GPU: nenhum. Memória de vídeo: como sem pacote."))) ask_rm = true;
    if (no && !in_game) opt_note(no);
    if (in_game) return;  // (the questions are the start screen's)
    const ImVec2 ds = ImGui::GetIO().DisplaySize;
    const float s = menu_page_scale(ds.x, ds.y) * 1.5f;  // (as the start screen's own questions, and the page's text around it)
    if (ask) ImGui::OpenPopup("##hdpack"), ask = false;
    if (ask_rm) ImGui::OpenPopup("##hdpackrm"), ask_rm = false;
    hdp_question(s);
    hdp_remove_question(s);
}

// The start screen, each frame and before Play
static void hdp_frame(void) {
    if (!g_hdp_finished.exchange(false)) return;
    if (!g_settings.tex_hd) g_settings.tex_hd = true;  // (asked for: so it is seen)
    settings_save();
}
