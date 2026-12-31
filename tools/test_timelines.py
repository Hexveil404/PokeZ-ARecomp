"""A timeline that waits, with updates of unequal length (runtime/hle/timelines.c), against a small stand-in for the
game's timelines (tools/test_timelines.c). No game data."""
import os
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parent.parent
with tempfile.TemporaryDirectory() as directory:
    exe = Path(directory) / ('timelines-test.exe' if os.name == 'nt' else 'timelines-test')
    subprocess.run(shlex.split(os.environ.get('CC', 'clang')) +
                   ['-std=gnu11', '-O1', '-g', '-Iruntime', '-Iruntime/hle', 'tools/test_timelines.c', '-lm', '-o', str(exe)],
                   cwd=ROOT, check=True)
    sys.exit(subprocess.run([str(exe)], timeout=60).returncode)
