"""A loading screen that never ends, said in the log (runtime/hle/loadwatch.c), and the names of the game's packs there
(runtime/services/trpfs_names.h) against a small stand-in for the game (tools/test_load_watch.c). No game data."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parent.parent
with tempfile.TemporaryDirectory() as directory:
    exe = Path(directory) / ('load-watch-test.exe' if os.name == 'nt' else 'load-watch-test')
    subprocess.run(shlex.split(os.environ.get('CC', 'clang')) +
                   ['-std=gnu11', '-O1', '-g', '-Iruntime', '-Iruntime/hle', 'tools/test_load_watch.c', '-lm', '-o', str(exe)],
                   cwd=ROOT, check=True)
    raise SystemExit(subprocess.run([str(exe)], timeout=60).returncode)
