"""Dynamic resolution's controller (runtime/nvn/output_scale.c) against a simulated GPU (tools/test_dynres.c): each
case's factor path, then many PCs judged together (tools/test_dynres_any.h). -v: the controller's own [dynres] log lines (holds,
looking for 60 again) too, and every PC that is too slow, too small or restless."""
from concurrent.futures import ThreadPoolExecutor
import os
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parent.parent
# Of each group: how many PCs may be too slow (under 93% of the best frame rate, with a smaller size left), restless (over 3
# size changes a minute) or too small (over 0.17 under the largest size that is as fast). Measured: random 0, 1 and 48; both busy 0, 0 and 9
ANY = {'random': (0, 4, 75), 'cpu-swings': (20, 8, 340), 'busy': (0, 0, 15), 'busy-unknown': (0, 0, 15)}


def any_group(exe, env, group):
    def one(i):
        r = subprocess.run([str(exe), 'any', group, str(i)], capture_output=True, text=True, env=env)
        return r.stdout.strip() if r.returncode == 0 else None
    with ThreadPoolExecutor(os.cpu_count() or 4) as pool:
        i, lines = 0, []
        while True:
            some = list(pool.map(one, range(i, i + 128)))
            lines += [x for x in some if x]
            if None in some:
                return [([float(v) for v in x.split(' | ')[0].split()], x.split(' | ')[1]) for x in lines]
            i += 128


def any_pcs(exe, env):
    """The groups of tools/test_dynres_any.h: the number of checks that failed, and of all."""
    failed = total = 0

    def check(ok, what):
        nonlocal failed, total
        total += 1
        failed += not ok
        print(f"{'ok' if ok else 'FAIL'}: {what}")

    for group, most in ANY.items():
        pcs = any_group(exe, env, group)
        found = ([p for p in pcs if p[0][1] < 0.93 * p[0][6] and p[0][0] > 0.35], [p for p in pcs if p[0][2] > 3], [p for p in pcs if p[0][0] < p[0][5] - 0.17])
        for name, bad, allowed in zip(('too slow', 'over 3 size changes a minute', 'too small'), found, most):
            check(pcs and len(bad) <= allowed, f'{group}: {len(bad)} of {len(pcs)} PCs {name} (at most {allowed})')
            if verbose:
                for v, text in bad:
                    print(f'    size {v[0]:.2f} (best {v[5]:.2f}), {v[1]:.0f} fps (best {v[6]:.0f}), {v[2]:.1f} a minute: {text}')
        print(f'    size {sum(p[0][0] for p in pcs) / max(len(pcs), 1):.3f} on average')
    # the GPU was the reason for late frames, now the CPU is: the full size again within two minutes, and it stays
    for v, text in any_group(exe, env, 'then-cpu'):
        check(0 <= v[4] <= 120 and v[0] > 0.95 and v[2] <= 2, f'then the CPU is the limit: full size after {v[4]:.0f} s, {v[2]:.1f} a minute ({text})')
    # the CPU was the limit for minutes, now the GPU is: as fast as it gets within two minutes
    pcs = any_group(exe, env, 'then-gpu')
    slow = [p for p in pcs if p[0][1] < 0.93 * p[0][6] and p[0][0] > 0.35]
    check(pcs and len(slow) <= 1, f'then the GPU is the limit: {len(slow)} of {len(pcs)} PCs still slow two minutes later (at most 1)')
    for v, text in any_group(exe, env, 'after-cpu'):
        check(v[0] > v[5] - 0.17 and v[1] >= 59, f'after the CPU, a clock that follows: size {v[0]:.2f} (best {v[5]:.2f}), {v[1]:.0f} fps ({text})')
    for v, text in any_group(exe, env, 'lowest'):
        check(v[2] <= 1 and v[1] >= 59.5, f'a lowest size between two steps: {v[2]:.1f} changes a minute, {v[1]:.0f} fps ({text})')
    # a larger size that doesn't fit is given up at once: hardly any late frames
    late = [p[0][7] for p in any_group(exe, env, 'tried')]
    late = 100 * sum(late) / max(len(late), 1)
    check(0 < late <= 0.3, f'tries of a larger size: {late:.2f}% of the time late (at most 0.3)')
    # vsync, and too slow for the target at any size: the largest size that is as fast, and few looks at smaller ones
    for v, text in any_group(exe, env, 'out-of-reach'):
        check(v[0] > v[5] - 0.17 and v[2] <= 2, f'the target is out of reach: size {v[0]:.2f} (best {v[5]:.2f}), {v[2]:.1f} a minute ({text})')
    # the CPU is the limit: a look at a smaller size now and then, no smaller than one that would fit
    for v, text in any_group(exe, env, 'cpu-only'):
        check(v[0] > 0.95 and v[8] >= 0.6, f'the CPU is the limit: size {v[0]:.2f}, {v[8]:.2f} at the least ({text})')
    # the GPU's times can't be read: no smaller than needed when the CPU is the limit, and on time when the GPU is
    for (v, text), least, fps in zip(any_group(exe, env, 'no-timer'), (0.9, 0.9, 0.7, 0.99), (98, 29.5, 58, 59.5)):
        check(v[0] >= least and v[1] >= fps and v[2] <= 3, f'no GPU timer: size {v[0]:.2f}, {v[1]:.0f} fps, {v[2]:.1f} a minute ({text})')
    return failed, total


verbose = '-v' in sys.argv
with tempfile.TemporaryDirectory() as directory:
    exe = Path(directory) / ('dynres-test.exe' if os.name == 'nt' else 'dynres-test')
    subprocess.run(shlex.split(os.environ.get('CC', 'clang')) +
                   ['-std=gnu11', '-O1', '-Iruntime', 'runtime/nvn/output_scale.c', 'tools/test_dynres.c', '-lm',
                    '-o', str(exe)], cwd=ROOT, check=True)
    runs = subprocess.run([str(exe)], check=True, capture_output=True, text=True).stdout.split()
    n = len(runs)
    failed = 0
    for i in runs:
        env = dict(os.environ)
        env.pop('LARECOMP_LOG_DYNRES', None)
        r = subprocess.run([str(exe), i], capture_output=True, text=True, env=env)
        print(r.stdout, end='')
        if verbose:
            for line in r.stderr.splitlines():
                if any(k in line for k in ('reach', 'looking', 'ended', 'misses', 'would fit', 'meet')):
                    print('   ', line)
            print()
        failed += r.returncode != 0
    env = {k: v for k, v in os.environ.items() if not k.startswith('LARECOMP_')}
    more_failed, more = any_pcs(exe, env)
    failed += more_failed
    n += more
    # Dynamic's top end: Render scale 50, 77 and 200 %, and the Upscaling mode at 50 and 77 %
    for pct, up in [(50, 0), (77, 0), (200, 0), (50, 1), (77, 1)]:
        out = subprocess.run([str(exe), 'top', str(pct), str(up), '0'], check=True, capture_output=True, text=True, env=env).stdout
        f0, s0, f1, s1, f2, s2, alloc = map(float, out.split())
        top = pct / 100
        # at the top while it fits (upscaling: never quite the whole), lower under load, the top again after it
        ok = (f0 == 1 and abs(s0 - top) < .002 and f1 < .9 and s1 < s0 - .05 and s1 >= top / 3 - .002 and
              f2 == 1 and abs(s2 - top) < .002 and abs(alloc - (1 if up else top)) < .002)
        print(f"{'ok' if ok else 'FAIL'}: top end {pct}%{' of an upscaler' if up else ''}: factor, size {f0:.2f} {s0:.2f} -> "
              f"{f1:.2f} {s1:.2f} -> {f2:.2f} {s2:.2f}, allocated {alloc:.2f}")
        failed += not ok
        n += 1
    # Minimum resolution is a percent of the Render scale's size: a load too heavy for it stays there
    for pct, lowest in [(200, 75), (50, 75)]:
        out = subprocess.run([str(exe), 'top', str(pct), '0', str(lowest)], check=True, capture_output=True, text=True, env=env).stdout
        s1 = float(out.split()[3])
        ok = abs(s1 - pct * lowest / 1e4) < .002
        print(f"{'ok' if ok else 'FAIL'}: Render scale {pct}%, minimum {lowest}%: size {s1:.3f}")
        failed += not ok
        n += 1
    print(f'{n - failed} of {n} dynamic resolution cases passed')
    sys.exit(1 if failed else 0)
