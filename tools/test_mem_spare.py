#!/usr/bin/env python3
"""When a spare block of video memory is made and given up (tools/test_mem_spare.c): no game files, no window."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parent.parent
with tempfile.TemporaryDirectory() as directory:
    exe = str(Path(directory) / ('mem-spare.exe' if os.name == 'nt' else 'mem-spare'))
    subprocess.run(shlex.split(os.environ.get('CC', 'cc')) +
                   ['-std=gnu11', '-Iruntime', 'tools/test_mem_spare.c', '-o', exe], cwd=ROOT, check=True)
    subprocess.run([exe], check=True)
