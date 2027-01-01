"""The mods' files are listed as before, in the same order and with the same sizes, and the first mod with a file wins
(runtime/services/layer_files.c); no game data."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
with tempfile.TemporaryDirectory(prefix='layer-files-') as temporary:
    top = Path(temporary)
    exe = top/('test.exe' if os.name == 'nt' else 'test')
    subprocess.run([*shlex.split(os.environ.get('CC', 'clang')), '-std=gnu11', '-O1', '-Wall', '-Iruntime',
                    str(root/'tools'/'test_layer_files.c'), '-o', str(exe), '-pthread'], cwd=root, check=True)

    def write(path, size):
        path = top/path
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(b'x'*size)

    for i in range(1200):
        write(f'one/world/f{i % 40:02}/a{i}.trmdl', i)
    for i in range(0, 1200, 5):
        write(f'two/world/f{i % 40:02}/a{i}.trmdl', 7)  # (also in one)
    for i in range(300):
        write(f'two/only/b{i}.bin', 3*i)
        write(f'three/only/b{i + 150}.bin', 5)  # (half of them in two)
    for name in ('root.bin', '.hidden', '.dir/x.bin', 'a b/c-d.e/f.bin', 'é/日本.bin', 'UPPER/Case.BIN', 'upper.bin'):
        write(f'three/{name}', 9)
    (top/'three/empty/inner').mkdir(parents=True)
    write('aside/file.bin', 77)
    write('aside/dir/in.bin', 33)
    try:
        os.link(top/'aside/file.bin', top/'three/hard.bin')
    except OSError:
        pass  # (not on this disk)
    write('aside/file.bin', 5000)  # (a hard link's size in a Windows listing is the old one)
    for target, link in (('file.bin', 'link.bin'), ('dir', 'linked'), ('gone.bin', 'broken.bin')):
        try:
            os.symlink(top/'aside'/target, top/'three'/link, target_is_directory=target == 'dir')
        except OSError:
            pass  # (Windows without developer mode)
    if os.name == 'nt':
        link, target = (str(top/p).replace('/', '\\') for p in ('three/junction', 'aside/dir'))  # (MSYS2's Python: '/')
        subprocess.run(['cmd', '/c', 'mklink', '/J', link, target], stdout=subprocess.DEVNULL, check=True)
    subprocess.run([str(exe), top.as_posix()], check=True, timeout=60)
