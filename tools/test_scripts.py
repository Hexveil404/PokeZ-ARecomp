"""The steps of the game's scripts above 60 fps (runtime/hle/scripts.c) against a small stand-in for the game's script
component (tools/test_scripts.c). No game data."""
import os
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parent.parent
with tempfile.TemporaryDirectory() as directory:
    exe = Path(directory) / ('scripts-test.exe' if os.name == 'nt' else 'scripts-test')
    subprocess.run(shlex.split(os.environ.get('CC', 'clang')) +
                   ['-std=gnu11', '-O1', '-g', '-Iruntime', '-Iruntime/hle', 'tools/test_scripts.c', '-o', str(exe)],
                   cwd=ROOT, check=True)
    # (with the log on it asks for the time once more: the same results)
    for env in ({}, {'LARECOMP_LOG_SCRIPTS': '1'}):
        if code := subprocess.run([str(exe)], timeout=60, env=dict(os.environ, **env)).returncode:
            sys.exit(code)
