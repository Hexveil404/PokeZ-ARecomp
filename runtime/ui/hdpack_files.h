// Which files in textures/hd/made the pack maker wrote (tools/za/hd_pack.py made_by() and older(): both must agree), and
// their removal. Included by launcher_hdpack.h; tested by tools/test_hd_pack.py. A player can put textures of their own
// there, under the same names, and those are neither replaced nor deleted:
// - Ours have "ZA Recomp HD pack" in the header's unused bytes. A file another program saved doesn't.
// - Versions before that wrote no mark. Theirs have the header they wrote, each byte of it (texconv's is another one, but
//   some program's may be the same), and a time between .recipe, written before the first of them, and .made or .models,
//   written after the last. Which ones is written down once (.older: "<hash> <time>"), before those three files change.
// - A file with nothing in it but zeros (the power went off while it was written) is nobody's.
// What is in doubt stays.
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
