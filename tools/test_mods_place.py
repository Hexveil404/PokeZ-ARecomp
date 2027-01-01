"""Where code mods and the SDK go in guest memory (runtime/modlib.c); no game data."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
with tempfile.TemporaryDirectory(prefix='mods-place-') as temporary:
    exe = Path(temporary)/('test.exe' if os.name == 'nt' else 'test')
    subprocess.run([*shlex.split(os.environ.get('CC', 'clang')), '-std=gnu11', '-O1', '-Wall', '-Iruntime',
                    str(root/'tools'/'test_mods_place.c'), str(root/'runtime'/'modlib.c'), '-o', str(exe)], cwd=root, check=True)
    subprocess.run([str(exe)], check=True, timeout=30)
