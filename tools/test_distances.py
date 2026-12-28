"""F1 > City detail distance on the city's blocks (runtime/hle/distances.c) with made-up groups (tools/test_distances.c)."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parent.parent
with tempfile.TemporaryDirectory() as directory:
    exe = Path(directory) / ('distances-test.exe' if os.name == 'nt' else 'distances-test')
    subprocess.run(shlex.split(os.environ.get('CC', 'clang')) +
                   ['-std=gnu11', '-O1', '-Iruntime', 'tools/test_distances.c', '-lm', '-o', str(exe)],
                   cwd=ROOT, check=True)
    env = {k: v for k, v in os.environ.items() if not k.startswith('LARECOMP_')}
    subprocess.run([str(exe)], check=True, env=env)
