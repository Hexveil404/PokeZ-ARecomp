"""Constant game speed (runtime/hle/framepace.c) against simulated frames (tools/test_frame_step.c), one process per
case (the pacing code keeps its state in statics): 1 - ~45 fps with the per-channel hook: channel 0 gets the world's
ticks in runs (its step changing seldom, #237), the world at 60 ticks/s (#179 #188); 2 - no hook: the per-frame mode never
runs; 3 - 60 fps: nothing changes; 4 / 5 - channel 0's smooth duration (#224) at ~33 fps (the world's time,
no jump of a tick) and at 60 fps (the game's own 16,666,667 ns); 6 - below 30 fps never more than two ticks a frame (#222);
7 - ~50 fps: channel 0 in whole ticks (#309); 8 - uneven frames around 60 fps: the world's ticks follow the clock, not
the frames (#368); 9 to 22 - any frame rate on game 2.0.2 (fps_target): normal speed at every cap, with one
steady step while it is reached and even ones below it, a GPU that limits it, hitches, below 30 fps, a synced display, numbers counting up,
glides to a spot, the rungs of a ladder, timed actions, counts of updates, frame generation's lower limit (22); 23 -
which versions only have their own two rates, asked before the clocks run; 25 - the steps of the scripts; 9 to 22 again with NVIDIA Reflex on, which
moves the cap's wait from the present to the next frame's start (the same steps, so the same results). No game data."""
import os
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / 'tools'))
from za_patches import _real_rate_sites  # noqa: E402

with tempfile.TemporaryDirectory() as directory:
    exe = Path(directory) / ('frame-step-test.exe' if os.name == 'nt' else 'frame-step-test')
    sites = _real_rate_sites()
    (Path(directory) / 'za_sites.h').write_text(''.join(
        f'static void site_{a:x}(Cpu *c) {{ {sites[a][1]} }}\n' for a in (0x698d08, 0x698e18, 0x1d8dc44)))
    subprocess.run(shlex.split(os.environ.get('CC', 'clang')) +
                   ['-std=gnu11', '-O1', '-Iruntime', '-I' + directory, 'tools/test_frame_step.c', '-lm', '-o', str(exe)], cwd=ROOT, check=True)
    env = {k: v for k, v in os.environ.items() if not k.startswith('LARECOMP_')}
    failed = 0
    cases = [(n, False) for n in range(1, 26)] + [(n, True) for n in range(9, 23)]
    for case, reflex in cases:
        r = subprocess.run([str(exe), str(case)], capture_output=True, text=True, timeout=120,
                           env=env | ({'TEST_REFLEX': '1'} if reflex else {}))
        print(r.stdout, end='')
        if r.returncode:
            failed += 1
            print(r.stderr[-2000:])
    print(f'{len(cases) - failed} of {len(cases)} constant game speed cases passed')
    sys.exit(1 if failed else 0)
