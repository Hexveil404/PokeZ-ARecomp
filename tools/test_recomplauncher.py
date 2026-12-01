"""Run with python3 tools/test_recomplauncher.py (g++ required).

Compile the real headless setup entry point against synthetic importer/compiler boundaries.
No Nintendo data, GUI, network calls or installed game folders are used.
"""
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time
import unittest

ROOT = Path(__file__).resolve().parents[1]
HARNESS = r'''
#ifdef _WIN32
#define NOMINMAX
#include <windows.h>
static int setenv(const char *name, const char *value, int) { return _putenv_s(name, value); }  // (runtime/platform.h's)
#else
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
extern char **environ;
#endif
#include <algorithm>
#include <chrono>
#include <thread>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>
namespace fs = std::filesystem;
static bool g_headless;
static std::string g_root, g_job, g_job_hint;
static void rt_paths_init() { fs::current_path(std::getenv("RECOMPLAUNCHER_DATA")); }
static void launcher_log_open() {}
static void settings_load() {}
static void set_job(const std::string &s) { g_job = s; }
static void setup_progress(uint64_t, uint64_t) {}
static bool read_build_id(const std::string &path, uint8_t *id) {
    std::ifstream f(path); char c = 0; f.get(c); *id = c; return bool(f);
}
static bool build_is_za(const uint8_t *id) { return *id == 'Z'; }
static std::string check_copied_files(const std::string &path) {
    return fs::exists(fs::path(path) / "romfs") ? "" : "Missing game data";
}
static bool romfs_copy_tree(const char *from, const char *to, void (*)(uint64_t,uint64_t)) {
    if (!fs::exists(from)) return false;
    fs::copy(from, to, fs::copy_options::recursive); return true;
}
static bool import_packages(const std::vector<std::string> &packages, const std::string &keys,
                            const std::string &titles, std::string &why) {
    if (std::getenv("FAIL_IMPORT")) { why = "Synthetic import failure"; return false; }
    fs::create_directories(fs::path(g_root) / "exefs");
    fs::create_directory(fs::path(g_root) / "romfs");
    std::ofstream(fs::path(g_root) / "exefs/main") << "Z";
    std::ofstream record(fs::path(g_root) / "imported");
    for (const auto &p : packages) record << p << '\n';
    record << keys << '\n' << titles << '\n';
    return true;
}
static bool build_game_code() {
    if (std::getenv("FAIL_BUILD")) { g_job = "Synthetic build failure"; return false; }
    std::ofstream(fs::path(g_root) / "game-library") << "built"; return true;
}
static std::string check_game_files(const std::string &path) { return check_copied_files(path); }
static bool prompts_wanted() { return false; }
static bool make_prompts(bool) { return true; }
#define PREPARE_HELPER_LIMIT_MS 1500  // (10 min for players)
typedef intptr_t PlatProc;
static void SDL_Delay(unsigned ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }
static PlatProc standin_spawn(const char *seconds) {  // (a zaprompts that sleeps, then exits 0)
    std::string code = std::string("import time; time.sleep(") + seconds + ")";
#ifdef _WIN32
    std::string cmd = std::string("\"") + std::getenv("PYTHON") + "\" -c \"" + code + "\"";
    STARTUPINFOA si = {}; PROCESS_INFORMATION pi;
    si.cb = sizeof si;
    if (!CreateProcessA(NULL, cmd.data(), NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) return 0;
    CloseHandle(pi.hThread); return (PlatProc)pi.hProcess;
#else
    const char *argv[] = {std::getenv("PYTHON"), "-c", code.c_str(), NULL};
    pid_t pid; return posix_spawn(&pid, argv[0], NULL, NULL, (char **)argv, environ) ? 0 : pid;
#endif
}
static int plat_proc_wait(PlatProc p, bool) {
#ifdef _WIN32
    if (WaitForSingleObject((HANDLE)p, 0) == WAIT_TIMEOUT) return -1;
    DWORD code = 255; GetExitCodeProcess((HANDLE)p, &code); CloseHandle((HANDLE)p); return (int)code;
#else
    int st = 0; return waitpid(p, &st, WNOHANG) == 0 ? -1 : WIFEXITED(st) ? WEXITSTATUS(st) : 255;
#endif
}
static void plat_proc_kill(PlatProc p) {  // (and waited for, as the real one)
#ifdef _WIN32
    TerminateProcess((HANDLE)p, 255); WaitForSingleObject((HANDLE)p, INFINITE); CloseHandle((HANDLE)p);
#else
    kill(p, SIGKILL); waitpid(p, NULL, 0);
#endif
}
static void prepare_shader_code();
#include "runtime/ui/launcher_prepare.h"
static void prepare_shader_code() {  // (records where it ran, and whether the setup was already marked done)
    fs::create_directory("cache");
    std::ofstream("cache/shader_code_game.bin.made")
        << g_root << '\n' << fs::exists(fs::path(g_root) / ".recomplauncher-ready") << '\n';
    if (const char *seconds = std::getenv("STANDIN_SLEEP")) {  // (launcher.mm's wait, on a stand-in zaprompts)
        bool late;
        int r = prepare_wait_helper(standin_spawn(seconds), "Preparing shaders", &late);
        std::ofstream("cache/standin") << r << ' ' << late << '\n';
    }
}
int main(int argc, char **argv) { return launcher_prepare(argc, argv); }
'''


class SetupTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.build = tempfile.TemporaryDirectory(prefix="za-setup-build-")
        source = Path(cls.build.name) / "harness.cpp"
        source.write_text(HARNESS)
        cls.exe = source.with_suffix("")
        subprocess.run([os.environ.get("CXX", "g++"), "-std=c++17", "-Wall", "-Wextra",
                        "-Werror", "-I", str(ROOT), str(source), "-o", str(cls.exe)], check=True)

    @classmethod
    def tearDownClass(cls):
        cls.build.cleanup()

    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix="za setup spaces ")
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.data = self.root / "managed data"
        self.data.mkdir()
        self.game = self.root / "game.nup"
        self.game.write_text("synthetic package")

    def run_setup(self, *args, **env):
        return subprocess.run([str(self.exe), "--prepare", *args], cwd=self.root,
                              env={**os.environ, "RECOMPLAUNCHER_DATA": str(self.data), **env},
                              text=True, capture_output=True)

    def ready(self):
        return (self.data / "extracted/.recomplauncher-ready").exists()

    def test_package_and_paths_with_spaces(self):
        update, dlc, keys, titles = [self.root / x for x in ("update.nsp", "DLC.nsp", "prod.keys", "title.keys")]
        for path in (update, dlc, keys, titles):
            path.write_text("synthetic")
        result = self.run_setup(f"--game={self.game}", f"--update={update}", f"--dlc={dlc}",
                                f"--keys={keys}", f"--title-keys={titles}")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertTrue(self.ready())
        self.assertEqual((self.data / "extracted/imported").read_text().splitlines(),
                         [str(p) for p in (self.game, update, dlc, keys, titles)])
        self.assertIn("progress 1 Game ready", result.stdout)

    def test_shader_code_before_ready_marker(self):
        result = self.run_setup(f"--game={self.game}")
        self.assertEqual(result.returncode, 0, result.stderr)
        made = self.data / "cache/shader_code_game.bin.made"
        self.assertEqual(made.read_text().split(), [".recomplauncher-stage", "0"])
        self.assertFalse((self.root / "cache").exists())
        made.unlink()
        self.assertEqual(self.run_setup().returncode, 0)  # (a rebuild without the copy: in the game folder)
        self.assertEqual(made.read_text().split(), ["extracted", "0"])

    def test_hung_shader_helper_is_ended(self):  # (the harness's limit: 1.5 s)
        start = time.monotonic()
        result = self.run_setup(f"--game={self.game}", STANDIN_SLEEP="60", PYTHON=sys.executable)
        self.assertLess(time.monotonic() - start, 30)  # (ended, not waited for)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertTrue(self.ready())
        self.assertEqual((self.data / "cache/standin").read_text().split(), ["-1", "1"])
        self.assertIn("progress 0.96 Preparing shaders", result.stdout)
        self.assertIn("progress 1 Game ready", result.stdout)

    def test_shader_helper_within_limit(self):
        result = self.run_setup(f"--game={self.game}", STANDIN_SLEEP="0.2", PYTHON=sys.executable)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertTrue(self.ready())
        self.assertEqual((self.data / "cache/standin").read_text().split(), ["0", "0"])

    def test_failure_keeps_previous_game_and_saves(self):
        self.assertEqual(self.run_setup(f"--game={self.game}").returncode, 0)
        save = self.data / "save/main"
        save.parent.mkdir()
        save.write_bytes(b"save data")
        other = self.root / "another.nup"
        other.write_text("replacement")
        for failure in ("FAIL_IMPORT", "FAIL_BUILD"):
            with self.subTest(failure=failure):
                result = self.run_setup(f"--game={other}", **{failure: "1"})
                self.assertNotEqual(result.returncode, 0)
                self.assertTrue(self.ready())
                self.assertIn(str(self.game), (self.data / "extracted/imported").read_text())
                self.assertEqual(save.read_bytes(), b"save data")

    def test_unchanged_copy_reuses_import(self):
        self.assertEqual(self.run_setup(f"--game={self.game}").returncode, 0)
        result = self.run_setup(f"--game={self.game}", FAIL_IMPORT="1")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.game.write_text("changed package")
        self.assertNotEqual(self.run_setup(f"--game={self.game}", FAIL_IMPORT="1").returncode, 0)

    def test_rebuild_without_original_copy(self):
        self.assertEqual(self.run_setup(f"--game={self.game}").returncode, 0)
        self.game.unlink()
        (self.data / "extracted/game-library").unlink()
        result = self.run_setup()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertTrue(self.ready())

    def test_failed_rebuild_removes_ready_marker(self):
        self.assertEqual(self.run_setup(f"--game={self.game}").returncode, 0)
        self.assertNotEqual(self.run_setup(FAIL_BUILD="1").returncode, 0)
        self.assertFalse(self.ready())
        self.assertEqual(self.run_setup().returncode, 0)

    def test_interrupted_swap_recovers_previous_game(self):
        self.assertEqual(self.run_setup(f"--game={self.game}").returncode, 0)
        (self.data / "extracted").rename(self.data / ".recomplauncher-previous")
        result = self.run_setup()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertTrue(self.ready())

    def test_invalid_arguments_do_not_create_output(self):
        for args in [("--game=",), ("--unknown=x",), ("--game", str(self.game)),
                     (f"--game={self.game}", f"--game={self.game}"), (f"--dlc={self.game}",)]:
            with self.subTest(args=args):
                self.assertNotEqual(self.run_setup(*args).returncode, 0)
                self.assertFalse((self.data / "extracted").exists())

    def test_extracted_folder_and_wrong_game(self):
        folder = self.root / "extracted copy"
        (folder / "exefs").mkdir(parents=True)
        (folder / "romfs").mkdir()
        (folder / "exefs/main").write_text("Z")
        self.assertEqual(self.run_setup(f"--game={folder}").returncode, 0)
        (folder / "exefs/main").write_text("wrong game")
        self.assertNotEqual(self.run_setup(f"--game={folder}").returncode, 0)
        self.assertTrue(self.ready())
        self.assertNotEqual(self.run_setup(f"--game={folder}", f"--dlc={self.game}").returncode, 0)

    def test_source_inside_managed_output_is_refused(self):
        stage = self.data / ".recomplauncher-stage"
        stage.mkdir()
        source = stage / "game.nup"
        source.write_text("keep me")
        self.assertNotEqual(self.run_setup(f"--game={source}").returncode, 0)
        self.assertEqual(source.read_text(), "keep me")

    def test_symlink_output_is_refused(self):
        victim = self.root / "unrelated"
        victim.mkdir()
        sentinel = victim / "keep"
        sentinel.write_text("untouched")
        (self.data / ".recomplauncher-stage").symlink_to(victim, target_is_directory=True)
        self.assertNotEqual(self.run_setup(f"--game={self.game}").returncode, 0)
        self.assertEqual(sentinel.read_text(), "untouched")


if __name__ == "__main__":
    unittest.main()
