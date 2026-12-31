"""Shots that follow and shots in a row, at different frame rates (runtime/hle/shots.c), against small stand-ins for
the game's own (tools/test_shots.c). No game data."""
import os
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parent.parent
with tempfile.TemporaryDirectory() as directory:
    exe = Path(directory) / ('shots-test.exe' if os.name == 'nt' else 'shots-test')
    subprocess.run(shlex.split(os.environ.get('CC', 'clang')) +
                   ['-std=gnu11', '-O1', '-g', '-Iruntime', '-Iruntime/hle', 'tools/test_shots.c', '-lm', '-o', str(exe)],
                   cwd=ROOT, check=True)
    sys.exit(subprocess.run([str(exe)], timeout=60).returncode)
