#!/usr/bin/env python3
"""V-Sync's present mode (tools/test_present.c): no game files, no window."""
import os
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parent.parent
with tempfile.TemporaryDirectory() as directory:
    exe = str(Path(directory) / ('present.exe' if os.name == 'nt' else 'present'))
    subprocess.run([os.environ.get('CC', 'cc'), '-std=gnu11', '-Iruntime', 'tools/test_present.c', '-o', exe], cwd=root, check=True)
    subprocess.run([exe], check=True)
