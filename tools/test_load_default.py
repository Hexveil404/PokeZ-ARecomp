"""The default load distances copied before they are set (runtime/hle/loaddefault.c) against a small stand-in for the
game's functions (tools/test_load_default.c), one process per case: 1, 2 - a frame copies between "in place" and "filled
in" (2.0.2, 1.0.0); 3 - none does; 4 - one is still at it when the last distance is in; 5, 6 - other code there; 7 - another
version of the game.
No game data. LOAD_DEFAULT_C=<file>: another version of the source."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parent.parent
with tempfile.TemporaryDirectory() as directory:
    exe = Path(directory) / ('load-default-test.exe' if os.name == 'nt' else 'load-default-test')
    source = os.environ.get('LOAD_DEFAULT_C', '../runtime/hle/loaddefault.c')
    subprocess.run(shlex.split(os.environ.get('CC', 'clang')) +
                   ['-std=gnu11', '-O1', '-g', '-Iruntime', '-Iruntime/hle', f'-DLOAD_DEFAULT_C="{source}"',
                    'tools/test_load_default.c', '-lm', '-lpthread', '-o', str(exe)], cwd=ROOT, check=True)
    failed = 0
    for case in range(1, 8):
        r = subprocess.run([str(exe), str(case)], capture_output=True, text=True, timeout=60)
        print(r.stdout, end='')
        if r.returncode:
            failed += 1
            print(f'case {case} FAILED: {r.stderr[-300:].strip() or hex(r.returncode & 0xffffffff)}')
    print(f'{7 - failed} of 7 default load distance cases passed')
    raise SystemExit(bool(failed))
