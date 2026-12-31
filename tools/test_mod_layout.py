"""Where a mod's files are found (runtime/services/mod_layout.c): with a romfs folder, in the Switch's layout, and with
the game's own folders and no romfs around them; no game data."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
with tempfile.TemporaryDirectory(prefix='mod-layout-') as temporary:
    exe = Path(temporary)/('test.exe' if os.name == 'nt' else 'test')
    subprocess.run([*shlex.split(os.environ.get('CC', 'clang')), '-std=gnu11', '-O1', '-Wall', '-Iruntime',
                    str(root/'tools'/'test_mod_layout.c'), '-o', str(exe)], cwd=root, check=True)
    mods = Path(temporary)/'mods'
    mods.mkdir()
    subprocess.run([str(exe), mods.as_posix()], check=True, timeout=30)
