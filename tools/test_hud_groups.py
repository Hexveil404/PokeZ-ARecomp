"""F1 > HUD width: pieces that belong together go the same way (runtime/hle/hud_groups.h; tools/test_hud_groups.c)."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parent.parent
with tempfile.TemporaryDirectory() as directory:
    exe = Path(directory) / ('hud-groups-test.exe' if os.name == 'nt' else 'hud-groups-test')
    subprocess.run(shlex.split(os.environ.get('CC', 'clang')) +
                   ['-std=gnu11', '-O2', '-Iruntime', 'tools/test_hud_groups.c', '-lm', '-lpthread', '-o', str(exe)],
                   cwd=ROOT, check=True)
    env = {k: v for k, v in os.environ.items() if not k.startswith('LARECOMP_')}
    subprocess.run([str(exe)], check=True, env=env)
