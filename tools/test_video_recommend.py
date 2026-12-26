"""The recommended video settings (runtime/settings.c settings_video_pick): PCs and what each gets, and that a player's
file is only changed at a first start. No game files or player settings are used."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parent.parent
NV, AMD, INTEL = '10de', '1002', '8086'
OFF, FSR3, DLSS = 0, 2, 4  # VUP_*
FHD, QHD, UHD = (1920, 1080, 60), (2560, 1440, 144), (3840, 2160, 60)
GB = 1024

# (vendor, name, integrated, video memory MB, threads, RAM GB, display, upscaling that runs) ->
# (profile, resolution, upscaling, quality %, FPS)
PCS = [
    # 60 FPS: the slowest cards that held it in the players' logs (README.md), with 6 cores / 12 threads
    ((NV, 'NVIDIA GeForce GTX 1660 SUPER', 0, 6 * GB, 12, 16, FHD, FSR3), ('High', '1x', FSR3, 100, 60)),
    ((NV, 'NVIDIA GeForce RTX 2060', 0, 6 * GB, 12, 16, FHD, DLSS), ('High', '1x', DLSS, 100, 60)),
    ((NV, 'NVIDIA GeForce RTX 3050', 0, 8 * GB, 12, 16, FHD, FSR3), ('High', '1x', FSR3, 100, 60)),
    ((NV, 'NVIDIA GeForce RTX 3050 6GB Laptop GPU', 0, 6 * GB, 12, 16, FHD, FSR3), ('High', '1x', FSR3, 100, 60)),
    ((NV, 'NVIDIA GeForce RTX 3050 Ti Laptop GPU', 0, 4 * GB, 12, 16, FHD, FSR3), ('High', '1x', FSR3, 100, 60)),
    ((AMD, 'AMD Radeon RX 6600', 0, 8 * GB, 12, 16, FHD, OFF), ('High', '1x', OFF, 100, 60)),
    ((AMD, 'AMD Radeon RX 7600', 0, 8 * GB, 12, 16, FHD, OFF), ('High', '1x', OFF, 100, 60)),
    # ... and no slower ones: 30
    ((NV, 'NVIDIA GeForce RTX 3050 Laptop GPU', 0, 4 * GB, 12, 16, FHD, FSR3), ('Medium', '1x', FSR3, 100, 30)),
    ((NV, 'NVIDIA GeForce GTX 1650', 0, 4 * GB, 12, 16, FHD, FSR3), ('Medium', '1x', FSR3, 100, 30)),
    ((NV, 'NVIDIA GeForce GTX 1060 6GB', 0, 6 * GB, 12, 16, FHD, FSR3), ('Medium', '1x', FSR3, 100, 30)),
    ((AMD, 'Radeon RX 580 Series', 0, 8 * GB, 12, 16, FHD, OFF), ('Medium', '1x', OFF, 100, 30)),
    ((AMD, 'AMD Radeon RX 6500 XT', 0, 4 * GB, 12, 16, FHD, OFF), ('Medium', '1x', OFF, 100, 30)),
    ((NV, 'NVIDIA GeForce RTX 4070', 0, 12 * GB, 6, 32, FHD, DLSS), ('Medium', '1x', DLSS, 100, 30)),  # (6 threads)
    # the same card on bigger displays: about 1080p drawn, the picture the display's own
    ((NV, 'NVIDIA GeForce RTX 3060 Ti', 0, 8 * GB, 12, 16, QHD, DLSS), ('High', 'match', DLSS, 67, 60)),
    ((NV, 'NVIDIA GeForce RTX 3060 Ti', 0, 8 * GB, 12, 16, UHD, DLSS), ('High', '2x', DLSS, 50, 60)),
    ((NV, 'NVIDIA GeForce RTX 3060 Ti', 0, 8 * GB, 12, 16, (3440, 1440, 100), FSR3), ('High', 'match', FSR3, 67, 60)),
    ((NV, 'NVIDIA GeForce RTX 3060 Ti', 0, 8 * GB, 12, 16, (3840, 1600, 100), DLSS), ('High', 'match', DLSS, 58, 60)),
    ((NV, 'NVIDIA GeForce RTX 3060 Ti', 0, 8 * GB, 12, 16, (3840, 1600, 100), FSR3), ('High', 'match', FSR3, 59, 60)),
    ((NV, 'NVIDIA GeForce RTX 3060 Ti', 0, 8 * GB, 12, 16, (5120, 1440, 120), DLSS), ('High', 'match', DLSS, 50, 60)),
    ((NV, 'NVIDIA GeForce RTX 3060 Ti', 0, 8 * GB, 12, 16, (1920, 1200, 60), DLSS), ('High', 'match', DLSS, 100, 60)),
    ((NV, 'NVIDIA GeForce RTX 3060 Ti', 0, 8 * GB, 12, 16, (7680, 4320, 60), DLSS), ('High', '2x', DLSS, 50, 60)),
    ((NV, 'NVIDIA GeForce RTX 3060 Ti', 0, 8 * GB, 12, 16, (1366, 768, 60), DLSS), ('High', 'match', DLSS, 100, 60)),
    # under 8 GB: rebuilt at 1620 lines at the most
    ((NV, 'NVIDIA GeForce GTX 1660 SUPER', 0, 6 * GB, 12, 16, UHD, FSR3), ('High', '1.5x', FSR3, 67, 60)),
    ((NV, 'NVIDIA GeForce GTX 1650', 0, 4 * GB, 12, 16, QHD, FSR3), ('Medium', 'match', FSR3, 67, 30)),
    # Ultra: about 1620p drawn; above 60 FPS with a faster display, 120 at the most, and 12 threads
    ((NV, 'NVIDIA GeForce RTX 4070', 0, 12 * GB, 16, 32, FHD, DLSS), ('Ultra', '1x', DLSS, 100, 60)),
    ((NV, 'NVIDIA GeForce RTX 4070', 0, 12 * GB, 16, 32, QHD, DLSS), ('Ultra', 'match', DLSS, 100, 120)),
    ((NV, 'NVIDIA GeForce RTX 4070', 0, 12 * GB, 16, 32, (3840, 2160, 165), DLSS), ('Ultra', '2x', DLSS, 67, 120)),
    ((NV, 'NVIDIA GeForce RTX 4070', 0, 12 * GB, 16, 32, (3840, 2160, 75), FSR3), ('Ultra', '2x', FSR3, 67, 75)),
    ((NV, 'NVIDIA GeForce RTX 4070', 0, 12 * GB, 16, 32, (3440, 1440, 100), DLSS), ('Ultra', 'match', DLSS, 100, 100)),
    ((NV, 'NVIDIA GeForce RTX 4070', 0, 12 * GB, 16, 32, (3840, 2160, 50), DLSS), ('Ultra', '2x', DLSS, 67, 60)),
    ((NV, 'NVIDIA GeForce RTX 4070', 0, 12 * GB, 8, 32, (3840, 2160, 165), DLSS), ('Ultra', '2x', DLSS, 67, 60)),
    ((NV, 'NVIDIA GeForce RTX 4070', 0, 12 * GB, 16, 14, (3840, 2160, 165), DLSS), ('High', '2x', DLSS, 50, 60)),
    ((NV, 'NVIDIA GeForce RTX 3080', 0, 10 * GB, 16, 32, UHD, DLSS), ('Ultra', '2x', DLSS, 67, 60)),
    # nothing that rebuilds the picture (AMD on Windows): the sizes from before, by the profile alone
    ((AMD, 'AMD Radeon RX 9070 XT', 0, 16 * GB, 16, 32, (3840, 2160, 60), OFF), ('Ultra', '1.5x', OFF, 100, 60)),
    ((AMD, 'AMD Radeon RX 9060 XT', 0, 16 * GB, 16, 32, FHD, OFF), ('High', '1x', OFF, 100, 60)),
    ((AMD, 'AMD Radeon RX 6700 XT', 0, 12 * GB, 16, 32, QHD, OFF), ('Ultra', '1.5x', OFF, 100, 120)),
    ((AMD, 'AMD Radeon RX 5600 XT', 0, 6 * GB, 12, 16, UHD, OFF), ('High', '1x', OFF, 100, 60)),
    ((INTEL, 'Intel(R) Arc(TM) A770 Graphics', 0, 16 * GB, 16, 32, QHD, OFF), ('High', '1x', OFF, 100, 60)),
    # Light: never an upscaler that rebuilds, 75% up to 1080p as before, less of a bigger display
    ((AMD, 'AMD Custom GPU 0932 (RADV VANGOGH)', 1, 8 * GB, 8, 16, (1280, 800, 90), FSR3), ('Light', '75%', OFF, 100, 30)),
    ((INTEL, 'Intel(R) UHD Graphics 770', 1, 16 * GB, 16, 32, FHD, OFF), ('Light', '75%', OFF, 100, 30)),
    ((INTEL, 'Intel(R) UHD Graphics 770', 1, 16 * GB, 16, 32, QHD, OFF), ('Light', '50%', OFF, 100, 30)),
    ((INTEL, 'Intel(R) UHD Graphics 770', 1, 16 * GB, 16, 32, UHD, OFF), ('Light', '1x', OFF, 100, 30)),  # (1280x720)
    ((NV, 'NVIDIA GeForce GTX 750 Ti', 0, 2 * GB, 8, 16, UHD, FSR3), ('Light', '50%', OFF, 100, 30)),
    ((NV, 'NVIDIA GeForce RTX 3060', 0, 12 * GB, 4, 16, FHD, FSR3), ('Light', '75%', OFF, 100, 30)),
    ((NV, 'NVIDIA GeForce RTX 4070', 0, 12 * GB, 16, 8, FHD, DLSS), ('Light', '75%', OFF, 100, 30)),
    # a display that isn't known: as 1080p at 60 Hz
    ((NV, 'NVIDIA GeForce RTX 4070', 0, 12 * GB, 16, 32, (0, 0, 0), DLSS), ('Ultra', '1x', DLSS, 100, 60)),
]
BUDGET = {'Light': 1440 * 810, 'Medium': 1920 * 1080, 'High': 1920 * 1080, 'Ultra': 2880 * 1620}
LINES = {'1x': 1080, '1.5x': 1620, '2x': 2160}


def values(path):
    return dict(line.split(' = ', 1) if ' = ' in line else (line.split(' =')[0], '')
                for line in path.read_text(encoding='utf-8').splitlines() if ' =' in line)


with tempfile.TemporaryDirectory() as directory:
    directory = Path(directory)
    exe = directory / ('video-recommend.exe' if os.name == 'nt' else 'video-recommend')
    subprocess.run(shlex.split(os.environ.get('CC', 'clang')) +
                   ['-std=gnu11', '-Iruntime', *(['-I' + os.environ['DEPS'] + '/include'] if os.environ.get('DEPS') else []),
                    'runtime/settings.c', 'runtime/cosmetic_colour.c', 'tools/test_video_recommend.c', '-o', str(exe), '-lm'],
                   cwd=ROOT, check=True)
    env = {k: v for k, v in os.environ.items() if not k.startswith('LARECOMP_')}
    lines = ''.join(f'{v}|{name}|{igpu}|{mb}|{threads}|{ram}|{d[0]}|{d[1]}|{d[2]}|{up}\n'
                    for (v, name, igpu, mb, threads, ram, d, up), _ in PCS)
    out = subprocess.run([str(exe), 'pick'], input=lines, env=env, check=True, capture_output=True, text=True).stdout.splitlines()
    assert len(out) == len(PCS), out
    for (pc, want), line in zip(PCS, out):
        profile, size, up, share, fps, whole = line.split('|')
        assert (profile, size, int(up), int(share), int(fps)) == want, (pc, want, line)
        if int(up):  # the drawn world stays near the budget: at most 15% over it, unless Performance is still too much
            w, h = pc[6][:2] if pc[6][0] else (1920, 1080)
            k = LINES.get(size, h) / h * int(share) / 100
            assert w * h * k * k <= BUDGET[profile] * 1.15 or int(share) == 50, (pc, line)
            # what is left when upscaling is turned off in F1: the size without it, not the display's
            assert whole == ('1.5x' if profile == 'Ultra' else '1x') if int(share) < 100 else whole == size, (pc, line)
    count = len(PCS)

    ini = directory / 'test.ini'
    old = 'resolution = 1.5x\nupscaler = fsr1\nantialias = smaa\nfps60 = 1\nfps60_lock = 1\nfps_target = 0\n'
    picture = ['resolution', 'output_resolution', 'upscaler', 'dlss_render', 'temporal_aa', 'temporal_aa_render', 'antialias',
               'fps60', 'fps_target', 'aniso16']

    def start(text, any_rate=1, up=DLSS, display=(3840, 2160, 165)):
        ini.write_text(text)
        r = subprocess.run([str(exe), 'start', str(any_rate), str(up), *map(str, display)],
                           env=dict(env, LARECOMP_SETTINGS=str(ini)), check=True, capture_output=True, text=True)
        rec, same = r.stdout.split()[-2:]
        return int(rec), bool(int(same)), values(ini)

    # a first start (the release's own file): applied and answered. Written for older versions too: fps60 for a game
    # version without fps_target, and a resolution for a version that doesn't know output_resolution
    release = (ROOT / 'tools/za/za-default.ini').read_text(encoding='utf-8')
    rec, same, got = start(release)
    assert rec == 2 and same and got['video_recommended'] == 'done'
    assert [got[k] for k in picture] == ['1.5x', '2x', 'dlss', '67', 'game', '100', 'off', '1', '120', '1'], got
    rec, same, got = start(release, up=FSR3, display=(2560, 1440, 60))
    assert [got[k] for k in picture] == ['match', 'match', 'fsr1', '67', 'fsr3', '100', 'off', '1', '0', '1'], got
    rec, same, got = start(release, up=OFF, display=(3840, 2160, 60))
    assert [got[k] for k in picture] == ['1.5x', 'match', 'fsr1', '67', 'game', '100', 'smaa', '1', '0', '1'], got
    # a player who answered: nothing changes, not a byte
    for answered in [old + 'video_recommended = done\n', 'resolution = 1x\nfps60 = 0\nvideo_recommended = done\n']:
        rec, same, _ = start(answered)
        assert rec == 2 and not same and ini.read_text() == answered
    # a file from before the question: asked (nothing written meanwhile), unless it already has the same picture
    rec, same, _ = start(old)
    assert rec == 1 and not same and ini.read_text() == old
    mine = 'resolution = 1x\noutput_resolution = {}\nupscaler = dlss\ndlss_render = 67\nfps60 = 1\nfps_target = {}\n'
    for size, fps, any_rate, equal in [('2x', 120, 1, True), ('match', 120, 1, True), ('1x', 120, 1, False), ('2x', 0, 1, False),
                                       ('2x', 0, 0, True), ('2x', 120, 0, True)]:  # (any_rate 0: a game version with 30 and 60)
        rec, same, _ = start(mine.format(size, fps), any_rate)
        assert rec == 1 and same == equal, (size, fps, any_rate, same)
    count += 11
    print(f'{count} recommended video settings cases passed')
