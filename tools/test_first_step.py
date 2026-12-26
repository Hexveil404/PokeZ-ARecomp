"""Faster first step (runtime/hle/firststep.c) against a small stand-in for the game's animators
(tools/test_first_step.c), one process per case: 1 - off; 2 - on; 3 - the hooks go in during a tick, in every order; 4 - buttons
pressed and let go around the push; 5 - the stick held through a load or a stopped game; 6 - pushes that aren't from rest;
7 - ladders, rolls and other answers to a push; 8 - an animator without states after the body's; 9 - the job goes on on another
thread inside an extra call.
No game data. FIRST_STEP_C=<file>: another version of the source."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parent.parent
with tempfile.TemporaryDirectory() as directory:
    exe = Path(directory) / ('first-step-test.exe' if os.name == 'nt' else 'first-step-test')
    source = os.environ.get('FIRST_STEP_C', '../runtime/hle/firststep.c')
    subprocess.run(shlex.split(os.environ.get('CC', 'clang')) +
                   ['-std=gnu11', '-O1', '-g', '-Iruntime', '-Iruntime/hle', f'-DFIRST_STEP_C="{source}"',
                    'tools/test_first_step.c', '-lm', '-o', str(exe)], cwd=ROOT, check=True)
    failed = 0
    for case in range(1, 10):
        r = subprocess.run([str(exe), str(case)], capture_output=True, text=True, timeout=60)
        print(r.stdout, end='')
        if r.returncode:
            failed += 1
            print(f'case {case} FAILED: {r.stderr[-300:].strip() or hex(r.returncode & 0xffffffff)}')
    print(f'{9 - failed} of 9 faster first step cases passed')
    raise SystemExit(bool(failed))
