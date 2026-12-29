// Which files in textures/hd/made the pack maker wrote (tools/za/hd_pack.py made_by() and older(): both must agree), and
// their removal. Included by launcher_hdpack.h; tested by tools/test_hd_pack.py. A player can put textures of their own
// there, under the same names, and those are neither replaced nor deleted:
// - Ours have "ZA Recomp HD pack" in the header's unused bytes. A file another program saved doesn't.
// - Versions before that wrote no mark. Theirs have the header they wrote, each byte of it (texconv's is another one, but
//   some program's may be the same), and a time between .recipe, written before the first of them, and .made or .models,
//   written after the last. Which ones is written down once (.older: "<hash> <time>"), before those three files change.
// - A file with nothing in it but zeros (the power went off while it was written) is nobody's.
// What is in doubt stays.
// And what the pack there is, and what the start screen offers to do with it (hdpf_look, hdpf_plan).
#pragma once
#include <sys/stat.h>
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <map>
#include <string>
#include <vector>

#define HDPF_MARK "ZA Recomp HD pack"
enum { HDPF_OTHER, HDPF_OURS, HDPF_OLDER };

static long long hdpf_time(const std::string &path) {  // (-1: not there)
    struct stat st;
    return stat(path.c_str(), &st) ? -1 : (long long)st.st_mtime;
}
static int hdpf_made_by(const std::string &path) {
    unsigned char h[148] = {};
    FILE *f = fopen(path.c_str(), "rb");
    if (!f) return HDPF_OTHER;
    const size_t n = fread(h, 1, sizeof h, f);
    const bool bad = ferror(f);
    fclose(f);
    if (bad) return HDPF_OTHER;
    if (std::all_of(h, h + n, [](unsigned char c) { return !c; })) return HDPF_OURS;
    if (n != sizeof h) return HDPF_OTHER;
    if (!memcmp(h, "DDS ", 4) && !memcmp(h + 32, HDPF_MARK, sizeof HDPF_MARK - 1)) return HDPF_OURS;
    uint32_t v[37], w[37] = {};
    memcpy(v, h, sizeof v);
    static const uint32_t formats[] = {71, 72, 77, 78, 80, 83, 98, 99};  // (hd_pack.py DXGI_NAME)
    const uint32_t dxgi = v[32], block = dxgi == 71 || dxgi == 72 || dxgi == 80 ? 8 : 16;
    if (std::find(std::begin(formats), std::end(formats), dxgi) == std::end(formats)) return HDPF_OTHER;
    memcpy(&w[0], "DDS ", 4), memcpy(&w[21], "DX10", 4);
    w[1] = 124, w[2] = 0xA1007, w[3] = v[3], w[4] = v[4], w[5] = (v[3] + 3) / 4 * ((v[4] + 3) / 4) * block, w[7] = v[7];
    w[19] = 32, w[20] = 4, w[27] = 0x1000 | (v[7] > 1 ? 0x400008 : 0), w[32] = dxgi, w[33] = 3, w[35] = 1;
    return memcmp(v, w, sizeof v) ? HDPF_OTHER : HDPF_OLDER;
}
static bool hdpf_hash(const std::string &name, const char *ext) {  // 0123456789abcdef<ext>
    return strspn(name.c_str(), "0123456789abcdef") == 16 && name.substr(16) == ext;
}
static std::vector<std::string> hdpf_list(const std::string &dir, std::error_code &ec) {
    std::vector<std::string> out;
    for (auto it = std::filesystem::directory_iterator(std::filesystem::path(dir), ec); !ec && it != std::filesystem::directory_iterator(); it.increment(ec)) {
        const auto n = it->path().filename().u8string();
        out.push_back(std::string(n.begin(), n.end()));
    }
    return out;
}
static std::map<std::string, long long> hdpf_older(const std::string &dir) {
    std::map<std::string, long long> got;
    if (FILE *f = fopen((dir + "/.older").c_str(), "rb")) {
        char h[17];
        long long t;
        while (fscanf(f, "%16s %lld", h, &t) == 2) got[h] = t;
        fclose(f);
        return got;
    }
    const long long lo = hdpf_time(dir + "/.recipe"), hi = std::max(hdpf_time(dir + "/.made"), hdpf_time(dir + "/.models"));
    std::error_code ec;
    if (lo >= 0 && hi >= 0)
        for (auto &n : hdpf_list(dir, ec)) {
            const long long t = hdpf_hash(n, ".dds") ? hdpf_time(dir + "/" + n) : -1;
            if (t >= lo - 60 && t <= hi + 60 && hdpf_made_by(dir + "/" + n) == HDPF_OLDER) got[n.substr(0, 16)] = t;
        }
    const std::string part = dir + "/.older.part";
    if (FILE *f = ec ? NULL : fopen(part.c_str(), "wb")) {
        for (auto &e : got) fprintf(f, "%s %lld\n", e.first.c_str(), e.second);
        const bool ok = !ferror(f);
        if (fclose(f) || !ok || rename(part.c_str(), (dir + "/.older").c_str())) remove(part.c_str());
    }
    return got;
}

struct HdpfRemoved { bool ok, stopped; long long left; };  // left: textures that stay, as they are not ours or that isn't certain
// The mark goes last: what was cut short can go on
static HdpfRemoved hdpf_remove(const std::string &dir, const std::function<bool()> &stop) {
    if (hdpf_time(dir + "/.recipe") < 0) return {false, false, 0};
    const auto older = hdpf_older(dir);
    std::error_code ec;
    std::vector<std::string> ours;
    long long left = 0;
    for (auto &n : hdpf_list(dir, ec)) {
        if (stop()) return {false, true, 0};
        const std::string p = dir + "/" + n;
        const bool part = n[0] == '.' && hdpf_hash(n.substr(1), ".part"), dds = hdpf_hash(n, ".dds");
        const int by = dds || hdpf_hash(n, ".dds.part") ? hdpf_made_by(p) : HDPF_OTHER;
        const auto o = by == HDPF_OLDER && dds ? older.find(n.substr(0, 16)) : older.end();
        if (part || by == HDPF_OURS || (o != older.end() && llabs(o->second - hdpf_time(p)) <= 2)) { ours.push_back(p); continue; }
        std::string x = n.size() > 4 ? n.substr(n.size() - 4) : "";
        for (char &c : x) c = c >= 'A' && c <= 'Z' ? c + 32 : c;
        left += x == ".dds" || x == ".png";
    }
    bool ok = !ec;
    remove((dir + "/.made").c_str());  // (not finished any more)
    for (auto &p : ours) {
        if (stop()) return {false, true, 0};
        ok = !remove(p.c_str()) && ok;
    }
    if (!ok) return {false, false, left};
    for (const char *n : {"/.made.part", "/.models", "/.older.part", "/.older", "/.recipe.part"}) remove((dir + n).c_str());
    if (remove((dir + "/.recipe").c_str())) return {false, false, left};
    std::filesystem::remove(std::filesystem::path(dir), ec);  // (not when something else is in it)
    return {true, false, left};
}

// What was made (.models: "<hash> <model>", with "/good" after it for what only --quality good makes so; a texture's last
// line counts): hash -> as good?
static std::map<std::string, bool> hdpf_models(const std::string &dir) {
    std::map<std::string, bool> good;
    if (FILE *f = fopen((dir + "/.models").c_str(), "rb")) {
        char line[256], h[17], how[200];
        while (fgets(line, sizeof line, f))
            if (sscanf(line, "%16s %199s", h, how) == 2) {
                const size_t n = strlen(how);
                good[h] = n > 5 && !strcmp(how + n - 5, "/good");
            }
        fclose(f);
    }
    return good;
}

// Is a texture there as only --quality good makes it? Asked of the files, as .made only knows the last run: that may have
// been one of the menus alone
static bool hdpf_lower(const std::string &dir, const std::map<std::string, bool> &good) {
    for (auto &e : good)  // (not one that is gone, or that a player has replaced: it is never made again)
        if (e.second && hdpf_made_by(dir + "/" + e.first + ".dds") == HDPF_OURS) return true;
    return false;
}

struct HdpfPack {
    bool ours = false;   // the folder has our mark (.recipe)
    bool good = false;   // it was begun, or gone on with, as "good" (else "great")
    bool lower = false;  // hdpf_lower
    bool ready = false;  // a run finished (.made). It made so many textures, of what (0 menus, 1 everything), in which languages
    bool great = false;  // that run was one as "great"
    int wrong = 0;       // it isn't ready, but only for so many textures (hdpf_wrong)
    long long made = 0, failed = 0, other = 0;  // (other: made with another model than that run wanted)
    int what = 0;
    std::string langs;
};
// Four textures that are the same picture in both channels (hd_pack.py SAME). In the packs made up to v0.1.34 the first one
// is filled where it should be black: every move in the battle panel was blue, and the rings on the map had a haze (#498).
// -> how many of them a finished pack has wrong, or lost (players were told to delete the first): "Repair the HD pack" makes
// these again, as every run does. Only these are asked for: other textures can be missing for good, those of another
// language for one, and it would ask for ever
static int hdpf_wrong(const std::string &dir, const std::map<std::string, bool> &models) {
    int wrong = 0;
    for (const char *h : {"4d6b3546ad6582bd", "2e75f97eab3e2518", "0b8f9b8da3d63f0c", "84d75585c61ef6f0"}) {
        const std::string p = dir + "/" + h + ".dds";
        const long long t = hdpf_time(p);
        if (t < 0) { wrong += models.empty() || models.count(h); continue; }  // (.models: a version before it has none)
        const int by = hdpf_made_by(p);
        if (by == HDPF_OTHER) continue;  // (a player's own)
        if (by == HDPF_OLDER) {
            const auto older = hdpf_older(dir);
            const auto o = older.find(h);
            if (o == older.end() || llabs(o->second - t) > 2) continue;
        }
        unsigned char b[148];
        FILE *f = fopen(p.c_str(), "rb");
        if (!f) continue;
        bool same = fread(b, 1, sizeof b, f) != sizeof b || b[128] != 83;  // (its DXGI format: BC5, or it isn't one of these)
        if (!same)
            for (same = true; same && fread(b, 1, 16, f) == 16;) same = !memcmp(b, b + 8, 8);
        fclose(f);
        wrong += !same;
    }
    return wrong;
}

static HdpfPack hdpf_look(const std::string &dir, const char *revision, bool parts) {  // (parts: one of --sample counts too)
    HdpfPack p;
    if (FILE *f = fopen((dir + "/.recipe").c_str(), "rb")) {  // (["hd2", {...}], or with a third: "good")
        char r[4096];
        r[fread(r, 1, sizeof r - 1, f)] = 0;
        p.ours = true, p.good = strstr(r, "}, \"good\"]") != NULL;
        fclose(f);
    }
    const auto models = hdpf_models(dir);
    if (p.ours) p.lower = hdpf_lower(dir, models);
    if (FILE *f = fopen((dir + "/.made").c_str(), "rb")) {
        char rev[16] = "", what[16] = "", langs[64] = "", quality[16] = "great";  // (versions before "good" don't say)
        long long size, made = 0, failed = 0, other = 0;
        if (fscanf(f, "%lld %15s %lld %lld %15s %63s %lld %15s", &size, rev, &made, &failed, what, langs, &other, quality) >= 6 &&
            !strcmp(rev, revision) && made && made >= failed &&  // (a run with most of them failed once counted as finished; as hd_pack.py mostly())
            (!strcmp(what, "ui") || !strcmp(what, "all") || (!strcmp(what, "part") && parts)))  // (a part made by hand isn't a whole one)
            p.ready = true, p.made = made, p.failed = failed, p.other = other, p.what = !strcmp(what, "all"), p.langs = langs, p.great = !strcmp(quality, "great");
        fclose(f);
    }
    if (p.ready && p.ours) p.wrong = hdpf_wrong(dir, models), p.ready = !p.wrong;
    return p;
}

// GB still to be written for a pack of <whole> GB (in English), when the textures there take <have>. As hd_pack.py counts it
// (make()): one made again takes the place of the one there. Each other language's lettering is up to 0.23 GB more, and
// what is there of a third one is not a part of this pack
static double hdpf_left(const HdpfPack &p, double whole, double have, const char *lang) {
    const auto more = [](const std::string &l) { return l == "eng" || l == "-" || l.empty() ? 0 : 0.25; };
    double left = whole + more(lang) - have;
    for (size_t i = 0; i < p.langs.size(); i = p.langs.find(',', i) == std::string::npos ? p.langs.size() : p.langs.find(',', i) + 1) {
        const std::string l = p.langs.substr(i, p.langs.find(',', i) - i);
        if (l != lang) left += more(l);
    }
    // (.made names the last run's languages only: with more there, what is missing is still all of this one's)
    return std::max(left, (p.ready || p.wrong) && !strstr(p.langs.c_str(), lang) ? more(lang) : 0.1);
}

struct HdpfPlan {
    bool have;  // all that is asked for is there
    bool part;  // begun and not finished
    bool redo;  // hd_pack.py --redo: some of what is there is made again, better
    bool mend;  // part, and all that is left to make is HdpfPack.wrong: a run for what the pack was made for, not for the choice
};
static HdpfPlan hdpf_plan(const HdpfPack &p, bool all, bool good, const char *lang) {
    // (a pack of everything holds the menus as well; another game language has other lettering)
    const bool whole = (p.ready || p.wrong) && p.what >= all && strstr(p.langs.c_str(), lang);
    // A run for just this, as "great", counted what it left in lower quality. (The files alone would ask for ever: those of
    // another game language stay as they are.) After any other run the files say it
    const bool redo = all && !good && (whole && p.great ? p.other > 0 : p.lower), mend = whole && p.wrong;
    return {whole && !mend, mend || (!p.ready && !p.wrong && p.ours), redo && !mend, mend};  // (redo: asked for after it)
}
