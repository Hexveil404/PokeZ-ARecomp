"""Ways out of animations a character could stay in for good (runtime/hle/deadends.c) against a small stand-in for the
game's animation states (tools/test_deadends.c). No game data."""
import os
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parent.parent
with tempfile.TemporaryDirectory() as directory:
    exe = Path(directory) / ('deadends-test.exe' if os.name == 'nt' else 'deadends-test')
    subprocess.run(shlex.split(os.environ.get('CC', 'clang')) +
                   ['-std=gnu11', '-O1', '-g', '-Iruntime', '-Iruntime/hle', 'tools/test_deadends.c', '-o', str(exe)],
                   cwd=ROOT, check=True)
    sys.exit(subprocess.run([str(exe)], timeout=60).returncode)
