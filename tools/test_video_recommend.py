"""The recommended video settings (runtime/settings.c settings_video_pick): PCs, what each gets and how big the world is
drawn then (runtime/nvn/output_scale.c), and that a player's file is only changed at a first start. No game files or
player settings are used."""
import json
import os
from pathlib import Path
import re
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
GTX750 = (NV, 'NVIDIA GeForce GTX 750 Ti', 0, 2 * GB, 8, 16)
DECK = (AMD, 'AMD Custom GPU 0932 (RADV VANGOGH)', 1, 8 * GB, 8, 16)
LCD, OLED = 1, 2  # DECK_*
UHD770 = (INTEL, 'Intel(R) UHD Graphics 770', 1, 16 * GB, 16, 32)

# What displays report (each: those no larger than itself). And Wayland often nothing but the display's own
MODES = [(5120, 2880), (5120, 1440), (3840, 2400), (3840, 2160), (3840, 1080), (3440, 1440), (3200, 1800), (2560, 1600), (2560, 1440),
         (2560, 1080), (2048, 1152), (1920, 1200), (1920, 1080), (1680, 1050), (1600, 1200), (1600, 900), (1440, 900), (1366, 768),
         (1280, 800), (1280, 720), (1024, 768)]


def modes(display):
    return ' '.join(f'{w}x{h}' for w, h in MODES if w <= display[0] and h <= display[1])


# (vendor, name, integrated, video memory MB, threads, RAM GB), display, driver ->
# (profile, Output resolution ('' : Native), upscaling, quality %, FPS)[, a Steam Deck's model]. Render scale is always 100%
PCS = [
    # 60 FPS: the slowest cards that held it in the players' logs (README.md), with 6 cores / 12 threads
    (GTX1660, FHD, NO_FILE, ('High', '', FSR3, 100, 60)),
    ((NV, 'NVIDIA GeForce RTX 2060', 0, 6 * GB, 12, 16), FHD, RUNS, ('High', '', DLSS, 100, 60)),
    ((NV, 'NVIDIA GeForce RTX 3050', 0, 8 * GB, 12, 16), FHD, NO_FILE, ('High', '', FSR3, 100, 60)),
    ((NV, 'NVIDIA GeForce RTX 3050 6GB Laptop GPU', 0, 6 * GB, 12, 16), FHD, NO_FILE, ('High', '', FSR3, 100, 60)),
    ((NV, 'NVIDIA GeForce RTX 3050 Ti Laptop GPU', 0, 4 * GB, 12, 16), FHD, NO_FILE, ('High', '', FSR3, 100, 60)),
    ((AMD, 'AMD Radeon RX 6600', 0, 8 * GB, 12, 16), FHD, MESA, ('High', '', OFF, 100, 60)),
    ((AMD, 'AMD Radeon RX 7600', 0, 8 * GB, 12, 16), FHD, MESA, ('High', '', OFF, 100, 60)),
    # ... and the slower ones: 60 as a ceiling, and no Native AA
    ((NV, 'NVIDIA GeForce RTX 3050 Laptop GPU', 0, 4 * GB, 12, 16), FHD, RUNS, ('Medium', '', OFF, 100, 60)),
    ((NV, 'NVIDIA GeForce GTX 1050 Ti', 0, 4 * GB, 12, 16), FHD, NO_FILE, ('Medium', '', OFF, 100, 60)),
    (GTX1650, FHD, NO_FILE, ('Medium', '', OFF, 100, 60)),
    ((NV, 'NVIDIA GeForce GTX 1060 6GB', 0, 6 * GB, 12, 16), (1920, 1200, 60), NO_FILE, ('Medium', '', OFF, 100, 60)),
    ((AMD, 'Radeon RX 580 Series', 0, 8 * GB, 12, 16), FHD, MESA, ('Medium', '', OFF, 100, 60)),
    ((AMD, 'AMD Radeon RX 6500 XT', 0, 4 * GB, 12, 16), FHD, MESA, ('Medium', '', OFF, 100, 60)),
    (RTX4070[:4] + (6, 32), FHD, RUNS, ('Medium', '', OFF, 100, 60)),  # (6 threads)
    # the same card on other displays: the picture is the display's, about 1080p of it drawn
    (RTX3060, (1366, 768, 60), RUNS, ('High', '', DLSS, 100, 60)),
    (RTX3060, (1920, 1200, 60), RUNS, ('High', '', DLSS, 100, 60)),
    (RTX3060, (2560, 1080, 60), RUNS, ('High', '', DLSS, 67, 60)),
    (RTX3060, QHD, RUNS, ('High', '', DLSS, 67, 120)),
    (RTX3060, (2560, 1600, 165), RUNS, ('High', '', DLSS, 67, 120)),
    (RTX3060, (3440, 1440, 100), RUNS, ('High', '', DLSS, 67, 100)),
    (RTX3060, (3440, 1440, 100), REFUSED, ('High', '', FSR3, 67, 100)),
    (RTX3060, (3840, 1600, 100), RUNS, ('High', '', DLSS, 58, 100)),
    (RTX3060, (3840, 1600, 100), REFUSED, ('High', '', FSR3, 59, 100)),
    (RTX3060, (5120, 1440, 120), RUNS, ('High', '', DLSS, 50, 120)),
    (RTX3060, UHD, RUNS, ('High', '', DLSS, 50, 60)),
    (RTX3060, UHD, REFUSED, ('High', '', FSR3, 50, 60)),
    # ... but no more than 4K, or 1440 lines with under 8 GB
    (RTX3060, (7680, 4320, 60), RUNS, ('High', '3840x2160', DLSS, 50, 60)),
    (RTX4070, (5120, 2880, 60), RUNS, ('Ultra', '3840x2160', DLSS, 67, 60)),
    (GTX1660, UHD, NO_FILE, ('High', '2560x1440', FSR3, 67, 60)),
    (GTX1660, (2560, 1440, 60), NO_FILE, ('High', '', FSR3, 67, 60)),
    # Medium never has an upscaler: what that costs there isn't measured. A bigger display's picture is smaller instead
    (GTX1650, QHD, NO_FILE, ('Medium', '1920x1080', OFF, 100, 60)),
    (GTX1650, UHD, NO_FILE, ('Medium', '1920x1080', OFF, 100, 60)),
    ((NV, 'NVIDIA GeForce RTX 3050 Laptop GPU', 0, 4 * GB, 12, 16), QHD, RUNS, ('Medium', '1920x1080', OFF, 100, 60)),
    # Ultra: about 1620p drawn; the display's own rate, above 60 only with 12 threads. On a fast display above 1200 lines
    # Quality at the least
    (RTX4070, FHD, RUNS, ('Ultra', '', DLSS, 100, 60)),
    (RTX4070, (1920, 1080, 144), RUNS, ('Ultra', '', DLSS, 100, 144)),
    (RTX4070, (1920, 1080, 144), NO_FILE, ('Ultra', '', FSR3, 100, 144)),
    (RTX4070, (2560, 1440, 60), RUNS, ('Ultra', '', DLSS, 100, 60)),
    (RTX4070, QHD, RUNS, ('Ultra', '', DLSS, 67, 144)),
    (RTX4070, (2560, 1440, 72), RUNS, ('Ultra', '', DLSS, 67, 72)),
    (RTX4070, (2560, 1440, 70), RUNS, ('Ultra', '', DLSS, 100, 70)),
    (RTX4070[:4] + (8, 32), (2560, 1440, 144), RUNS, ('Ultra', '', DLSS, 100, 60)),
    (RTX4070, (3440, 1440, 100), RUNS, ('Ultra', '', DLSS, 67, 100)),
    (RTX4070, (3840, 2160, 165), RUNS, ('Ultra', '', DLSS, 67, 165)),
    (RTX4070, (3840, 2160, 75), NO_FILE, ('Ultra', '', FSR3, 67, 75)),
    (RTX4070, (3840, 2160, 50), RUNS, ('Ultra', '', DLSS, 67, 60)),
    (RTX4070[:4] + (8, 32), (3840, 2160, 165), RUNS, ('Ultra', '', DLSS, 67, 60)),
    (RTX4070[:4] + (16, 14), (3840, 2160, 165), RUNS, ('High', '', DLSS, 50, 120)),
    ((NV, 'NVIDIA GeForce RTX 3080', 0, 10 * GB, 16, 32), UHD, RUNS, ('Ultra', '', DLSS, 67, 60)),
    # not NVIDIA's own driver (AMD, also on Linux; Intel; NVK; DirectX 12): no upscaler, a smaller picture on bigger displays
    ((AMD, 'AMD Radeon RX 9070 XT', 0, 16 * GB, 16, 32), UHD, MESA, ('Ultra', '2560x1440', OFF, 100, 60)),
    ((AMD, 'AMD Radeon RX 7900 XT (RADV NAVI31)', 0, 20 * GB, 16, 32), (3840, 2160, 144), MESA, ('Ultra', '2560x1440', OFF, 100, 144)),
    ((AMD, 'AMD Radeon RX 9060 XT', 0, 16 * GB, 16, 32), FHD, MESA, ('High', '', OFF, 100, 60)),
    ((AMD, 'AMD Radeon RX 6700 XT', 0, 12 * GB, 16, 32), QHD, MESA, ('Ultra', '', OFF, 100, 144)),
    ((AMD, 'AMD Radeon RX 5600 XT', 0, 6 * GB, 12, 16), UHD, MESA, ('High', '1920x1080', OFF, 100, 60)),
    ((INTEL, 'Intel(R) Arc(TM) A770 Graphics', 0, 16 * GB, 16, 32), QHD, MESA, ('High', '1920x1080', OFF, 100, 120)),
    ((NV, 'NVIDIA GeForce RTX 4070 (NVK AD104)', 0, 12 * GB, 16, 32), QHD, MESA, ('Ultra', '', OFF, 100, 144)),
    # Light: about 1600x900, 1280x720 on a GPU in the processor. A small display keeps its own
    (DECK, (1280, 800, 90), MESA, ('Light', '', OFF, 100, 30)),  # (another PC with the Deck's GPU)
    (UHD770, (1366, 768, 60), MESA, ('Light', '', OFF, 100, 30)),
    (UHD770, FHD, MESA, ('Light', '1280x720', OFF, 100, 30)),
    (UHD770, (1920, 1200, 60), MESA, ('Light', '1280x800', OFF, 100, 30)),
    (UHD770, QHD, MESA, ('Light', '1280x720', OFF, 100, 30)),
    (UHD770, UHD, MESA, ('Light', '1280x720', OFF, 100, 30)),
    (GTX750, FHD, NO_FILE, ('Light', '1600x900', OFF, 100, 30)),
    (GTX750, QHD, NO_FILE, ('Light', '1600x900', OFF, 100, 30)),
    (GTX750, UHD, NO_FILE, ('Light', '1600x900', OFF, 100, 30)),
    ((NV, 'NVIDIA GeForce RTX 3060', 0, 12 * GB, 4, 16), FHD, NO_FILE, ('Light', '1600x900', OFF, 100, 30)),
    (RTX4070[:4] + (16, 8), FHD, RUNS, ('Light', '1600x900', OFF, 100, 30)),
    # a Steam Deck, by its model: its own settings, also with the RAM the graphics card leaves it
    (DECK, (1280, 800, 90), MESA, ('Steam Deck', '', OFF, 100, 45), OLED),
    (DECK, (1280, 800, 60), MESA, ('Steam Deck', '', OFF, 100, 40), LCD),
    (DECK[:5] + (11,), (1280, 800, 90), MESA, ('Steam Deck', '', OFF, 100, 45), OLED),
    # ... on a monitor or a TV a smaller Output resolution, not two to eight times the pixels of its own screen
    (DECK, (1920, 1080, 60), MESA, ('Steam Deck', '1280x720', OFF, 100, 45), OLED),
    (DECK, (1920, 1200, 60), MESA, ('Steam Deck', '1280x800', OFF, 100, 45), OLED),
    (DECK, (3840, 2160, 60), MESA, ('Steam Deck', '1280x720', OFF, 100, 45), OLED),
    (DECK, (3840, 2160, 60), MESA, ('Steam Deck', '1280x720', OFF, 100, 40), LCD),
    (DECK, (1440, 900, 60), MESA, ('Steam Deck', '1280x800', OFF, 100, 45), OLED),
    (DECK, (1366, 768, 60), MESA, ('Steam Deck', '', OFF, 100, 45), OLED),  # (hardly more than its own)
    (DECK, (0, 0, 0), MESA, ('Steam Deck', '1280x720', OFF, 100, 45), OLED),  # (not known: taken as 1920x1080)
    # Ultra's limit is the display's own rate, whatever it is
    *[(RTX4070, (2560, 1440, hz), RUNS, ('Ultra', '', DLSS, 100 if hz < 72 else 67, fps))
      for hz, fps in ((59, 60), (60, 60), (75, 75), (143, 144), (144, 144), (164, 165), (165, 165), (170, 170), (239, 240), (240, 240), (360, 360))],
    # High's: the highest of 60, 72, 75, 90, 100 and 120 that the display shows
    *[(RTX3060, (1920, 1080, hz), RUNS, ('High', '', DLSS, 100, fps))
      for hz, fps in ((60, 60), (90, 90), (100, 100), (119, 120), (144, 120), (165, 120))],
    # ... also without an upscaler
    ((AMD, 'AMD Radeon RX 6600', 0, 8 * GB, 12, 16), (1920, 1080, 144), MESA, ('High', '', OFF, 100, 120)),
    # a display that isn't known: as 1080p at 60 Hz
    (RTX4070, (0, 0, 0), RUNS, ('Ultra', '', DLSS, 100, 60)),
]
def old_rate(profile):  # game versions 1.0.0 and 2.0.0
    return 60 if profile in ('High', 'Ultra') else 30


def written(profile, fps):  # (fps60, fps_target) for that limit
    return str(int(old_rate(profile) == 60)), 0 if fps == old_rate(profile) else fps


BUDGET = {'Light': 1600 * 900, 'Medium': 1920 * 1080, 'High': 1920 * 1080, 'Ultra': 2880 * 1620}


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
    env['LARECOMP_STEAM_DECK'] = '0'  # (run on one: the PCs below aren't)
    lines = ''.join('|'.join(map(str, card + display + driver + (tuple(deck) or (0,)))) + ' ' + modes(display) + '\n' for card, display, driver, _, *deck in PCS)
    out = subprocess.run([str(exe), 'pick'], input=lines, env=env, check=True, capture_output=True, text=True).stdout.splitlines()
    assert len(out) == len(PCS), out
    for (card, display, driver, want, *_), line in zip(PCS, out):
        profile, out_size, up, share, fps, aniso, missing, now, fps60, target, *drawn = line.split('|')
        case = (card[1], display, line)
        up, share = int(up), int(share)
        assert (profile, out_size.replace('0x0', ''), up, share, int(fps)) == want, (case, want)
        assert int(aniso) == (profile != 'Light'), case
        assert int(now) == int(fps), case
        if profile != 'Steam Deck':
            assert (fps60, int(target)) == written(profile, int(fps)), case
        # the line about NVIDIA's file: where FSR 3.1 is taken only because the file isn't there
        assert int(missing) == (up == FSR3 and driver == NO_FILE and 'RTX' in card[1]), case
    count = len(PCS)

    # every kind of card on every display, with the sizes it reports and without: Render scale 100% (asserted in the .c), and
    # the 3D world drawn within the budget, at most 15% above it. Only where the display is so wide that 720 lines are too
    # many already is it those
    kinds = [(UHD770, MESA), (GTX750, NO_FILE), (GTX1650, NO_FILE), ((AMD, 'AMD Radeon RX 6600', 0, 8 * GB, 12, 16), MESA),
             (GTX1660, NO_FILE), (RTX3060, RUNS), (RTX3060, REFUSED), (RTX4070, RUNS), (RTX4070, MESA), (DECK, MESA, OLED)]
    for display in [(1280, 800), (1366, 768), (1920, 1080), (1920, 1200), (2560, 1440), (2560, 1600), (3440, 1440), (3840, 2160),
                    (5120, 1440), (5120, 2880)]:
        for hz, reported in [(60, True), (165, True), (60, False)]:
            text = ''.join('|'.join(map(str, card + display + (hz,) + driver + (tuple(deck) or (0,)))) + ' ' + (modes(display) if reported else '') + '\n'
                           for card, driver, *deck in kinds)
            out = subprocess.run([str(exe), 'pick'], input=text, env=env, check=True, capture_output=True, text=True).stdout.splitlines()
            for (card, driver, *_), line in zip(kinds, out, strict=True):
                profile, size, up, share, *_, window_w, window_h, w, h = line.split('|')
                w, h, share = int(w), int(h), int(share)
                budget = 1280 * 720 if card in (UHD770, DECK) else BUDGET[profile]
                assert w * h <= budget * 1.15 or (h == 720 and w / h > 2.3), (card, display, reported, line)
                # (nor much less than the PC can do: a display's own size, or two thirds of the budget)
                assert (size == '0x0' and share == 100) or w * h >= budget * .35, (card, display, reported, line)
                # in the window a new player starts with, all of it: never larger than the window
                assert int(window_h) <= 720, (card, display, reported, line)
                count += 1

    # before 2.0.2: v0.1.34's cards alone get 60 (RTX 30xx xx60+ 8 GB, RX 6600+). Not known yet: as 2.0.2
    out = subprocess.run([str(exe), 'pick'], input=lines, env=dict(env, TEST_GAME='0'), check=True,
                         capture_output=True, text=True).stdout.splitlines()
    assert [x.split('|')[0] for x in out] == [case[3][0] for case in PCS], out
    count += len(out)
    for game in ('-1',):
        out = subprocess.run([str(exe), 'pick'], input=lines, env=dict(env, TEST_GAME=game), check=True,
                             capture_output=True, text=True).stdout.splitlines()
        for (card, _, _, want, *_), line in zip(PCS, out):
            vendor, name, vram = card[0], card[1], card[3]
            model = next((int(w) for w in name.split() if w.isdigit()), 0)
            slow = (vendor == NV and ('GTX ' in name or 'RTX ' in name and (model < 3000 or model % 100 < 60 or vram < 8 * GB))
                    or vendor == AMD and 'RX ' in name and (model < 6000 or model % 1000 < 600 or vram < 8 * GB))
            expect = 'Medium' if slow and want[0] in ('High', 'Ultra') else want[0]
            assert line.split('|')[0] == expect, (game, name, line, expect)
            now, fps60, target = line.split('|')[7:10]
            assert int(now) == old_rate(expect), (name, line)
            if expect != 'Steam Deck':
                assert (fps60, int(target)) == written(expect, int(line.split('|')[4])), (name, line)  # (2.0.2's rate, for later)
        count += len(out)
    for build, is_202 in [('b1f12fd919eae86a', '1'), ('7222e13ecf6adb32', '0'), ('8a1c86c437394b69', '0'),
                          ('0123456789abcdef', '0'), ('0', '0')]:
        out = subprocess.run([str(exe), 'build', build], env=env, check=True, capture_output=True, text=True).stdout
        assert out.strip() == is_202, (build, out)
        count += 1

    # the frame limit on game versions that know 30 and 60 only
    out = subprocess.run([str(exe), 'fps'], env=env, check=True, capture_output=True, text=True).stdout.splitlines()
    assert out == ['30 30 30', '60 30 30', '120 60 60', '170 60 60', '45 30 30'], out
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
        global world
        world = tuple(map(int, re.search(r'^drawn\|(\d+)\|(\d+)$', out, re.M).groups()))  # (the 3D world's size in full screen)
        global filled
        filled = re.search(r'^full (\d \d \d)$', out, re.M)[1]  # (full screen: the window as it is made, then, and at the end)
        w, h, rec, same = map(int, out.split()[-4:])
        return rec, same, values(ini), (w, h) if rec != 1 else int(smaa)

    # a first start (the release's own file): applied and answered. Written for older versions too: fps60 for a game
    # version without fps_target, and a resolution for a version that doesn't know output_resolution
    release = (ROOT / 'tools/za/za-default.ini').read_text(encoding='utf-8')
    rec, same, got, _ = start(release)
    assert rec == 2 and same == 2 and got['video_recommended'] == 'done' and got['fullscreen'] == '1'
    assert [got[k] for k in picture] == ['match', 'match', 'dlss', '67', 'game', '100', 'off', '1', '165', '1'], got
    assert got['render'] == 'native 100 match' and got['resolution_dynamic'] == '0', got
    rec, same, got, _ = start(release, dlss=0, display=(2560, 1440, 144))
    assert [got[k] for k in picture] == ['match', 'match', 'fsr1', '67', 'fsr3', '67', 'off', '1', '144', '1'], got
    rec, same, got, _ = start(release, display=(1920, 1080, 60), LARECOMP_VIDEO_PROFILE='medium')
    assert [got[k] for k in picture] == ['match', 'match', 'fsr1', '67', 'game', '100', 'smaa', '0', '60', '1'], got
    # Light: plain texture filtering, whatever the file had
    rec, same, got, _ = start(release + 'aniso16 = 1\n', display=(1920, 1080, 60), LARECOMP_VIDEO_PROFILE='light')
    assert [got[k] for k in picture] == ['75%', 'match', 'fsr1', '67', 'game', '100', 'smaa', '0', '0', '0'], got
    assert got['render'] == '1600x900 100 75%', got
    # an Output resolution is there at the next start too, and v0.1.34 reads the nearest it knows: 1080 lines are 50% of 4K, as
    # 900 are, and 4K on a 5K display 75%
    for profile, dlss, display, word, render in [('medium', 1, (3840, 2160, 60), '50%', '1920x1080 100 50%'), ('light', 1, (3840, 2160, 60), '50%', '1600x900 100 50%'),
                                                 ('ultra', 1, (5120, 2880, 60), '75%', '3840x2160 100 75%'), ('light', 1, (1280, 800, 60), 'match', 'native 100 match')]:
        for text in (release, None):
            rec, same, got, _ = start(text or ini.read_text(), dlss=dlss, display=display, LARECOMP_VIDEO_PROFILE=profile)
            assert (got['resolution'], got['render']) == (word, render) and same == 2, (profile, display, got['resolution'], got['render'], same)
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
    for profile, want in [('ultra', ('1', '165')), ('high', ('1', '120')), ('medium', ('0', '60')), ('light', ('0', '0')),
                          ('steam deck', ('0', '45'))]:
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

    # another display at a later start, a laptop on a TV: what was taken goes, and that display's own come in its place - Native
    # taken at 1080p would draw four times as much at 4K, with nothing to save it. On the first one again: the first ones
    def pictures(got):
        return {k: got[k] for k in picture + ['render']}
    fhd, laptop, qhd, tv, deck = (1920, 1080, 60), (2560, 1600, 165), (2560, 1440, 144), (3840, 2160, 60), (1280, 800, 60)
    pcs = [dict(LARECOMP_VIDEO_PROFILE='light', dlss=0, TEST_GPU='AMD Radeon RX 550'), dict(LARECOMP_VIDEO_PROFILE='medium', dlss=0),
           dict(dlss=0, TEST_GPU='AMD Radeon RX 6600'), dict(LARECOMP_VIDEO_PROFILE='high'), dict(dlss=0), dict()]
    for pc in pcs:
        for here, there in [(a, b) for a in (fhd, laptop, qhd, tv, deck) for b in (fhd, laptop, qhd, tv, deck) if a != b]:
            fresh = pictures(start(release, display=there, **pc)[2])
            fresh_world = world
            for any_rate in (1, -1):  # (-1: the game's version is only known later in that start)
                first = pictures(start(release, display=here, **pc)[2])
                first_world, had = world, ini.read_text()
                rec, same, got, _ = start(had, any_rate, display=there, **pc)
                assert rec == 2 and same == 2 and world == fresh_world and pictures(got) == dict(fresh, dlss_render=got['dlss_render'], temporal_aa_render=got['temporal_aa_render']), (pc, here, there, got, fresh)
                assert got['video_recommended_for'].startswith('%dx%d ' % there[:2]), got
                rec, same, got, _ = start(ini.read_text(), display=here, **pc)
                assert same == 2 and world == first_world and pictures(got) == dict(first, dlss_render=got['dlss_render'], temporal_aa_render=got['temporal_aa_render']), (pc, here, there, got, first)
                # ... and the same display again writes nothing
                again = ini.read_text()
                start(again, display=here, **pc)
                assert ini.read_text() == again, (pc, here)
    radeon = dict(dlss=0, TEST_GPU='AMD Radeon RX 6600')
    for here, there, first, then in [(fhd, tv, (1920, 1080), (1920, 1080)), (laptop, tv, (1920, 1200), (1920, 1080))]:
        start(release, display=here, **radeon)
        assert world == first, world
        start(ini.read_text(), display=there, **radeon)
        assert world == then, world
    # ... only what the player left alone: their picture, frame limit or filtering stays, on both
    start(release, display=laptop, **radeon)
    had = ini.read_text()
    tv_own = start(release, display=tv, **radeon)[2]
    for change, kept in [(('render = 1920x1200 100 ', 'render = 1920x1200 90 '), ['resolution', 'render']), (('fps_target = 120', 'fps_target = 40'), ['fps_target']),
                         (('aniso16 = 1', 'aniso16 = 0'), ['aniso16'])]:
        assert change[0] in had, (change, had)
        mine = had.replace(*change)
        got = start(mine, display=tv, **radeon)[2]
        want = dict(pictures(tv_own), **{k: got[k] for k in kept})
        assert change[1] in ini.read_text() and dict(pictures(got), output_resolution='') == dict(want, output_resolution=''), (change, got, want)
        start(ini.read_text(), display=laptop, **radeon)
        assert change[1] in ini.read_text(), change
    # ... after a yes too. Nobody else's: "Keep mine", also after the recommendation was in use, and a file without the line
    start(old, display=fhd, TEST_YES='1', **radeon)
    yes_file = ini.read_text()
    assert 'video_recommended_for = 1920x1080 0x0 0 100 60 High\n' in yes_file, yes_file
    start(yes_file, display=tv, **radeon)
    assert world == (1920, 1080), world
    start(yes_file.replace('video_recommended = done', 'video_recommended = none').replace('resolution = match', 'resolution = 2x'), display=fhd, TEST_YES='1', TEST_NO='1', **radeon)
    no_file = ini.read_text()
    assert 'video_recommended_for' not in no_file and 'video_recommended = done' in no_file, no_file
    for text in (no_file, had.replace(next(x for x in had.splitlines(True) if x.startswith('video_recommended_for')), ''),
                 had.replace('video_recommended_for = 2560x1600 1920x1200', 'video_recommended_for = 2560x1600')):
        start(text, display=tv, **radeon)
        assert ini.read_text() == text
    # What the player changed is theirs from then on, also where another display's recommendation has that very value: on all later
    # displays, back and forth, until they take a recommendation again. The rest goes on following the display
    size, up = ['resolution', 'render'], ['upscaler', 'dlss_render', 'temporal_aa', 'temporal_aa_render', 'antialias']
    by = lambda **profile: lambda display: dict(LARECOMP_VIDEO_PROFILE=profile['tv' if display == tv else 'other'])
    ultra, amd, high = (lambda display: dict()), (lambda display: radeon), (lambda display: dict(LARECOMP_VIDEO_PROFILE='high'))
    for pc, here, there, changes, kept in [
            (ultra, laptop, tv, {'fps_target': '0'}, ['fps60', 'fps_target']), (amd, laptop, tv, {'fps_target': '0'}, ['fps60', 'fps_target']),
            (ultra, tv, laptop, {'fps_target': '165'}, ['fps60', 'fps_target']),
            (amd, tv, fhd, {'render': 'native 100 match', 'resolution': 'match'}, size + up),
            (high, laptop, tv, {'dlss_render': '50'}, size + up),
            (by(tv='light', other='medium'), fhd, tv, {'aniso16': '0'}, ['aniso16']), (by(tv='light', other='medium'), tv, fhd, {'aniso16': '1'}, ['aniso16']),
            (by(tv='medium', other='high'), fhd, tv, {'antialias': 'smaa'}, ['antialias']), (by(tv='high', other='medium'), fhd, tv, {'antialias': 'off'}, ['antialias'])]:
        fresh = {d: pictures(start(release, display=d, **pc(d))[2]) for d in (fhd, laptop, qhd, tv, deck)}
        def left(got, d, but=()):  # (without what isn't in use: DLSS's quality without DLSS)
            unused = [k for k, on in [('dlss_render', fresh[d]['upscaler'] == 'dlss'), ('temporal_aa_render', fresh[d]['temporal_aa'] == 'fsr3')] if not on]
            return {k: v for k, v in pictures(got).items() if k not in [*but, *unused] and not (k == 'output_resolution' and 'render' in but)}
        for late in (1, -1):
            for way in ([there, here], [there, here, there, here], [there, qhd, here, deck, there, laptop, tv, fhd, here]):
                start(release, display=here, **pc(here))
                text = ini.read_text()
                for key, value in changes.items():
                    assert fresh[here][key] != value, (here, key)
                    text = re.sub(f'(?m)^{key} = .*$', f'{key} = {value}', text)
                mine = {k: values(ini)[k] for k in kept} | {k: v for k, v in changes.items() if k in kept}
                assert all(fresh[there][k] == v for k, v in changes.items()), (there, changes)
                for d in way:
                    got = start(text, late, display=d, **pc(d))[2]
                    assert {k: got[k] for k in kept} == mine and left(got, d, kept) == left(fresh[d], d, kept), (here, way, d, late, changes, got)
                    text = ini.read_text()
                # (taken again: all of it follows the display again. SMAA switched off stays off where nothing is upscaled: no word
                # about it in what was taken)
                off = ['antialias'] if changes == {'antialias': 'off'} else []
                got = start(text, late, display=here, TEST_SCREEN='u', **pc(here))[2]
                for d in (here, there, qhd, here):
                    got = start(ini.read_text(), late, display=d, **pc(d))[2]
                    assert left(got, d, off) == left(fresh[d], d, off) and (len(got['video_recommended_for'].split()) == 6 or off), (here, way, d, late, changes, got)
    # (a new shape is no new size: F1 > Aspect ratio makes 1440x1080 of the 1920x1080 taken at 4K. It still follows the display)
    in_shape = {d: pictures(start(release.replace('aspect = unlocked', 'aspect = 4:3'), display=d, **radeon)[2]) for d in (tv, fhd)}
    start(release, display=tv, **radeon)
    assert values(ini)['render'].startswith('1920x1080 '), values(ini)
    assert start(ini.read_text(), display=tv, TEST_SCREEN='2', **radeon)[2]['render'].startswith('1440x1080 ')
    for d in (fhd, tv, fhd):
        assert pictures(start(ini.read_text(), display=d, **radeon)[2]) == in_shape[d], (d, values(ini), in_shape[d])
    # (... also on the Steam Deck preset, which the row Graphics preset only goes past)
    for screen, want in [('d2D', '1440x1080 '), ('d21D', '1920x1080 '), ('2dD', '1440x1080 '), ('2d1D', '1920x1080 ')]:
        start(release, display=tv, **radeon)
        assert start(ini.read_text(), display=tv, TEST_SCREEN=screen, **radeon)[2]['render'].startswith(want), (screen, values(ini))
        for d in (fhd, tv):
            got = pictures(start(ini.read_text(), display=d, **radeon)[2])
            assert '2' not in screen or '1' in screen or got == in_shape[d], (screen, d, values(ini))
    # (... but a size of their own stays one)
    start(release, display=tv, **radeon)
    text = ini.read_text().replace('render = 1920x1080 100 50%', 'render = 1280x720 100 25%').replace('resolution = 50%', 'resolution = 25%')
    start(text, display=tv, TEST_SCREEN='2', **radeon)
    for d in (fhd, tv, fhd, tv):
        assert start(ini.read_text(), display=d, **radeon)[2]['render'].startswith('960x720 '), (d, values(ini))

    # ... on game versions before 2.0.2, also when the start learns the version late
    for late in (0, -1):
        start(release, 0, display=fhd, TEST_GPU='NVIDIA GeForce RTX 2060')
        got = start(ini.read_text(), late, display=tv, TEST_GPU='NVIDIA GeForce RTX 2060')[2]
        if late < 0:
            got = start(ini.read_text(), 0, display=tv, TEST_GPU='NVIDIA GeForce RTX 2060')[2]
        fresh = start(release, 0, display=tv, TEST_GPU='NVIDIA GeForce RTX 2060')[2]
        assert pictures(got) == dict(pictures(fresh), dlss_render=got['dlss_render'], temporal_aa_render=got['temporal_aa_render']), (late, got, fresh)

    # F1 > Aspect ratio: Output resolution keeps its lines in the new shape, or Native would be drawn - and F1's row goes by that
    shapes = {'auto': 0, 'original': 1, '4:3': 2, '16:10': 3, '21:9': 4}
    done = 'video_recommended = done\n' + old
    for size, steps in [('1280x720', [('4:3', (960, 720)), ('16:10', (1152, 720)), ('original', (1280, 720)), ('21:9', (1706, 720)), ('auto', (1280, 720))]),
                        ('1600x900', [('4:3', (1200, 900)), ('21:9', (1920, 810)), ('auto', (1600, 900))]),  # (21:9 has 810 lines here: Native)
                        ('native', [('4:3', (1440, 1080)), ('auto', (1920, 1080))])]:
        text = done.replace('resolution = 1.5x', f'render = {size} 100 match\nresolution = match')
        for i, (shape, want) in enumerate(steps):  # (one after the other, as the row goes through them)
            start(text, display=fhd, TEST_ASPECT=''.join(str(shapes[x]) for x, _ in steps[:i + 1]), **radeon)
            assert max(abs(world[0] - want[0]), abs(world[1] - want[1])) <= 1, (size, shape, world, want)
            count += 1
    for steps, want, use in [('', (1600, 900), 2), ('2', (1200, 900), 0), ('21', (1600, 900), 2)]:  # (at 4:3 Light gets 1440x1080)
        same = start(release, display=fhd, TEST_ASPECT=steps, LARECOMP_VIDEO_PROFILE='light', **radeon)[1]
        assert world == want and same == use, (steps, world, same)

    # a Steam Deck's longer distances: not before 2.0.2; at a first start before the game is there as on 2.0.2, and
    # taken back once it turns out older, unless the player changed something meanwhile
    deck = dict(display=(1280, 800, 90), LARECOMP_STEAM_DECK='1')
    far = ('150', '200')
    for any_rate, distances in [(-1, far), (0, ('100', '100')), (1, far)]:
        rec, same, got, _ = start(release, any_rate, **deck)
        assert (got['draw_distance'], got['appear_distance']) == distances, (any_rate, got)
    for any_rate, distances in [(0, ('100', '100')), (1, far)]:
        start(release, -1, **deck)
        *_, got, _ = start(ini.read_text(), any_rate, **deck)
        assert (got['draw_distance'], got['appear_distance']) == distances, (any_rate, got)
        *_, got, _ = start(release, any_rate, TEST_MINE='size', **deck)
        assert (got['draw_distance'], got['appear_distance']) == far and got['resolution'] == '75%', (any_rate, got)

    # A Steam Deck's preset on its own screen and on a TV: in use from the first start on, and Output resolution goes with the
    # display of each start by itself ("auto": no size is saved for it, and nothing for put_back)
    own, screens = (1280, 800, 90), {(1280, 800, 90): (1280, 800), fhd: (1280, 720), tv: (1280, 720), (1920, 1200, 60): (1280, 800)}
    for here in screens:
        for text in (release, '', 'fullscreen = 1\n'):
            for any_rate in (1, -1, 0):
                rec, same, got, _ = start(text, any_rate, **dict(deck, display=here))
                assert rec == 2 and same == 2 and world == screens[here] and got['fullscreen'] == '1', (here, text, any_rate, same, got)
                assert (got['resolution'], got['render'], got['fps60'], got['fps_target']) == ('auto', 'native auto auto', '0', '45'), got
                assert 'video_recommended_for' not in got, got
        start(release, **dict(deck, display=here))
        had = ini.read_text()
        for there in screens:
            for any_rate in (1, -1):
                rec, same, *_ = start(had, any_rate, **dict(deck, display=there))
                assert rec == 2 and same == 2 and world == screens[there] and ini.read_text() == had, (here, there, same, world)
            # ... with a limit, an effect or a size of the player's own: theirs, on every display, and never in use then
            for change, drawn in [(('fps_target = 45', 'fps_target = 40'), screens[there]), (('ambient_occlusion = 2', 'ambient_occlusion = 3'), screens[there]),
                                  (('resolution = auto\nrender = native auto auto', 'resolution = match\nrender = native 100 match'), there[:2])]:
                assert change[0] in had, (change, had)
                rec, same, *_ = start(had.replace(*change), **dict(deck, display=there))
                assert same == (2 if drawn == screens[there] and 'render' in change[0] else 0) and world == drawn and ini.read_text() == had.replace(*change), (here, there, change, same, world)
            # ... from before Fullscreen was one of them: nobody's window goes away, and only the row says so. In Game Mode, where
            # a window has the whole screen too, and in Big Picture they stay in use
            window = had.replace('fullscreen = 1', 'fullscreen = 0')
            for more, use in [(dict(), 1), (dict(TEST_GAME_MODE='1'), 2), (dict(RECOMPLAUNCHER_MODE='bigpicture'), 2)]:
                rec, same, *_ = start(window, **dict(deck, display=there), **more)
                assert rec == 2 and same == use and ini.read_text() == window, (here, there, more, same)
    # ... docked, and back in the hand, one start after the other: the same file, nothing noted, and a limit of the player's
    # stays theirs without a note too
    for change, use in [(('', ''), 2), (('fps_target = 45', 'fps_target = 40'), 0)]:
        start(release, **deck)
        text = ini.read_text().replace(*change)
        for there in (tv, own, fhd, own, tv):
            same = start(ini.read_text() if there != tv else text, **dict(deck, display=there))[1]
            assert same == use and world == screens[there] and ini.read_text() == text and 'video_recommended_for' not in text, (change, there, same, world)
    # (another PC in a window as large as its display: as before, "Not in use")
    start(release, **radeon)
    assert start(ini.read_text().replace('fullscreen = 1', 'fullscreen = 0'), TEST_GAME_MODE='1', **radeon)[1] == 1
    # ... Aspect ratio changed on a TV: that shape's size, and back
    for steps, want in [('', (1280, 720)), ('2', (960, 720)), ('20', (1280, 720)), ('3', (1152, 720))]:
        assert start(release, **dict(deck, display=tv), TEST_ASPECT=steps)[1] == 2 and world == want, (steps, world)
    # ... full screen waits for the first PLAY there too
    waiting = start(release, **deck, TEST_SCREEN='')[2]
    assert filled == '0 0 0' and (waiting['fullscreen'], waiting['fullscreen_from_play']) == ('1', '1'), (filled, waiting)
    # ... a file that says something about what the preset sets is asked, unlike on another PC
    for line in ('shadow_resolution = 4', 'draw_distance = 300', 'present_mode = mailbox', 'water_depth = 0', 'soft_shadows = 1'):
        rec, *_ = start(line + '\n', **deck)
        assert rec == 1 and ini.read_text() == line + '\n', line
        rec, *_ = start(line + '\n', display=(1280, 800, 90))
        assert rec == 2, line
    # ... and a yes sets all of it, "Keep mine" none
    for text in (old, old + 'video_recommended = none\n', 'resolution = auto\n'):
        rec, *_ = start(text, **deck, TEST_YES='1')
        got = values(ini)
        assert rec == 1 and (got['resolution'], got['fps_target'], got['ambient_occlusion'], got['fullscreen']) == ('auto', '45', '2', '1'), got
        assert 'video_recommended_for' not in got and got['video_recommended'] == 'done', got
        assert start(ini.read_text(), **deck)[1] == 2
    # What a Deck took as another PC, by its GPU alone in a version without the preset or with a copied file, stays that until its
    # player says yes: another display gets that way's own, none of the preset's
    asked = dict(dlss=0, TEST_GPU='AMD Radeon RX 550')
    for here, there in [(own, tv), (tv, own), (fhd, tv), (own, fhd)]:
        fresh = pictures(start(release, display=there, **asked)[2])
        for late in (1, -1):
            start(release, late, display=here, **asked)
            had = ini.read_text()
            rec, same, got, _ = start(had, display=there, LARECOMP_STEAM_DECK='1', **asked)
            assert rec == 2 and same == 0 and pictures(got) == fresh, (here, there, late, got, fresh)
            assert got['video_recommended_for'].startswith('%dx%d ' % there[:2]) and got['video_recommended_for'].endswith(' Medium'), got
            for k in ('ambient_occlusion', 'shadow_resolution', 'draw_distance', 'appear_distance', 'present_mode', 'fullscreen'):
                assert f'\n{k} = {got[k]}\n' in had, (k, got)
    # ... on the same display nothing changes, and what the player had changed on that PC stays theirs, with the note of it
    start(release, display=fhd, **asked)
    had = ini.read_text()
    taken = values(ini)
    assert start(had, display=fhd, LARECOMP_STEAM_DECK='1', **asked)[1] == 0 and ini.read_text() == had
    for change, group in [(('fps_target = 60', 'fps_target = 40'), 4), (('aniso16 = 1', 'aniso16 = 0'), 8), (('render = native 100 ', 'render = native 90 '), 1)]:
        assert change[0] in had, (change, had)
        text = had.replace(*change)
        for there in (tv, own, fhd):
            got = start(text, display=there, LARECOMP_STEAM_DECK='1', **asked)[2]
            text = ini.read_text()
            assert change[1] in text and got['video_recommended_for'].endswith(f' Medium {group}'), (change, there, got)
            assert got['ambient_occlusion'] == taken['ambient_occlusion'] and got['resolution'] != 'auto', (change, there, got)
        # (their yes to the preset, F1's row or its window: all of it, and the note is gone)
        for does in 'ud':
            start(text, display=tv, LARECOMP_STEAM_DECK='1', TEST_SCREEN=does, **asked)
            got = values(ini)
            assert 'video_recommended_for' not in got and (got['resolution'], got['fps_target'], got['aniso16']) == ('auto', '45', '1'), (change, does, got)
            assert start(ini.read_text(), **deck)[1] == 2, (change, does)
    # ... or chooses the preset in F1: nothing is left of what was taken before then, on any PC. Gone past, all of it is there
    for more in (dict(LARECOMP_STEAM_DECK='1'), dict()):
        start(release, display=fhd, **asked)
        had = ini.read_text()
        before = dict(x.split(' = ', 1) for x in had.splitlines() if ' = ' in x)
        got = start(had, display=fhd, TEST_SCREEN='dD', **asked, **more)[2]  # (the effects are the next preset's to set)
        assert pictures(got) == pictures(before) and got['video_recommended_for'] == before['video_recommended_for'], (more, got)
        got = start(had, display=fhd, TEST_SCREEN='d', **asked, **more)[2]
        assert 'video_recommended_for' not in got and got['ambient_occlusion'] == '2' and got['resolution'] == ('auto' if more else 'match'), (more, got)
        chosen = ini.read_text()
        same = start(chosen, display=tv, **asked, **more)[1]
        assert ini.read_text() == chosen and world == ((1280, 720) if more else tv[:2]) and same == (2 if more else 0), (more, same, world)
    # (... an NVIDIA card's yes to DLSS, in a file copied to one)
    start(old, dlss=0, TEST_NGX_OFF='1', TEST_FILE='1', TEST_YES='1')
    assert 'video_recommended_dlss = try' in ini.read_text()
    rec, same, got, _ = start(ini.read_text(), dlss=0, LARECOMP_STEAM_DECK='1', TEST_GPU='AMD Radeon RX 550', display=own)
    assert same == 0 and got['upscaler'] != 'dlss' and 'video_recommended_dlss' not in got and got['video_recommended_for'].endswith(' Medium'), got

    # a player who answered: nothing changes, not a byte (a Deck with the preset's earlier 60 keeps it)
    for answered in ['fps60 = 0\nfps_target = 60\nvideo_recommended = done\n', old + 'video_recommended = done\n', 'resolution = 1x\nfps60 = 0\nvideo_recommended = done\n']:
        rec, same, *_ = start(answered)
        assert rec == 2 and not same and ini.read_text() == answered
    # a file that says nothing about the picture (a launcher's, which starts the game with --play): a first start too
    said = ['resolution = 1.5x', 'resolution = auto', 'output_resolution = match', 'render = native 100 match', 'resolution_dynamic = 0',
            'upscaling_dynamic = 0', 'upscaler = fsr1', 'upscaler = auto', 'temporal_aa = game', 'temporal_aa_render = 100',
            'dlss_render = 67', 'antialias = off', 'aniso16 = 1', 'fps60 = 0', 'fps60_lock = 0', 'fps_target = 0']
    for text in ['', 'fullscreen = 0\n', 'volume = 0.5\nfullscreen = 1\ndraw_distance = 150\nshadow_resolution = 2\n']:
        rec, same, got, _ = start(text)
        assert rec == 2 and same and got['video_recommended'] == 'done', (text, got)
        # (in full screen. The line fullscreen = 0 was chosen: the release's own file, and RecompLauncher's default, say 1)
        window = 'fullscreen = 0' in text
        assert got['fullscreen'] == str(int(not window)) and same == (1 if window else 2), (text, got, same)
        assert [got[k] for k in picture] == ['match', 'match', 'dlss', '67', 'game', '100', 'off', '1', '165', '1'], (text, got)
        # ... but with a single line of what it sets, or the question left open, nothing changes without a yes
        for line in said + ['video_recommended = none']:
            rec, same, *_ = start(text + line + '\n')
            assert rec == 1 and ini.read_text() == text + line + '\n', (text, line, rec)
    # RecompLauncher's page, on the release's file its setup has copied: what the player picks as Render scale or Frame rate is
    # an answer. "Use them at the next start" applies them over it
    entries = {e['id']: e for e in json.loads((ROOT / 'recomplauncher.json').read_text(encoding='utf-8'))['settings']}
    def picked(text, id, label):
        keys = next(c['set'] for c in entries[id]['choices'] if c['label'] == label)
        return '\n'.join([x for x in text.splitlines() if x.split(' = ')[0] not in keys] + [f'{k} = {v}' for k, v in keys.items()]) + '\n'
    for id in ('resolution', 'fps60'):
        assert 'video_recommended' not in entries[id]['defaults']
        for choice in entries[id]['choices']:
            text = picked(release, id, choice['label'])
            assert start(text)[0] == 2 and ini.read_text() == text, (id, choice)
            assert start(picked(text, 'video_recommended', 'Use them at the next start'))[2]['render'] == 'native 100 match', (id, choice)
    # ... and its Display mode: a window stays one, with all the rest applied. Asked for later it goes full screen with the rest
    assert entries['fullscreen']['defaults'] == {'fullscreen': values(ROOT / 'tools/za/za-default.ini')['fullscreen']} == {'fullscreen': '1'}
    for label, full in [('Windowed', '0'), ('Fullscreen', '1')]:
        for env_more in (dict(), dict(LARECOMP_VIDEO_PROFILE='light', TEST_GAME='-1')):
            got = start(picked(release, 'fullscreen', label), **env_more)[2]
            assert (got['fullscreen'], got['render'], got['video_recommended']) == (full, pictures(start(release, **env_more)[2])['render'], 'done'), (label, got)
    start(picked(release, 'fullscreen', 'Windowed'))
    assert start(picked(ini.read_text(), 'video_recommended', 'Use them at the next start'))[2]['fullscreen'] == '1'
    # (RecompLauncher in Steam's Big Picture: always full screen, runtime/settings.c settings_env_overrides)
    assert start(picked(release, 'fullscreen', 'Windowed'), RECOMPLAUNCHER_MODE='bigpicture')[2]['fullscreen'] == '1'
    # left with F11 or in F1: it stays off, at the next starts, on another display and with an older game version, and nobody asks
    for pc in (dict(), radeon, slow):
        for first, later in [(1, 1), (-1, 0), (-1, 1)]:
            start(release, first, **pc)
            window = ini.read_text().replace('fullscreen = 1', 'fullscreen = 0')
            for display in ((3840, 2160, 165), (1920, 1080, 60)):
                rec, same, got, _ = start(window, later, **dict(pc, display=display))
                assert rec == 2 and same == 1 and got['fullscreen'] == '0', (pc, first, later, display, same, got)
    # A first start's full screen comes with PLAY (or a start with --play), however often the start screen is closed before:
    # (filled: the window as it is made, once the recommendation is there, and at the end)
    def screen(text, does='', **more):
        got = start(text, TEST_SCREEN=does, **more)[2]
        assert 'fullscreen_from_play' not in got or filled[4] == '0', (text, does, filled, got)
        return filled, 'fullscreen_from_play' in got, got['fullscreen'], ini.read_text()
    for first in (release, '', 'fullscreen = 1\n'):
        for closed in range(4):
            *seen, waiting = screen(first)
            assert seen == ['0 0 0', True, '1'], (first, seen)
            for _ in range(closed):
                *seen, again = screen(waiting)
                assert seen == ['0 0 0', True, '1'] and again == waiting, (first, closed, seen)
            *seen, played = screen(waiting, 'p')
            assert seen == ['0 0 1', False, '1'], (first, closed, seen)
            assert screen(played)[:3] == ('1 1 1', False, '1')
            start(waiting)
            assert filled == '1 1 1' and ini.read_text() == played, (first, closed, filled)  # (--play)
    start('')
    assert filled == '0 1 1' and 'fullscreen_from_play' not in values(ini)
    # ... on another display, with other settings and with a yes in Settings meanwhile too
    assert screen(waiting, display=(1920, 1080, 60))[:3] == screen(waiting, 'u')[:3] == screen(waiting, '2')[:3] == ('0 0 0', True, '1')
    # ... unless the player sets the row Fullscreen, or picks a window on RecompLauncher's page
    for does, seen in [('r', ('0 0 0', False, '0')), ('rp', ('0 0 0', False, '0')), ('rr', ('0 0 1', False, '1'))]:
        *got, text = screen(waiting, does)
        assert tuple(got) == seen and screen(text, 'p')[0] == ('1 1 1' if seen[2] == '1' else '0 0 0'), (does, got)
    page = picked(waiting, 'fullscreen', 'Windowed')
    assert screen(page)[0] == screen(page, 'p')[0] == '0 0 0' and screen(page, '0')[1:3] == (False, '0')
    assert screen(picked(release, 'fullscreen', 'Windowed'), 'p')[:3] == ('0 0 0', False, '0')
    # ... and it isn't for those who had full screen on already, or say yes later: at once, as before
    for text in ('fullscreen = 1\n' + old, 'fullscreen = 1\n' + old + 'video_recommended = done\n'):
        assert screen(text) == ('1 1 1', False, '1', text)
    assert screen('fullscreen = 0\n' + old, 'u')[:3] == ('0 0 1', False, '1')

    # F1's row: In use only in full screen, with the texture filtering, and without SMAA after DLSS. The question before PLAY
    # doesn't ask for those alone
    start(release)
    done = ini.read_text()
    for change, use in [(('', ''), 2), (('fullscreen = 1', 'fullscreen = 0'), 1), (('aniso16 = 1', 'aniso16 = 0'), 1), (('antialias = off', 'antialias = smaa'), 1),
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
    on_tv = start(release, dlss=0, display=(2560, 1440, 60), **file)[2]  # (... and on another display than the yes was for)
    rec, same, got, _ = start(yes(), dlss=0, display=(2560, 1440, 60), **file)
    assert pictures(got) == dict(pictures(on_tv), dlss_render=got['dlss_render'], temporal_aa_render=got['temporal_aa_render']) and same == 2, (got, on_tv)
    mine = yes().replace('dlss_render = 67', 'dlss_render = 50')  # (changed since: left alone)
    got = start(mine, dlss=0, **file)[2]
    assert (got['upscaler'], got['dlss_render']) == ('dlss', '50'), got
    # a card without the file, or one that isn't an RTX: never guessed
    assert start(ask, dlss=0, TEST_NGX_OFF='1', TEST_YES='1')[2]['temporal_aa'] == 'fsr3'
    assert start(ask, dlss=0, TEST_NGX_OFF='1', TEST_YES='1', TEST_GPU='NVIDIA GeForce GTX 1080 Ti', **file)[2]['upscaler'] != 'dlss'
    # compared by what is drawn in full screen, also in a window: nobody is asked for Fullscreen alone. An RX 6600 at 1080p gets
    # Native, and an older file's 1x is that
    base = 'fps60 = 1\nfps60_lock = 1\naniso16 = 1\n'
    for word, full, equal in [('match', 0, 1), ('match', 1, 2), ('1x', 1, 2), ('1x', 0, 1), ('75%', 1, 0), ('75%', 0, 0), ('2x', 0, 0)]:
        rec, same, *_ = start(f'resolution = {word}\nfullscreen = {full}\n' + base, dlss=0, display=(1920, 1080, 60), TEST_GPU='AMD Radeon RX 6600')
        assert rec == 1 and same == equal, (word, full, same)
    # ... at 4K 1920x1080: 50% of it is that. Native draws the same in the small window, and four times that in full screen: asked
    for word, full, equal in [('match', 0, 0), ('match', 1, 0), ('50%', 1, 2), ('50%', 0, 1), ('1x', 1, 2), ('1x', 0, 1),
                              ('50%\nrender = 1920x1080 100 50%', 0, 1), ('50%\nrender = 1920x1080 100 50%', 1, 2),
                              ('50%\nrender = 1920x1080 125 50%', 1, 0), ('75%', 1, 0)]:
        rec, same, *_ = start(f'resolution = {word}\nfullscreen = {full}\n' + base, dlss=0, display=(3840, 2160, 60), TEST_GPU='AMD Radeon RX 6600')
        assert rec == 1 and same == equal, (word, full, same)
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
