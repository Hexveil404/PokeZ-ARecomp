#!/usr/bin/env python3
"""The render queue (runtime/nvn/rqueue.c): the game's words are copied for an item before the render thread can take it.
Builds tools/test_rqueue.c against the real queue and runs it. No game files, no window."""
import os
import subprocess
import sys
import tempfile
from pathlib import Path

root = Path(__file__).resolve().parent.parent
with tempfile.TemporaryDirectory() as tmp:
    exe = Path(tmp) / 'test_rqueue'
    cc = os.environ.get('CC', 'clang').split()
    subprocess.run([*cc, '-std=gnu11', '-O1', '-w', '-Iruntime', '-Iruntime/nvn', 'tools/test_rqueue.c', '-o', str(exe), '-lpthread'],
                   cwd=root, check=True)
    env = {k: v for k, v in os.environ.items() if not k.startswith('LARECOMP_')}
    sys.exit(subprocess.run([str(exe)], env=env, timeout=120).returncode)
