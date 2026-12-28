"""The recommended video settings (runtime/settings.c settings_video_pick): PCs, what each gets and how big the world is
drawn then (runtime/nvn/output_scale.c), and that a player's file is only changed at a first start. No game files or
player settings are used."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parent.parent
NV, AMD, INTEL = '10de', '1002', '8086'
OFF, FSR3, DLSS = 0, 2, 4  # VUP_*
# (NVIDIA's own driver, DLSS runs, its file is there)
RUNS, NO_FILE, REFUSED, MESA = (1, 1, 1), (1, 0, 0), (1, 0, 1), (0, 0, 0)
FHD, QHD, UHD = (1920, 1080, 60), (2560, 1440, 144), (3840, 2160, 60)
GB = 1024
GTX1650 = (NV, 'NVIDIA GeForce GTX 1650', 0, 4 * GB, 12, 16)
GTX1660 = (NV, 'NVIDIA GeForce GTX 1660 SUPER', 0, 6 * GB, 12, 16)
RTX3060 = (NV, 'NVIDIA GeForce RTX 3060 Ti', 0, 8 * GB, 12, 16)
RTX4070 = (NV, 'NVIDIA GeForce RTX 4070', 0, 12 * GB, 16, 32)
UHD770 = (INTEL, 'Intel(R) UHD Graphics 770', 1, 16 * GB, 16, 32)

# (vendor, name, integrated, video memory MB, threads, RAM GB), display, driver ->
# (profile, resolution, upscaling, quality %, FPS)
PCS = [
    # 60 FPS: the slowest cards that held it in the players' logs (README.md), with 6 cores / 12 threads
    (GTX1660, FHD, NO_FILE, ('High', '1x', FSR3, 100, 60)),
    ((NV, 'NVIDIA GeForce RTX 2060', 0, 6 * GB, 12, 16), FHD, RUNS, ('High', '1x', DLSS, 100, 60)),
    ((NV, 'NVIDIA GeForce RTX 3050', 0, 8 * GB, 12, 16), FHD, NO_FILE, ('High', '1x', FSR3, 100, 60)),
    ((NV, 'NVIDIA GeForce RTX 3050 6GB Laptop GPU', 0, 6 * GB, 12, 16), FHD, NO_FILE, ('High', '1x', FSR3, 100, 60)),
    ((NV, 'NVIDIA GeForce RTX 3050 Ti Laptop GPU', 0, 4 * GB, 12, 16), FHD, NO_FILE, ('High', '1x', FSR3, 100, 60)),
    ((AMD, 'AMD Radeon RX 6600', 0, 8 * GB, 12, 16), FHD, MESA, ('High', '1x', OFF, 100, 60)),
    ((AMD, 'AMD Radeon RX 7600', 0, 8 * GB, 12, 16), FHD, MESA, ('High', '1x', OFF, 100, 60)),
    # ... and the slower ones: 60 as a ceiling, and no Native AA
    ((NV, 'NVIDIA GeForce RTX 3050 Laptop GPU', 0, 4 * GB, 12, 16), FHD, RUNS, ('Medium', '1x', OFF, 100, 60)),
    ((NV, 'NVIDIA GeForce GTX 1050 Ti', 0, 4 * GB, 12, 16), FHD, NO_FILE, ('Medium', '1x', OFF, 100, 60)),
    (GTX1650, FHD, NO_FILE, ('Medium', '1x', OFF, 100, 60)),
    ((NV, 'NVIDIA GeForce GTX 1060 6GB', 0, 6 * GB, 12, 16), (1920, 1200, 60), NO_FILE, ('Medium', '1x', OFF, 100, 60)),
    ((AMD, 'Radeon RX 580 Series', 0, 8 * GB, 12, 16), FHD, MESA, ('Medium', '1x', OFF, 100, 60)),
    ((AMD, 'AMD Radeon RX 6500 XT', 0, 4 * GB, 12, 16), FHD, MESA, ('Medium', '1x', OFF, 100, 60)),
    (RTX4070[:4] + (6, 32), FHD, RUNS, ('Medium', '1x', OFF, 100, 60)),  # (6 threads)
    # the same card on other displays: about 1080p drawn, the picture the fixed size nearest to the display
    (RTX3060, (1366, 768, 60), RUNS, ('High', '1x', DLSS, 100, 60)),
    (RTX3060, (1920, 1200, 60), RUNS, ('High', '1x', DLSS, 100, 60)),
    (RTX3060, (2560, 1080, 60), RUNS, ('High', '1x', DLSS, 67, 60)),
    (RTX3060, QHD, RUNS, ('High', '1.5x', DLSS, 67, 120)),
    (RTX3060, (2560, 1600, 165), RUNS, ('High', '1.5x', DLSS, 67, 120)),
    (RTX3060, (3440, 1440, 100), RUNS, ('High', '1.5x', DLSS, 58, 100)),
    (RTX3060, (3440, 1440, 100), REFUSED, ('High', '1.5x', FSR3, 59, 100)),
    (RTX3060, (3840, 1600, 100), RUNS, ('High', '1.5x', DLSS, 58, 100)),
    (RTX3060, (5120, 1440, 120), RUNS, ('High', '1.5x', DLSS, 50, 120)),
    (RTX3060, UHD, RUNS, ('High', '2x', DLSS, 50, 60)),
    (RTX3060, UHD, REFUSED, ('High', '2x', FSR3, 50, 60)),
    (RTX3060, (7680, 4320, 60), RUNS, ('High', '2x', DLSS, 50, 60)),
    # under 8 GB: rebuilt at 1.5x at the most
    (GTX1660, UHD, NO_FILE, ('High', '1.5x', FSR3, 67, 60)),
    # ... and Medium never: what that costs there isn't measured
    (GTX1650, QHD, NO_FILE, ('Medium', '1x', OFF, 100, 60)),
    (GTX1650, UHD, NO_FILE, ('Medium', '1x', OFF, 100, 60)),
    ((NV, 'NVIDIA GeForce RTX 3050 Laptop GPU', 0, 4 * GB, 12, 16), QHD, RUNS, ('Medium', '1x', OFF, 100, 60)),
    # Ultra: about 1620p drawn, never less than 1.5x's picture; the display's own rate, above 60 only with 12 threads
    (RTX4070, FHD, RUNS, ('Ultra', '1.5x', DLSS, 100, 60)),
    (RTX4070, (1920, 1080, 144), NO_FILE, ('Ultra', '1.5x', FSR3, 67, 144)),
    (RTX4070, (2560, 1440, 60), RUNS, ('Ultra', '1.5x', DLSS, 100, 60)),
    (RTX4070, QHD, RUNS, ('Ultra', '1.5x', DLSS, 67, 144)),
    (RTX4070, (2560, 1440, 72), RUNS, ('Ultra', '1.5x', DLSS, 67, 72)),
    (RTX4070, (2560, 1440, 70), RUNS, ('Ultra', '1.5x', DLSS, 100, 70)),
    (RTX4070[:4] + (8, 32), (2560, 1440, 144), RUNS, ('Ultra', '1.5x', DLSS, 100, 60)),
    (RTX4070, (3440, 1440, 100), RUNS, ('Ultra', '1.5x', DLSS, 67, 100)),
    (RTX4070, (3840, 2160, 165), RUNS, ('Ultra', '2x', DLSS, 67, 165)),
    (RTX4070, (3840, 2160, 75), NO_FILE, ('Ultra', '2x', FSR3, 67, 75)),
    (RTX4070, (3840, 2160, 50), RUNS, ('Ultra', '2x', DLSS, 67, 60)),
    (RTX4070[:4] + (8, 32), (3840, 2160, 165), RUNS, ('Ultra', '2x', DLSS, 67, 60)),
    (RTX4070[:4] + (16, 14), (3840, 2160, 165), RUNS, ('High', '2x', DLSS, 50, 120)),
    ((NV, 'NVIDIA GeForce RTX 3080', 0, 10 * GB, 16, 32), UHD, RUNS, ('Ultra', '2x', DLSS, 67, 60)),
    # not NVIDIA's own driver (AMD, also on Linux; Intel; NVK; DirectX 12): the sizes from before, by the profile alone
    ((AMD, 'AMD Radeon RX 9070 XT', 0, 16 * GB, 16, 32), UHD, MESA, ('Ultra', '1.5x', OFF, 100, 60)),
    ((AMD, 'AMD Radeon RX 7900 XT (RADV NAVI31)', 0, 20 * GB, 16, 32), (3840, 2160, 144), MESA, ('Ultra', '1.5x', OFF, 100, 144)),
    ((AMD, 'AMD Radeon RX 9060 XT', 0, 16 * GB, 16, 32), FHD, MESA, ('High', '1x', OFF, 100, 60)),
    ((AMD, 'AMD Radeon RX 6700 XT', 0, 12 * GB, 16, 32), QHD, MESA, ('Ultra', '1.5x', OFF, 100, 144)),
    ((AMD, 'AMD Radeon RX 5600 XT', 0, 6 * GB, 12, 16), UHD, MESA, ('High', '1x', OFF, 100, 60)),
    ((INTEL, 'Intel(R) Arc(TM) A770 Graphics', 0, 16 * GB, 16, 32), QHD, MESA, ('High', '1x', OFF, 100, 120)),
    ((NV, 'NVIDIA GeForce RTX 4070 (NVK AD104)', 0, 12 * GB, 16, 32), QHD, MESA, ('Ultra', '1.5x', OFF, 100, 144)),
    # Light: never an upscaler that rebuilds; 75% as before, on bigger displays no more than 1x (integrated: 1280x720)
    ((AMD, 'AMD Custom GPU 0932 (RADV VANGOGH)', 1, 8 * GB, 8, 16), (1280, 800, 90), MESA, ('Light', '75%', OFF, 100, 30)),
    (UHD770, FHD, MESA, ('Light', '75%', OFF, 100, 30)),
    (UHD770, (1920, 1200, 60), MESA, ('Light', '75%', OFF, 100, 30)),
    (UHD770, QHD, MESA, ('Light', '1x', OFF, 100, 30)),
    (UHD770, UHD, MESA, ('Light', '1x', OFF, 100, 30)),
    ((NV, 'NVIDIA GeForce GTX 750 Ti', 0, 2 * GB, 8, 16), QHD, NO_FILE, ('Light', '75%', OFF, 100, 30)),
    ((NV, 'NVIDIA GeForce GTX 750 Ti', 0, 2 * GB, 8, 16), UHD, NO_FILE, ('Light', '1x', OFF, 100, 30)),
    ((NV, 'NVIDIA GeForce RTX 3060', 0, 12 * GB, 4, 16), FHD, NO_FILE, ('Light', '75%', OFF, 100, 30)),
    (RTX4070[:4] + (16, 8), FHD, RUNS, ('Light', '75%', OFF, 100, 30)),
    # Ultra's limit is the display's own rate, whatever it is
    *[(RTX4070, (2560, 1440, hz), RUNS, ('Ultra', '1.5x', DLSS, 100 if hz < 72 else 67, fps))
      for hz, fps in ((59, 60), (60, 60), (75, 75), (143, 144), (144, 144), (164, 165), (165, 165), (170, 170), (239, 240), (240, 240), (360, 360))],
    # High's: the highest of 60, 72, 75, 90, 100 and 120 that the display shows
    *[(RTX3060, (1920, 1080, hz), RUNS, ('High', '1x', DLSS, 100, fps))
      for hz, fps in ((60, 60), (90, 90), (100, 100), (119, 120), (144, 120), (165, 120))],
    # ... also without an upscaler
    ((AMD, 'AMD Radeon RX 6600', 0, 8 * GB, 12, 16), (1920, 1080, 144), MESA, ('High', '1x', OFF, 100, 120)),
    # a display that isn't known: as 1080p at 60 Hz
    (RTX4070, (0, 0, 0), RUNS, ('Ultra', '1.5x', DLSS, 100, 60)),
]
def old_rate(profile):  # game versions 1.0.0 and 2.0.0
    return 60 if profile in ('High', 'Ultra') else 30


def written(profile, fps):  # (fps60, fps_target) for that limit
    return str(int(old_rate(profile) == 60)), 0 if fps == old_rate(profile) else fps


BUDGET = {'Medium': 1920 * 1080, 'High': 1920 * 1080, 'Ultra': 2880 * 1620}


def values(path):
    return dict(line.split(' = ', 1) if ' = ' in line else (line.split(' =')[0], '')
                for line in path.read_text(encoding='utf-8').splitlines() if ' =' in line)


with tempfile.TemporaryDirectory() as directory:
    directory = Path(directory)
    exe = directory / ('video-recommend.exe' if os.name == 'nt' else 'video-recommend')
    subprocess.run(shlex.split(os.environ.get('CC', 'clang')) +
                   ['-std=gnu11', '-Iruntime', *(['-I' + os.environ['DEPS'] + '/include'] if os.environ.get('DEPS') else []),
                    'runtime/settings.c', 'runtime/cosmetic_colour.c', 'runtime/nvn/output_scale.c',
                    'tools/test_video_recommend.c', '-o', str(exe), '-lm'], cwd=ROOT, check=True)
    env = {k: v for k, v in os.environ.items() if not k.startswith('LARECOMP_')}
    lines = ''.join('|'.join(map(str, card + display + driver)) + '\n' for card, display, driver, _ in PCS)
    out = subprocess.run([str(exe), 'pick'], input=lines, env=env, check=True, capture_output=True, text=True).stdout.splitlines()
    assert len(out) == len(PCS), out
    for (card, display, driver, want), line in zip(PCS, out):
        profile, size, up, share, fps, aniso, missing, now, fps60, target, *drawn = line.split('|')
        case = (card[1], display, line)
        up, share = int(up), int(share)
        assert (profile, size, up, share, int(fps)) == want, (case, want)
        assert int(aniso) == (profile != 'Light'), case
        assert int(now) == int(fps), case
        assert (fps60, int(target)) == written(profile, int(fps)), case
        # the line about NVIDIA's file: where FSR 3.1 is taken only because the file isn't there
        assert int(missing) == (up == FSR3 and driver == NO_FILE and 'RTX' in card[1]), case
        window, full, old_window, old_full = [(int(drawn[i]), int(drawn[i + 1])) for i in range(0, 8, 2)]
        if size != '75%':  # the same in the 1280x720 window that the game starts in and in full screen (Auto: its shape)
            assert abs(window[1] - full[1]) <= 1, case
        # never smaller than v0.1.34 drew it by more than the upscaler's own share. (Light on a big display: meant to be)
        assert window[1] >= old_window[1] * share // 100 - 1, case
        assert full[1] >= old_full[1] * share // 100 - 1 or (profile, size) == ('Light', '1x'), case
        if up:  # near the budget: at most 15% over it, unless Performance is still too much
            assert full[0] * full[1] <= BUDGET[profile] * 1.15 or share == 50, case
    count = len(PCS)

    # before 2.0.2: v0.1.34's cards alone get 60 (RTX 30xx xx60+ 8 GB, RX 6600+). Not known yet: as 2.0.2
    out = subprocess.run([str(exe), 'pick'], input=lines, env=dict(env, TEST_GAME='0'), check=True,
                         capture_output=True, text=True).stdout.splitlines()
    assert [x.split('|')[0] for x in out] == [case[3][0] for case in PCS], out
    count += len(out)
    for game in ('-1',):
        out = subprocess.run([str(exe), 'pick'], input=lines, env=dict(env, TEST_GAME=game), check=True,
                             capture_output=True, text=True).stdout.splitlines()
        for (card, _, _, want), line in zip(PCS, out):
            vendor, name, vram = card[0], card[1], card[3]
            model = next((int(w) for w in name.split() if w.isdigit()), 0)
            slow = (vendor == NV and ('GTX ' in name or 'RTX ' in name and (model < 3000 or model % 100 < 60 or vram < 8 * GB))
                    or vendor == AMD and 'RX ' in name and (model < 6000 or model % 1000 < 600 or vram < 8 * GB))
            expect = 'Medium' if slow and want[0] in ('High', 'Ultra') else want[0]
            assert line.split('|')[0] == expect, (game, name, line, expect)
            now, fps60, target = line.split('|')[7:10]
            assert int(now) == old_rate(expect), (name, line)
            assert (fps60, int(target)) == written(expect, int(line.split('|')[4])), (name, line)  # (2.0.2's rate, for later)
        count += len(out)
    for build, is_202 in [('b1f12fd919eae86a', '1'), ('7222e13ecf6adb32', '0'), ('8a1c86c437394b69', '0'),
                          ('0123456789abcdef', '0'), ('0', '0')]:
        out = subprocess.run([str(exe), 'build', build], env=env, check=True, capture_output=True, text=True).stdout
        assert out.strip() == is_202, (build, out)
        count += 1

    # the frame limit on game versions that know 30 and 60 only
    out = subprocess.run([str(exe), 'fps'], env=env, check=True, capture_output=True, text=True).stdout.splitlines()
    assert out == ['30 30 30', '60 30 30', '120 60 60', '170 60 60'], out
    count += len(out)

    # F1 > Frame limit: the display's own rate too, where no step is within 1 of it
    fixed = [30, 40, 45, 50, 60, 72, 75, 90, 100, 120, 144, 165, 240, 1000]
    for hz, own in [(0, None), (50, None), (59, None), (60, None), (61, None), (62, 62), (85, 85), (143, None), (144, None),
                    (170, 170), (180, 180), (200, 200), (241, None), (360, 360), (999, 998), (1000, 998)]:
        out = subprocess.run([str(exe), 'steps', str(hz)], env=env, check=True, capture_output=True, text=True).stdout
        assert [int(x) for x in out.split()] == sorted(fixed + ([own] if own else [])), (hz, out)
        count += 1

    ini = directory / 'test.ini'
    old = 'resolution = 1.5x\nupscaler = fsr1\nantialias = smaa\nfps60 = 1\nfps60_lock = 1\nfps_target = 0\n'
    picture = ['resolution', 'output_resolution', 'upscaler', 'dlss_render', 'temporal_aa', 'temporal_aa_render', 'antialias',
               'fps60', 'fps_target', 'aniso16']

    def start(text, any_rate=1, dlss=1, display=(3840, 2160, 165), **more):
        global count
        count += 1
        ini.write_text(text)
        r = subprocess.run([str(exe), 'start', str(any_rate), str(dlss), *map(str, display)],
                           env=dict(env, LARECOMP_SETTINGS=str(ini), **more), check=True, capture_output=True, text=True)
        out, _, smaa = r.stdout.strip().partition('applied ')
        w, h, rec, same = map(int, out.split()[-4:])
        return rec, same, values(ini), (w, h) if rec != 1 else int(smaa)

    # a first start (the release's own file): applied and answered. Written for older versions too: fps60 for a game
    # version without fps_target, and a resolution for a version that doesn't know output_resolution
    release = (ROOT / 'tools/za/za-default.ini').read_text(encoding='utf-8')
    rec, same, got, _ = start(release)
    assert rec == 2 and same and got['video_recommended'] == 'done'
    assert [got[k] for k in picture] == ['2x', '2x', 'dlss', '67', 'game', '100', 'off', '1', '165', '1'], got
    rec, same, got, _ = start(release, dlss=0, display=(2560, 1440, 144))
    assert [got[k] for k in picture] == ['1.5x', '1.5x', 'fsr1', '67', 'fsr3', '67', 'off', '1', '144', '1'], got
    rec, same, got, _ = start(release, display=(1920, 1080, 60), LARECOMP_VIDEO_PROFILE='medium')
    assert [got[k] for k in picture] == ['1x', '1x', 'fsr1', '67', 'game', '100', 'smaa', '0', '60', '1'], got
    # Light: plain texture filtering, whatever the file had
    rec, same, got, _ = start(release + 'aniso16 = 1\n', display=(1920, 1080, 60), LARECOMP_VIDEO_PROFILE='light')
    assert [got[k] for k in picture] == ['75%', 'match', 'fsr1', '67', 'game', '100', 'smaa', '0', '0', '0'], got
    # Aspect ratio: the picture's box in the display is what counts, for an upright display with Auto a 16:9 one
    for aspect, display, box in [('auto', (3440, 1440, 60), (3440, 1440)), ('original', (3440, 1440, 60), (2560, 1440)),
                                 ('4:3', (3840, 2160, 60), (2880, 2160)), ('16:10', (5120, 1440, 60), (2304, 1440)),
                                 ('21:9', (3840, 2160, 60), (3840, 1620)), ('21:9', (3440, 1440, 60), (3440, 1440)),
                                 ('auto', (1440, 2560, 60), (1440, 810)), ('original', (1440, 2560, 60), (1440, 810))]:
        rec, same, got, real = start(old + f'video_recommended = done\naspect = {aspect}\n', display=display)
        assert real == box, (aspect, display, real)
    # a first start before the game is there: 2.0.2's 60 FPS for an RTX 2060, and v0.1.34's 30 once it turns out older
    slow = dict(display=(1920, 1080, 60), TEST_GPU='NVIDIA GeForce RTX 2060')
    for any_rate, fps60, waits in [(-1, '1', True), (0, '0', False), (1, '1', False)]:
        rec, same, got, _ = start(release, any_rate, **slow)
        assert rec == 2 and got['fps60'] == fps60 and ('video_recommended_wait' in got) == waits, (any_rate, got)
    # ... at the next start too, with the picture as a first start on that version gives it
    for any_rate, display in [(0, (1920, 1080, 60)), (1, (1920, 1080, 60)), (0, (3840, 2160, 60)), (1, (3840, 2160, 60))]:
        pc = dict(slow, display=display)
        fresh = start(release, any_rate, **pc)[2]
        start(release, -1, **pc)
        got = start(ini.read_text(), any_rate, **pc)[2]
        assert [got[k] for k in picture] == [fresh[k] for k in picture], (any_rate, display, got, fresh)
    # each profile's frame limit, with the version known at the start (1: 2.0.2, 0: older), not yet (-1), or later
    # (fps60 is what older versions go by, fps_target what 2.0.2 does: both are there whichever is played first)
    for profile, want in [('ultra', ('1', '165')), ('high', ('1', '120')), ('medium', ('0', '60')), ('light', ('0', '0'))]:
        for first, any_rate in [(None, -1), (None, 0), (None, 1), (-1, 0), (-1, 1)]:
            pc = dict(LARECOMP_VIDEO_PROFILE=profile)
            if first is None:
                got = start(release, any_rate, **pc)[2]
            else:
                start(release, first, **pc)
                got = start(ini.read_text(), any_rate, **pc)[2]
            assert (got['fps60'], got['fps_target']) == want, (profile, first, any_rate, got)
    # ... but never over what the player changed meanwhile: on 2.0.2 and on an older version it stays, and only the rest goes
    # to that version's
    for card in (slow, dict(display=(3840, 2160, 165))):
        for any_rate in (1, 0):
            fresh = start(release, any_rate, **card)[2]
            for mine, own in [('size', {'resolution': '75%'}), ('filter', {'aniso16': '0'}), ('edges', {'antialias': 'smaa'}),
                              ('limit', {'fps60': '1', 'fps_target': '40'})]:
                got = start(release, any_rate, TEST_MINE=mine, **card)[2]
                want = {k: fresh[k] for k in picture}
                if mine == 'size':  # (the upscaler stays with it: together they are one picture)
                    newer = start(release, 1, **card)[2]
                    want = dict(want, output_resolution=got['output_resolution'],
                                **{k: newer[k] for k in ('upscaler', 'dlss_render', 'temporal_aa', 'temporal_aa_render', 'antialias')})
                want.update(own)
                assert {k: got[k] for k in picture} == want, (card, any_rate, mine, {k: got[k] for k in picture}, want)
                assert 'video_recommended_wait' not in got, (card, any_rate, mine)

    # a player who answered: nothing changes, not a byte
    for answered in [old + 'video_recommended = done\n', 'resolution = 1x\nfps60 = 0\nvideo_recommended = done\n']:
        rec, same, *_ = start(answered)
        assert rec == 2 and not same and ini.read_text() == answered
    # a file that says nothing about the picture (a launcher's, which starts the game with --play): a first start too
    said = ['resolution = 1.5x', 'resolution = auto', 'output_resolution = match', 'render = native 100 match', 'resolution_dynamic = 0',
            'upscaling_dynamic = 0', 'upscaler = fsr1', 'upscaler = auto', 'temporal_aa = game', 'temporal_aa_render = 100',
            'dlss_render = 67', 'antialias = off', 'aniso16 = 1', 'fps60 = 0', 'fps60_lock = 0', 'fps_target = 0']
    for text in ['', 'fullscreen = 0\n', 'volume = 0.5\nfullscreen = 1\ndraw_distance = 150\nshadow_resolution = 2\n']:
        rec, same, got, _ = start(text)
        assert rec == 2 and same and got['video_recommended'] == 'done', (text, got)
        assert [got[k] for k in picture] == ['2x', '2x', 'dlss', '67', 'game', '100', 'off', '1', '165', '1'], (text, got)
        # ... but with a single line of what it sets, or the question left open, nothing changes without a yes
        for line in said + ['video_recommended = none']:
            rec, same, *_ = start(text + line + '\n')
            assert rec == 1 and ini.read_text() == text + line + '\n', (text, line, rec)
    assert start('resolution = 1x\nfps60 = 0\nvideo_recommended = auto\n')[2]['resolution'] == '2x'  # (asked for: RecompLauncher)
    # F1's row: In use only with the texture filtering, and without SMAA after DLSS. The question before PLAY doesn't ask
    # for those alone
    start(release)
    done = ini.read_text()
    for change, use in [(('', ''), 2), (('aniso16 = 1', 'aniso16 = 0'), 1), (('antialias = off', 'antialias = smaa'), 1),
                        (('fps_target = 165', 'fps_target = 120'), 0), (('dlss_render = 67', 'dlss_render = 50'), 0)]:
        assert change[0] in done and start(done.replace(*change))[1] == use, change
    # a file from before the question: asked (nothing written meanwhile), unless it already has the same picture
    rec, same, *_ = start(old)
    assert rec == 1 and not same and ini.read_text() == old
    # upscaling out, on a card that gets none: SMAA on again. Off stays off for a player who had no upscaling
    for had, smaa in [('upscaler = dlss\ndlss_render = 50\n', 1), ('temporal_aa = fsr3\n', 1), ('upscaler = fsr1\n', 0)]:
        *_, now = start('resolution = 1.5x\nantialias = off\n' + had, display=(1920, 1080, 60), LARECOMP_VIDEO_PROFILE='medium')
        assert now == smaa, (had, now)
    # yes in a game started with --play: DLSS was taken by the card, its driver and the file. The next start knows. Where it
    # doesn't run, what is recommended without it takes its place, and stays the recommendation with that driver
    ask = 'fullscreen = 1\n' + old
    file = dict(TEST_FILE='1', TEST_DRIVER='77')
    without = start(release, dlss=0, **file)[2]
    def yes():
        rec, _, got, _ = start(ask, dlss=0, TEST_NGX_OFF='1', TEST_YES='1', **file)
        assert got['upscaler'] == 'dlss' and got['video_recommended_dlss'] == 'try' and got['video_recommended'] == 'done', got
        return ini.read_text()
    rec, same, got, _ = start(yes(), dlss=0, **file)
    assert [got[k] for k in picture] == [without[k] for k in picture] and got['temporal_aa'] == 'fsr3' and same == 2, got
    assert got['video_no_dlss_driver'] == '77' and 'video_recommended_dlss' not in got, got
    failed = ini.read_text()
    for driver, use in [('77', 2), ('78', 0)]:  # (another driver: worth another try)
        assert start(failed, dlss=0, TEST_NGX_OFF='1', TEST_FILE='1', TEST_DRIVER=driver)[1] == use, driver
        assert ini.read_text() == failed
    rec, same, got, _ = start(yes(), **file)  # (it runs)
    assert got['upscaler'] == 'dlss' and same == 2 and not {'video_no_dlss_driver', 'video_recommended_dlss'} & set(got), got
    mine = yes().replace('dlss_render = 67', 'dlss_render = 50')  # (changed since: left alone)
    got = start(mine, dlss=0, **file)[2]
    assert (got['upscaler'], got['dlss_render']) == ('dlss', '50'), got
    # a card without the file, or one that isn't an RTX: never guessed
    assert start(ask, dlss=0, TEST_NGX_OFF='1', TEST_YES='1')[2]['temporal_aa'] == 'fsr3'
    assert start(ask, dlss=0, TEST_NGX_OFF='1', TEST_YES='1', TEST_GPU='NVIDIA GeForce GTX 1080 Ti', **file)[2]['upscaler'] != 'dlss'
    # Native in the window a new player starts with draws 720 lines, not 1x's 1080: asked. In full screen it is the same
    for full, equal in [(0, False), (1, True)]:
        rec, same, *_ = start(f'resolution = match\nfullscreen = {full}\nfps60 = 1\nfps60_lock = 1\naniso16 = 1\n', dlss=0,
                              display=(1920, 1080, 60), TEST_GPU='AMD Radeon RX 6600')
        assert rec == 1 and bool(same) == equal, (full, same)
    # sizes are compared by what they come to on this display: in full screen 50% of 4K is 1x, in a window it is less
    for word, full, equal in [('50%', 1, True), ('75%', 1, False), ('1x', 1, True), ('50%', 0, False), ('1x', 0, True)]:
        rec, same, *_ = start(f'resolution = {word}\nfullscreen = {full}\nfps60 = 0\n', display=(3840, 2160, 60), LARECOMP_VIDEO_PROFILE='light')
        assert bool(same) == equal, (word, full, rec, same)
    mine = 'fullscreen = 1\nresolution = 1x\noutput_resolution = {}\nupscaler = dlss\ndlss_render = 67\nfps60 = 1\nfps_target = {}\n'
    for size, fps, any_rate, equal in [('2x', 165, 1, True), ('match', 165, 1, True), ('1x', 165, 1, False), ('2x', 0, 1, False),
                                       ('2x', 0, 0, True), ('2x', 165, 0, True)]:  # (any_rate 0: a game version with 30 and 60)
        rec, same, *_ = start(mine.format(size, fps), any_rate)
        assert rec == 1 and bool(same) == equal, (size, fps, any_rate, same)

    # NVIDIA's library, over a second of the start (dlaa.c vk_dlaa_wanted): for a first start and for the question before PLAY,
    # not for --play with the question open - F1's row goes without it
    source = (ROOT / 'runtime/nvn/vulkan/dlaa.c').read_text(encoding='utf-8')
    wanted = source[source.index('bool vk_dlaa_wanted(void) {'):]
    probe = directory / 'wanted.c'
    probe.write_text('#include <stdio.h>\n#include <stdlib.h>\n#include "settings.h"\n#define DLSS_THERE atoi(v[4])\nSettings g_settings;\n'
                     'int g_start_screen;\nstatic char **v;\n' + wanted[:wanted.index('\n}\n') + 3] +
                     'int main(int n, char **a) { v = a; g_settings.video_rec = atoi(a[1]), g_start_screen = atoi(a[2]);\n'
                     '    if (atoi(a[3])) g_settings.upscaler = UPSCALE_DLSS; else g_settings.upscaler = UPSCALE_SHARP;\n'
                     '    printf("%d", vk_dlaa_wanted()); return n - 5; }\n', encoding='utf-8')
    wants = directory / ('wanted.exe' if os.name == 'nt' else 'wanted')
    subprocess.run(shlex.split(os.environ.get('CC', 'clang')) + ['-std=gnu11', '-Iruntime', str(probe), '-o', str(wants)], cwd=ROOT, check=True)
    AUTO, ASK, DONE = 0, 1, 2
    for rec, screen, dlss, file, want in [(ASK, 0, 0, 1, 0), (ASK, 1, 0, 1, 1), (ASK, 1, 0, 0, 0), (AUTO, 0, 0, 1, 1), (AUTO, 0, 0, 0, 0),
                                          (DONE, 0, 0, 1, 0), (DONE, 1, 0, 1, 0), (ASK, 0, 1, 1, 1), (DONE, 0, 1, 0, 1)]:
        out = subprocess.run([str(wants), *map(str, (rec, screen, dlss, file))], env=env, check=True, capture_output=True, text=True).stdout
        assert out == str(want), (rec, screen, dlss, file, out)
        count += 1
    print(f'{count} recommended video settings cases passed')
