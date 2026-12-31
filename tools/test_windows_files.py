"""A save file another program holds for a moment (runtime/platform/windows.c plat_open_file, plat_rename, plat_unlink):
tried again until it lets go; a file held for good is refused with Windows' own error, not waited for."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

if os.name != 'nt':
    raise SystemExit('Windows-only test')
root = Path(__file__).resolve().parent.parent
source = (root/'runtime/platform/windows.c').read_text(encoding='utf-8')
files = source[source.index('static void set_errno_win('):source.index("// A hash of what the screen shows in the window's")]
harness = r'''
#include <windows.h>
#include <errno.h>
#include <fcntl.h>
#include <io.h>
#include <stdio.h>
#include "platform.h"
'''+files+r'''
#define CHECK(x) do { if (!(x)) { printf("failed: %s (line %d, errno %d, error %lu)\n", #x, __LINE__, errno, GetLastError()); return 1; } } while (0)
static HANDLE held;
static DWORD WINAPI let_go(void *ms) { Sleep((DWORD)(uintptr_t)ms); CloseHandle(held); return 0; }
// path open in a way that refuses a rename, a delete and (share 0) another open, for ms (0: until the caller closes it)
static HANDLE hold(const char *path, DWORD share, unsigned ms) {
    held = CreateFileA(path, GENERIC_READ, share, NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    return ms ? CreateThread(NULL, 0, let_go, (void *)(uintptr_t)ms, 0, NULL) : NULL;
}
static void done(HANDLE t) { WaitForSingleObject(t, INFINITE); CloseHandle(t); }
int main(void) {
    HANDLE t = hold("a", FILE_SHARE_READ, 300);
    CHECK(held != INVALID_HANDLE_VALUE && plat_rename("a", "b") == 0);
    done(t);
    t = hold("b", 0, 300);
    int fd = plat_open_file("b", O_RDWR);
    CHECK(fd >= 0);
    CHECK(plat_rename("b", "c") == 0);  // (open here: allowed, as on the console)
    close(fd);
    done(t);
    t = hold("c", FILE_SHARE_READ, 300);
    CHECK(plat_unlink("c") == 0 && GetFileAttributesA("c") == INVALID_FILE_ATTRIBUTES);
    done(t);
    hold("d", FILE_SHARE_READ, 0);
    ULONGLONG t0 = GetTickCount64();
    CHECK(plat_rename("d", "e") == -1 && errno == EACCES && GetLastError() == ERROR_SHARING_VIOLATION);
    CHECK(GetTickCount64() - t0 > 500 && GetTickCount64() - t0 < 5000);
    CloseHandle(held);
    fclose(fopen("e", "wb"));
    t0 = GetTickCount64();
    CHECK(plat_rename("d", "e") == -1 && errno == EEXIST);
    CHECK(plat_rename("none", "f") == -1 && errno == ENOENT);
    CHECK(plat_unlink("none") == -1 && errno == ENOENT);
    CHECK(plat_open_file("none", O_RDONLY) == -1 && errno == ENOENT);
    CHECK(GetTickCount64() - t0 < 200);  // (nothing to wait for)
    printf("ok\n");
    return 0;
}
'''
with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as tmp:
    src, exe = Path(tmp)/'files.c', Path(tmp)/'files.exe'
    src.write_text(harness, encoding='utf-8')
    subprocess.run([*shlex.split(os.environ.get('CC', 'clang')), '-std=gnu11', '-Wall', '-Werror=implicit-function-declaration',
                    '-I', str(root/'runtime'), str(src), '-o', str(exe)], check=True)
    r = subprocess.run([str(exe)], cwd=tmp)
    raise SystemExit(r.returncode)
