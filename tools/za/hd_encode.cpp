// The block compressor of tools/za/hd_pack.py where there is no texconv (Linux, macOS: Microsoft's is a Windows program
// built on WIC and Direct3D). Run the same way, with the part of texconv's command line hd_pack.py uses:
//   hd_encode [-nologo] [-y] [-dx10] -m <0|1> -f <BCn_UNORM[_SRGB]> -o <folder> -flist <file> [-bc q]
// -bc q: quick BC7: mode 6 alone, but for blocks with alpha 5 and 7 too, as 6 has one set of steps for colour and alpha
// together (hd_pack.py --quality good).
// Reads uncompressed RGBA8 .dds files with a DX10 header (DXGI 28 / 29), one name a line in the list, and writes
// <folder>/<name>.dds with every level (-m 0) or the top one (-m 1). The compressors are Rich Geldreich's rgbcx (BC1 to
// BC5) and bc7enc (BC7): third_party/bc7enc. A name with a problem is said and skipped, as texconv does, and hd_pack.py
// goes by the files that are there. Levels are averaged in linear light for the _SRGB formats, alpha as it is.
// LARECOMP_HD_ENCODE_THREADS=<n>: so many threads (default: every one of the CPU's).
// tools/za/dist-linux.sh builds it into the release's zaprompts; from the sources hd_pack.py does, into build/hd/.
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

#include "../../third_party/bc7enc/bc7enc.h"
#include "../../third_party/bc7enc/rgbcx.h"

typedef std::vector<uint8_t> Bytes;
struct Format { const char *name; uint32_t dxgi; int bc; bool srgb; };
static const Format k_formats[] = {
    {"BC1_UNORM", 71, 1, false}, {"BC1_UNORM_SRGB", 72, 1, true}, {"BC3_UNORM", 77, 3, false}, {"BC3_UNORM_SRGB", 78, 3, true},
    {"BC4_UNORM", 80, 4, false}, {"BC5_UNORM", 83, 5, false},     {"BC7_UNORM", 98, 7, false}, {"BC7_UNORM_SRGB", 99, 7, true},
};
static int g_threads = 1;

template <class F> static void parallel(uint32_t n, F f) {  // f(i) for 0..n-1, on all threads
    std::atomic<uint32_t> next{0};
    auto go = [&] { for (uint32_t i; (i = next++) < n;) f(i); };
    std::vector<std::thread> ts;
    for (int i = 1; i < g_threads && (uint32_t)i < n; i++) ts.emplace_back(go);
    go();
    for (auto &t : ts) t.join();
}

static bc7enc_compress_block_params g_bc7;

static void block(const Format &f, const uint8_t px[64], uint8_t *out) {
    // (rgbcx's level 18 is its slowest: a pack is made once, and BC1 is the format that loses most)
    switch (f.bc) {
    // (BC1 has no holes here: hd_pack.py plan() gives cut-outs BC7. No 3-colour blocks with "transparent" black either)
    case 1: rgbcx::encode_bc1(rgbcx::MAX_LEVEL, out, px, true, false); break;
    case 3: rgbcx::encode_bc3_hq(rgbcx::MAX_LEVEL, out, px); break;
    case 4: rgbcx::encode_bc4_hq(out, px); break;
    case 5: rgbcx::encode_bc5_hq(out, px); break;
    default: bc7enc_compress_block(out, px, &g_bc7);
    }
}

static void compress(const Format &f, const Bytes &a, uint32_t w, uint32_t h, Bytes &out) {
    const uint32_t bw = (w + 3) / 4, bh = (h + 3) / 4, size = f.bc == 1 || f.bc == 4 ? 8 : 16;
    const size_t at = out.size();
    out.resize(at + (size_t)bw * bh * size);
    uint8_t *dst = out.data() + at;
    parallel(bh, [&](uint32_t by) {
        uint8_t px[64];
        for (uint32_t bx = 0; bx < bw; bx++) {
            for (uint32_t i = 0; i < 16; i++) {  // (past the edge of a small level: its last texel again)
                uint32_t x = std::min(bx * 4 + i % 4, w - 1), y = std::min(by * 4 + i / 4, h - 1);
                memcpy(px + i * 4, &a[((size_t)y * w + x) * 4], 4);
            }
            block(f, px, dst + ((size_t)by * bw + bx) * size);
        }
    });
}

static float g_linear[256];
static uint8_t to_srgb(float v) {
    v = v <= 0.0031308f ? v * 12.92f : 1.055f * std::pow(v, 1 / 2.4f) - 0.055f;
    return (uint8_t)std::min(std::max(v * 255 + 0.5f, 0.0f), 255.0f);
}

// The next level: each texel the average of what it covers (of an odd side, 2 and a bit texels, by how much of each)
static Bytes half(const Bytes &a, uint32_t w, uint32_t h, bool srgb) {
    const uint32_t nw = std::max(w / 2, 1u), nh = std::max(h / 2, 1u);
    Bytes out((size_t)nw * nh * 4);
    const float sx = (float)w / nw, sy = (float)h / nh;
    parallel(nh, [&](uint32_t y) {
        for (uint32_t x = 0; x < nw; x++) {
            float s[4] = {0, 0, 0, 0}, all = 0;
            const float x0 = x * sx, x1 = x0 + sx, y0 = y * sy, y1 = y0 + sy;
            for (uint32_t j = (uint32_t)y0; j < h && j < y1; j++)
                for (uint32_t i = (uint32_t)x0; i < w && i < x1; i++) {
                    float k = (std::min(x1, i + 1.0f) - std::max(x0, (float)i)) * (std::min(y1, j + 1.0f) - std::max(y0, (float)j));
                    if (k <= 0) continue;
                    const uint8_t *p = &a[((size_t)j * w + i) * 4];
                    for (int c = 0; c < 4; c++) s[c] += k * (srgb && c < 3 ? g_linear[p[c]] : p[c]);
                    all += k;
                }
            for (int c = 0; c < 4; c++)
                out[((size_t)y * nw + x) * 4 + c] = srgb && c < 3 ? to_srgb(s[c] / all) : (uint8_t)(s[c] / all + 0.5f);
        }
    });
    return out;
}

static uint32_t u32(const Bytes &d, size_t at) { uint32_t v; memcpy(&v, &d[at], 4); return v; }

static std::string convert(const std::string &path, const std::string &dst, const Format &f, bool all_levels) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return "can't be opened";
    Bytes d((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (d.size() < 148 || memcmp(d.data(), "DDS ", 4) || memcmp(&d[84], "DX10", 4)) return "is no .dds file with a DX10 header";
    uint32_t h = u32(d, 12), w = u32(d, 16), dxgi = u32(d, 128), n = 1;
    if ((dxgi != 28 && dxgi != 29) || !w || !h || w > 16384 || h > 16384 || d.size() < 148 + (size_t)w * h * 4)
        return "is no whole RGBA8 picture";
    Bytes a(d.begin() + 148, d.begin() + 148 + (size_t)w * h * 4), out(148);
    compress(f, a, w, h, out);
    const uint32_t top = (uint32_t)(out.size() - 148);
    if (all_levels)
        for (uint32_t lw = w, lh = h; lw > 1 || lh > 1; n++) {
            a = half(a, lw, lh, f.srgb);
            lw = std::max(lw / 2, 1u), lh = std::max(lh / 2, 1u);
            compress(f, a, lw, lh, out);
        }
    const uint32_t head[] = {124, 0xA1007, h, w, top, 1, n}, pf[] = {32, 4};
    const uint32_t caps = 0x1000 | (n > 1 ? 0x400008 : 0), dx10[] = {f.dxgi, 3, 0, 1, 0};
    memset(out.data(), 0, 148);
    memcpy(&out[0], "DDS ", 4), memcpy(&out[4], head, sizeof head), memcpy(&out[76], pf, sizeof pf), memcpy(&out[84], "DX10", 4);
    memcpy(&out[108], &caps, 4), memcpy(&out[128], dx10, sizeof dx10);
    std::ofstream o(dst, std::ios::binary);
    o.write((const char *)out.data(), (std::streamsize)out.size());
    o.close();
    if (o) return "";
    remove(dst.c_str());  // (the disk is full: no half file)
    return "can't be written to " + dst;
}

int main(int argc, char **argv) {
    const char *list = nullptr, *folder = nullptr;
    const Format *f = nullptr;
    int levels = 0, bad = 0;
    bool quick = false;
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        if (a == "-nologo" || a == "-y" || a == "-dx10") continue;
        const char *v = i + 1 < argc ? argv[++i] : nullptr;
        if (v && a == "-m") levels = atoi(v);
        else if (v && a == "-o") folder = v;
        else if (v && a == "-flist") list = v;
        else if (v && a == "-bc" && !strcmp(v, "q")) quick = true;
        else if (v && a == "-f") {
            for (auto &k : k_formats) if (!strcmp(k.name, v)) f = &k;
            if (!f) { printf("hd_encode: no format %s\n", v); return 1; }
        } else { printf("hd_encode: what is %s?\n", a.c_str()); return 1; }
    }
    if (!f || !folder || !list) { printf("hd_encode -m 0|1 -f <format> -o <folder> -flist <file>\n"); return 1; }
    const char *t = getenv("LARECOMP_HD_ENCODE_THREADS");
    g_threads = std::max(1, t && *t ? atoi(t) : (int)std::thread::hardware_concurrency());
    for (int i = 0; i < 256; i++) g_linear[i] = i <= 10 ? i / 255.0f / 12.92f : std::pow((i / 255.0f + 0.055f) / 1.055f, 2.4f);
    rgbcx::init();
    bc7enc_compress_block_init();
    bc7enc_compress_block_params_init(&g_bc7);
    bc7enc_compress_block_params_init_linear_weights(&g_bc7);  // (as texconv: every channel counts alike)
    g_bc7.m_uber_level = 1;
    if (quick) g_bc7.m_max_partitions = 0;  // (no mode 1, which is most of the time. m_mode_mask stays: 5 and 7 are for alpha)
    std::ifstream in(list);
    for (std::string l; std::getline(in, l);) {
        if (!l.empty() && l.back() == '\r') l.pop_back();
        if (l.empty()) continue;
        std::string why = convert(l, std::string(folder) + "/" + l.substr(l.find_last_of('/') + 1), *f, levels == 0);
        if (!why.empty()) printf("%s %s\n", l.c_str(), why.c_str()), bad = 1;
    }
    return bad;
}
