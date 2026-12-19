// The game-code builder's cache: receipts validate completed objects; an OS lock keeps builders apart.
// Generated source and logs survive interruption, but are removed after successful publication.
#include "build_cache.h"
#include "cache_sha256.h"
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include <stdexcept>
#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif
namespace fs = std::filesystem;
struct BuildCache {
    fs::path root;
#ifdef _WIN32
    HANDLE handle = INVALID_HANDLE_VALUE;
    ~BuildCache() {
        if (handle != INVALID_HANDLE_VALUE)
            CloseHandle(handle);
    }
#else
    int handle = -1;
    ~BuildCache() {
        if (handle >= 0) {
            flock(handle, LOCK_UN);
            close(handle);
        }
    }
#endif
};
namespace {
void need(bool ok, const char *why) {
    if (!ok)
        throw std::runtime_error(why);
}
void error(char *out, size_t cap, const std::exception &e) {
    if (cap)
        snprintf(out, cap, "%s", e.what());
}
bool is_link(const fs::path &p) {
#ifdef _WIN32
    // Cloud placeholders also have REPARSE_POINT: only symlinks and junctions redirect the path.
    WIN32_FIND_DATAW data;
    HANDLE find = FindFirstFileW(p.c_str(), &data);
    if (find == INVALID_HANDLE_VALUE) return false;
    FindClose(find);
    return (data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) &&
           (data.dwReserved0 == IO_REPARSE_TAG_SYMLINK || data.dwReserved0 == IO_REPARSE_TAG_MOUNT_POINT);
#else
    return fs::is_symlink(fs::symlink_status(p));
#endif
}
void plain(const fs::path &p) {
    fs::path part;
    bool inside = false;
    for (const auto &c : fs::absolute(p)) {
        part /= c;
        if (c == ".gamebuild") inside = true;
        if (inside) need(!is_link(part), "The build cache cannot contain symlinks or junctions.");
    }
    if (!inside) need(!is_link(p), "Build files cannot be symlinks or junctions.");
}
void plain_tree(const fs::path &p) {
    plain(p);
    for (auto it = fs::recursive_directory_iterator(p); it != fs::recursive_directory_iterator(); ++it)
        need(it.depth() < 32 && !is_link(it->path()), "Unsafe build cache entry.");
}
std::string digest(const fs::path &p) {
    plain(p);
    need(fs::is_regular_file(p), "A build input is missing.");
    // (#409: right after the import, exefs/main could be there and still not open - an antivirus scanning the new
    // file holds it for a moment - and the build stopped at once with no name. A few tries over 5 s, then the file's
    // name and the system's reason)
    std::ifstream f;
    for (int attempt = 0;; attempt++) {
        f.open(p, std::ios::binary);
        if (f) break;
        std::string reason;
#ifdef _WIN32
        HANDLE h = CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                               OPEN_EXISTING, 0, NULL);
        DWORD err = h == INVALID_HANDLE_VALUE ? GetLastError() : 0;
        if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
        wchar_t wmsg[256] = L"";
        char msg[768] = "";
        if (err && FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, NULL, err, 0, wmsg, 256, NULL))
            WideCharToMultiByte(CP_UTF8, 0, wmsg, -1, msg, sizeof msg, NULL, NULL);
        for (size_t k = strlen(msg); k && (msg[k - 1] == '\n' || msg[k - 1] == '\r' || msg[k - 1] == '.'); ) msg[--k] = 0;
        reason = err ? "Windows error " + std::to_string(err) + ": " + msg : "it opens now, but didn't a moment ago";
#else
        int e = errno;
        reason = e ? strerror(e) : "unknown reason";
#endif
        if (attempt >= 9) {
            fprintf(stderr, "[gamebuild] can't read %s (%s)\n", p.u8string().c_str(), reason.c_str());
            throw std::runtime_error("Cannot read a build input: " + p.filename().u8string() + " (" + reason +
                                     "). An antivirus may be holding it: allow the ZA Recomp folder, then retry.");
        }
        f.clear();
#ifdef _WIN32
        Sleep(500);
#else
        usleep(500000);
#endif
    }
    CacheSha256 hash;
    char block[65536];
    while (f.read(block, sizeof block) || f.gcount())
        hash.add(block, (size_t)f.gcount());
    need(f.eof(), "Cannot finish reading a build input.");
    return hash.finish();
}
std::string read(const fs::path &p, uintmax_t limit = 1 << 20) {
    plain(p);
    need(fs::file_size(p) <= limit, "Invalid build cache record.");
    std::ifstream f(p, std::ios::binary);
    need(bool(f), "Cannot read the build cache.");
    return {std::istreambuf_iterator<char>(f), {}};
}
void replace(const fs::path &from, const fs::path &to) {
    plain(from);
    plain(to);
#ifdef _WIN32
    // (#328: the old lasgame.dll still open - a game process left running, an antivirus scanning it - and every build
    // ended in "Cannot replace a build file" after 10 minutes of compiling. A file in use can't be overwritten but can
    // be renamed: a few tries first (a scan lets go), then the old one is moved aside as <name>.old-<n>, removed by
    // the next build once nothing holds it)
    DWORD err = 0;
    for (int attempt = 0; attempt < 6; attempt++) {
        if (MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return;
        err = GetLastError();
        if (err != ERROR_ACCESS_DENIED && err != ERROR_SHARING_VIOLATION && err != ERROR_LOCK_VIOLATION) break;
        if (attempt >= 2 && fs::exists(to)) {
            auto aside = to;
            aside += ".old-" + std::to_string(GetTickCount64());
            if (MoveFileExW(to.c_str(), aside.c_str(), 0))
                fprintf(stderr, "[gamebuild] %s was in use (error %lu): moved aside\n", to.filename().u8string().c_str(),
                        err);
        }
        Sleep(500u << (attempt < 3 ? attempt : 3));
    }
    char msg[200];
    snprintf(msg, sizeof msg, "Cannot replace a build file (%s, Windows error %lu: is another ZA Recomp window still "
             "open?).", to.filename().u8string().c_str(), err);
    throw std::runtime_error(msg);
#else
    fs::rename(from, to);
#endif
}
void write(const fs::path &p, const std::string &data) {
    plain(p);
    auto tmp = p;
    tmp += ".writing";
    plain(tmp);
    std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
    f << data;
    f.close();
    need(bool(f), "Cannot write a build cache record.");
    replace(tmp, p);
}
bool valid_stem(const std::string &s) {
    return !s.empty() && s.size() < 64 &&
           s.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_") == std::string::npos;
}
std::string generation(BuildCache *c, const char *module, int chunks) {
    need((!strcmp(module, "main") || !strcmp(module, "sdk")) && chunks > 0 && chunks <= 10000,
         "Invalid generated module.");
    std::ostringstream out;
    out << "LASGEN1\n" << chunks << '\n';
    for (int i = 0; i <= chunks; ++i) {
        char name[80];
        if (i == chunks)
            snprintf(name, sizeof name, "%s_table.c", module);
        else
            snprintf(name, sizeof name, "%s_%03d.c", module, i);
        out << name << ' ' << digest(c->root / module / name) << '\n';
    }
    return out.str();
}
std::unique_ptr<BuildCache> acquire(const char *game_dir) {
    auto c = std::make_unique<BuildCache>();
    // The selected game folder may live below /home's symlink or a Windows junction.
    c->root = fs::weakly_canonical(fs::absolute(fs::u8path(game_dir))) / ".gamebuild";
    plain(c->root);
    fs::create_directories(c->root);
    // Keep the lock file in place: unlinking it would let a second builder lock a different file.
    // Closing the OS handle releases ownership even when the application exits during a build.
    auto lock = c->root / ".lock";
    plain(lock);
#ifdef _WIN32
    c->handle =
        CreateFileW(lock.c_str(), GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    need(c->handle != INVALID_HANDLE_VALUE, "This game folder is already being compiled by another process.");
#else
    c->handle = open(lock.c_str(), O_CREAT | O_RDWR, 0600);
    need(c->handle >= 0 && flock(c->handle, LOCK_EX | LOCK_NB) == 0,
         "This game folder is already being compiled by another process.");
#endif
    plain_tree(c->root);
    return c;
}
bool library_name(const std::string &s) {
    return s == "lasgame.dll" || s == "lasgame.so" || s == "lasgame.dylib";
}
void recover(BuildCache *c) {
    // The library and its ID cannot be replaced together. A remaining journal means restore the old pair
    // before a retry or cleanup can discard the backups; repeatable recovery also survives another exit.
    auto journal = c->root / "install-journal";
    if (!fs::exists(journal))
        return;
    std::istringstream in(read(journal, 256));
    std::string magic, name;
    int had_lib, had_id;
    need(bool(in >> magic >> name >> had_lib >> had_id) && magic == "LASINSTALL1" && library_name(name) &&
             (had_lib == 0 || had_lib == 1) && (had_id == 0 || had_id == 1),
         "Invalid interrupted library installation.");
    const char *old[] = {"previous-library", "previous-id"};
    for (int i = 0; i < 2; ++i) {
        auto destination = c->root.parent_path() / (name + (i ? ".id" : ""));
        plain(destination);
        if (i ? had_id : had_lib) {
            auto tmp = c->root / (std::string(old[i]) + ".restore");
            plain(tmp);
            fs::copy_file(c->root / old[i], tmp, fs::copy_options::overwrite_existing);
            replace(tmp, destination);
        } else if (fs::exists(destination))
            fs::remove(destination);
    }
    fs::remove(journal);
}
// fs::remove_all, but one a Windows player's folder can't stop (#141: every retry "cannot remove: Acesso negado
// [...\.gamebuild\sdk]", the game code never rebuilt after an update, also after moving the folder out of OneDrive).
// Windows refuses to delete read-only entries (OneDrive / copied folders keep the attribute) and anything an
// antivirus or the search indexer holds open for a moment: drop the attributes, retry for ~4 s, and as a last resort
// move the entry aside under .gamebuild (a "discard-*" name: the next cleanup tries it again, and failing on one of
// those is never an error). Only a path that can be neither removed nor moved fails, naming the Windows error.
void remove_tree(const fs::path &p) {
    std::error_code ec;
    if (!fs::exists(fs::symlink_status(p, ec))) return;
#ifdef _WIN32
    auto writable = [](const fs::path &q) {
        DWORD a = GetFileAttributesW(q.c_str());
        if (a != INVALID_FILE_ATTRIBUTES && (a & (FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM)))
            SetFileAttributesW(q.c_str(), a & ~(FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM));
    };
    DWORD last = 0;
    std::string what;
    for (int attempt = 0; attempt < 8; ++attempt) {
        writable(p);
        if (fs::is_directory(fs::symlink_status(p, ec)) && !is_link(p))
            for (auto it = fs::recursive_directory_iterator(p, ec); !ec && it != fs::recursive_directory_iterator();
                 it.increment(ec))
                writable(it->path());
        ec.clear();
        fs::remove_all(p, ec);
        if (!ec) return;
        last = GetLastError();
        what = ec.message();
        Sleep(50u << (attempt < 4 ? attempt : 4)); // (50 ms, doubling up to 800: ~4 s in all)
    }
    auto name = p.filename().u8string();
    if (name.rfind("discard-", 0) == 0) return; // (an earlier leftover: tried again next time)
    for (auto dir = p.parent_path(); !dir.empty(); dir = dir.parent_path())
        if (dir.filename() == ".gamebuild") {
            auto aside = dir / ("discard-" + std::to_string(GetTickCount64()) + "-" + name);
            if (MoveFileExW(p.c_str(), aside.c_str(), 0)) {
                fprintf(stderr, "[gamebuild] %s could not be deleted (%s, error %lu); moved aside as %s\n",
                        p.u8string().c_str(), what.c_str(), (unsigned long)last,
                        aside.filename().u8string().c_str());
                return;
            }
            break;
        }
    char why[1024];
    snprintf(why, sizeof why,
             "Windows does not let the game delete %s (%s, error %lu). Close other programs using this folder "
             "(an antivirus scan, OneDrive or another ZA Recomp window) or move the ZA Recomp folder somewhere "
             "outside OneDrive, then try again.",
             p.u8string().c_str(), what.c_str(), (unsigned long)last);
    throw std::runtime_error(why);
#else
    fs::remove_all(p);
#endif
}
void clear_old_zig_cache(BuildCache *c) {
    auto old = c->root.parent_path() / ".zigcache";
    if (fs::exists(old)) { plain_tree(old); remove_tree(old); }
}
void finish(BuildCache *c) {
    // Only objects and their input identities are useful to the next update. Regeneration is cheap compared
    // with compiling; its receipts cannot remain valid once the generated C has been removed.
    // Keep source/object receipts for content comparison after regeneration, but drop the unfinished-build marker.
    plain_tree(c->root);
    for (auto &e : fs::directory_iterator(c->root)) {
        auto name = e.path().filename().u8string();
        if (name == ".lock" || name == "owner" || name == "identity" || name == "generation-identity") continue;
        auto ext = e.path().extension();
        if ((ext == ".o" || ext == ".receipt") && valid_stem(e.path().stem().u8string())) continue;
        remove_tree(e.path());
    }
    clear_old_zig_cache(c);
}
} // namespace
extern "C" BuildCache *build_cache_open(const char *game_dir, const char *spec, const char *const *inputs, int n,
                                        char *why, size_t cap) {
    try {
        auto c = acquire(game_dir);
        auto owner = c->root / "owner";
        if (fs::exists(owner))
            need(read(owner, 64) == "LASBUILD3\n", "Unknown build cache; clear it from Game Files and retry.");
        else {
            // Pre-receipt beta_5 caches are ours too; upgrade them without asking every existing player to clear.
            recover(c.get());
            for (auto &e : fs::directory_iterator(c->root))
                if (e.path().filename() != ".lock") remove_tree(e.path());
            write(owner, "LASBUILD3\n");
        }
        recover(c.get());
        CacheSha256 key;
        key.add(spec, strlen(spec) + 1);
        for (int i = 0; i < n; ++i) {
            auto h = digest(fs::canonical(fs::u8path(inputs[i])));
            key.add(h.data(), h.size());
        }
        std::string identity = "LASBUILD3\n" + key.finish() + "\n";
        auto record = c->root / "identity";
        if (!fs::exists(record) || read(record, 128) != identity) {
            for (auto &e : fs::directory_iterator(c->root))
                if (e.path().filename() != ".lock" && e.path().filename() != "owner")
                    remove_tree(e.path());
            write(record, identity);
        }
        write(c->root / "in-progress", "LASBUILD3\n");
        return c.release();
    } catch (const std::exception &e) {
        error(why, cap, e);
        return NULL;
    }
}
// A changed generator invalidates source receipts, but retains object receipts to compare regenerated C.
extern "C" bool build_cache_prepare_generation(BuildCache *c, const char *spec, const char *const *inputs, int n,
                                                char *why, size_t cap) {
    try {
        CacheSha256 key;
        key.add(spec, strlen(spec) + 1);
        for (int i = 0; i < n; ++i) {
            auto h = digest(fs::canonical(fs::u8path(inputs[i])));
            key.add(h.data(), h.size());
        }
        std::string identity = "LASGENKEY1\n" + key.finish() + "\n";
        auto record = c->root / "generation-identity";
        if (!fs::exists(record) || read(record, 128) != identity) {
            for (const char *name : {"main.generation", "sdk.generation", "main", "sdk"})
                remove_tree(c->root / name);
            write(record, identity);
        }
        return true;
    } catch (const std::exception &e) {
        error(why, cap, e);
        return false;
    }
}
extern "C" void build_cache_close(BuildCache *c) {
    delete c;
}
extern "C" void build_cache_failed(BuildCache *c) {
    std::error_code ec;
    fs::remove(c->root / "in-progress", ec); // A reported failure is a normal retry, not an interrupted build.
}
extern "C" bool build_cache_resumable(const char *game_dir) {
    try {
        auto root = fs::weakly_canonical(fs::absolute(fs::u8path(game_dir))) / ".gamebuild";
        return read(root / "owner", 64) == "LASBUILD3\n" && read(root / "in-progress", 64) == "LASBUILD3\n";
    } catch (...) { return false; }
}
extern "C" bool build_cache_present(const char *game_dir) {
    try {
        auto game = fs::weakly_canonical(fs::absolute(fs::u8path(game_dir)));
        if (fs::exists(game / ".zigcache")) return true;
        std::error_code ec;
        for (auto &e : fs::directory_iterator(game / ".gamebuild", ec)) {
            auto name = e.path().filename();
            if (name != ".lock" && name != "owner") return true;
        }
        return false;
    } catch (...) { return false; }
}
extern "C" bool build_cache_generation(BuildCache *c, const char *module, int *chunks) {
    try {
        need(!strcmp(module, "main") || !strcmp(module, "sdk"), "Invalid module name.");
        auto record = read(c->root / (std::string(module) + ".generation"));
        std::istringstream in(record);
        std::string magic;
        int n;
        need(bool(in >> magic >> n) && magic == "LASGEN1", "Invalid generation record.");
        if (record != generation(c, module, n))
            return false;
        *chunks = n;
        return true;
    } catch (...) {
        return false;
    }
}
extern "C" bool build_cache_save_generation(BuildCache *c, const char *module, int chunks, char *why, size_t cap) {
    try {
        auto data = generation(c, module, chunks);
        write(c->root / (std::string(module) + ".generation"), data);
        return true;
    } catch (const std::exception &e) {
        error(why, cap, e);
        return false;
    }
}
extern "C" int build_cache_object(BuildCache *c, const char *stem, const char *source, char source_hash[65]) {
    try {
        auto h = digest(fs::u8path(source));
        memcpy(source_hash, h.c_str(), 65);
    } catch (...) {
        return -1;
    }
    try {
        need(valid_stem(stem), "Invalid object name.");
        std::string expected =
            "LASOBJ1\n" + std::string(source_hash) + "\n" + digest(c->root / (std::string(stem) + ".o")) + "\n";
        return read(c->root / (std::string(stem) + ".receipt"), 256) == expected ? 1 : 0;
    } catch (...) {
        return 0;
    }
}
extern "C" bool build_cache_save_object(BuildCache *c, const char *stem, const char *source, const char *source_hash,
                                        char *why, size_t cap) {
    try {
        need(valid_stem(stem), "Invalid object name.");
        need(digest(fs::u8path(source)) == source_hash, "Generated source changed while being compiled.");
        auto tmp = c->root / (std::string(stem) + ".o.tmp"), obj = c->root / (std::string(stem) + ".o");
        need(fs::file_size(tmp) > 0, "The compiler did not produce an object.");
        auto hash = digest(tmp);
        replace(tmp, obj);
        write(c->root / (std::string(stem) + ".receipt"), "LASOBJ1\n" + std::string(source_hash) + "\n" + hash + "\n");
        return true;
    } catch (const std::exception &e) {
        error(why, cap, e);
        return false;
    }
}
extern "C" bool build_cache_publish(BuildCache *c, const char *name, const char *runtime_id,
                                    char *why, size_t cap) {
    try {
        need(library_name(name), "Invalid game library filename.");
        auto lib = c->root.parent_path() / name, id = lib;
        id += ".id";
        plain(lib);
        plain(id);
        auto tmp = c->root / (std::string(name) + ".tmp");
        need(fs::file_size(tmp) > 0, "The linker did not produce a game library.");
        plain(tmp);
        write(c->root / "next-id", std::string(runtime_id) + "\n");
        bool had_lib = fs::exists(lib), had_id = fs::exists(id);
        if (had_lib)
            fs::copy_file(lib, c->root / "previous-library", fs::copy_options::overwrite_existing);
        if (had_id)
            fs::copy_file(id, c->root / "previous-id", fs::copy_options::overwrite_existing);
        // Record recovery information before replacing either installed file. Removing it commits the pair.
        write(c->root / "install-journal",
              std::string("LASINSTALL1\n") + name + "\n" + (had_lib ? "1" : "0") + " " + (had_id ? "1" : "0") + "\n");
        replace(tmp, lib);
        replace(c->root / "next-id", id);
        fs::remove(c->root / "install-journal");
        std::error_code ec;
        fs::remove(c->root / "previous-library", ec);
        fs::remove(c->root / "previous-id", ec);
        // (the library's fingerprint, runtime/gamelib.c lib_sum_write: the new one is taken at its first good start)
        { auto sum = lib; sum += ".sum"; fs::remove(sum, ec); }
        // (old libraries a replace moved aside while they were in use: gone once nothing holds them)
        for (auto it = fs::directory_iterator(lib.parent_path(), ec); !ec && it != fs::directory_iterator(); it.increment(ec)) {
            auto f = it->path().filename().u8string();
            if (f.rfind(std::string(name) + ".old-", 0) == 0) fs::remove(it->path(), ec), ec.clear();
        }
        try { finish(c); }
        catch (const std::exception &e) { // The installed library is already good; cleanup can be retried with Clear.
            fprintf(stderr, "[gamebuild] cache cleanup: %s\n", e.what());
            build_cache_failed(c);
        }
        return true;
    } catch (const std::exception &e) {
        error(why, cap, e);
        try {
            recover(c);
        } catch (const std::exception &rollback) {
            error(why, cap, rollback);
        }
        return false;
    }
}

extern "C" bool build_cache_clear(const char *game_dir, char *why, size_t cap) {
    try {
        auto game = fs::weakly_canonical(fs::absolute(fs::u8path(game_dir)));
        if (!fs::exists(game / ".gamebuild")) {  // (nothing to lock: don't create the cache just to clear it)
            auto old = game / ".zigcache";
            if (fs::exists(old)) { plain_tree(old); remove_tree(old); }
            return true;
        }
        auto c = acquire(game_dir);
        // Finish rollback before deleting the only copy of a previously working library.
        recover(c.get());
        clear_old_zig_cache(c.get());
        for (auto &e : fs::directory_iterator(c->root))
            if (e.path().filename() != ".lock")
                remove_tree(e.path());
        write(c->root / "owner", "LASBUILD3\n");
        return true;
    } catch (const std::exception &e) {
        error(why, cap, e);
        return false;
    }
}
