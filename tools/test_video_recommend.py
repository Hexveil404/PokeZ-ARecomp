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
FHD, QHD, UHD = (1920, 1080, 60), (2560, 1440, 144), (3840, 2160, 60)
GB = 1024
GTX1650 = (NV, 'NVIDIA GeForce GTX 1650', 0, 4 * GB, 12, 16)
GTX1660 = (NV, 'NVIDIA GeForce GTX 1660 SUPER', 0, 6 * GB, 12, 16)
RTX3060 = (NV, 'NVIDIA GeForce RTX 3060 Ti', 0, 8 * GB, 12, 16)
RTX4070 = (NV, 'NVIDIA GeForce RTX 4070', 0, 12 * GB, 16, 32)
RX6600 = (AMD, 'AMD Radeon RX 6600', 0, 8 * GB, 12, 16)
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


# (vendor, name, integrated, video memory MB, threads, RAM GB), display ->
# (profile, Output resolution ('' : Native), FPS)[, a Steam Deck's model]. Render scale is always 100%, and there is never an upscaler
PCS = [
    # 60 FPS: the slowest cards that held it in the players' logs (README.md), with 6 cores / 12 threads
    (GTX1660, FHD, ('High', '', 60)),
    ((NV, 'NVIDIA GeForce RTX 2060', 0, 6 * GB, 12, 16), FHD, ('High', '', 60)),
    ((NV, 'NVIDIA GeForce RTX 3050', 0, 8 * GB, 12, 16), FHD, ('High', '', 60)),
    ((NV, 'NVIDIA GeForce RTX 3050 6GB Laptop GPU', 0, 6 * GB, 12, 16), FHD, ('High', '', 60)),
    ((NV, 'NVIDIA GeForce RTX 3050 Ti Laptop GPU', 0, 4 * GB, 12, 16), FHD, ('High', '', 60)),
    ((AMD, 'AMD Radeon RX 6600', 0, 8 * GB, 12, 16), FHD, ('High', '', 60)),
    ((AMD, 'AMD Radeon RX 7600', 0, 8 * GB, 12, 16), FHD, ('High', '', 60)),
    # ... and the slower ones: 60 as a ceiling
    ((NV, 'NVIDIA GeForce RTX 3050 Laptop GPU', 0, 4 * GB, 12, 16), FHD, ('Medium', '', 60)),
    ((NV, 'NVIDIA GeForce GTX 1050 Ti', 0, 4 * GB, 12, 16), FHD, ('Medium', '', 60)),
    (GTX1650, FHD, ('Medium', '', 60)),
    ((NV, 'NVIDIA GeForce GTX 1060 6GB', 0, 6 * GB, 12, 16), (1920, 1200, 60), ('Medium', '', 60)),
    ((AMD, 'Radeon RX 580 Series', 0, 8 * GB, 12, 16), FHD, ('Medium', '', 60)),
    ((AMD, 'AMD Radeon RX 6500 XT', 0, 4 * GB, 12, 16), FHD, ('Medium', '', 60)),
    (RTX4070[:4] + (6, 32), FHD, ('Medium', '', 60)),  # (6 threads)
    # the same card on other displays: about as many pixels as 1440p has, in the display's shape
    (RTX3060, (1366, 768, 60), ('High', '', 60)),
    (RTX3060, (1920, 1200, 60), ('High', '', 60)),
    (RTX3060, (2560, 1080, 60), ('High', '', 60)),
    (RTX3060, QHD, ('High', '', 120)),
    (RTX3060, (2560, 1600, 165), ('High', '', 120)),
    (RTX3060, (3440, 1440, 100), ('High', '', 100)),
    (RTX3060, (3840, 1600, 100), ('High', '3440x1440', 100)),
    (RTX3060, (5120, 1440, 120), ('High', '3840x1080', 120)),
    (RTX3060, UHD, ('High', '2560x1440', 60)),
    # ... on the biggest ones too, and with less video memory
    (RTX3060, (7680, 4320, 60), ('High', '2560x1440', 60)),
    (RTX4070, (5120, 2880, 60), ('Ultra', '3840x2160', 60)),
    (GTX1660, UHD, ('High', '1920x1080', 60)),
    (GTX1660, (2560, 1440, 60), ('High', '1920x1080', 60)),
    # High: 1440p at 60 FPS takes two fifths of an RTX 4070, at 120 two thirds
    *[(card, (2560, 1440, hz), ('High', size, min(hz, 120))) for card, slow, fast in [
        ((NV, 'NVIDIA GeForce RTX 3050', 0, 8 * GB, 12, 16), '1920x1080', '1920x1080'),
        ((NV, 'NVIDIA GeForce GTX 1070', 0, 8 * GB, 12, 16), '1920x1080', '1920x1080'),
        ((NV, 'NVIDIA GeForce GTX 1080 Ti', 0, 11 * GB, 12, 16), '', ''),
        ((NV, 'NVIDIA GeForce RTX 2060', 0, 6 * GB, 12, 16), '', '1920x1080'),
        ((NV, 'NVIDIA GeForce RTX 2070 SUPER', 0, 8 * GB, 12, 16), '', ''),
        ((NV, 'NVIDIA GeForce RTX 3060', 0, 12 * GB, 12, 16), '', '1920x1080'),
        ((NV, 'NVIDIA GeForce RTX 4060', 0, 8 * GB, 12, 16), '', ''),
        ((NV, 'NVIDIA GeForce RTX 5060 Ti', 0, 16 * GB, 12, 16), '', ''),
        ((NV, 'NVIDIA GeForce RTX 5050', 0, 8 * GB, 12, 16), '', '1920x1080'),
        ((AMD, 'AMD Radeon RX 7600M XT', 0, 8 * GB, 12, 16), '', '1920x1080'),
        ((AMD, 'AMD Radeon RX 7600S', 0, 8 * GB, 12, 16), '', '1920x1080'),
        ((INTEL, 'Intel(R) Arc(TM) A550M Graphics', 0, 8 * GB, 12, 16), '1920x1080', '1920x1080'),
        ((INTEL, 'Intel(R) Arc(TM) A580 Graphics', 0, 8 * GB, 12, 16), '', '1920x1080'),
        ((INTEL, 'Intel(R) Arc(TM) Pro B50 Graphics', 0, 16 * GB, 12, 16), '1920x1080', '1920x1080'),
        ((AMD, 'AMD Radeon RX 5700 XT', 0, 8 * GB, 12, 16), '', '1920x1080'),
        ((AMD, 'AMD Radeon RX 6600', 0, 8 * GB, 12, 16), '', '1920x1080'),
        ((AMD, 'AMD Radeon RX 6650 XT', 0, 8 * GB, 12, 16), '', ''),
        ((AMD, 'AMD Radeon RX 7600', 0, 8 * GB, 12, 16), '', ''),
        ((INTEL, 'Intel(R) Arc(TM) B580 Graphics', 0, 12 * GB, 12, 16), '', '1920x1080')]
      for hz, size in ((60, slow), (75, slow), (144, fast))],
    # Medium: the same
    (GTX1650, QHD, ('Medium', '1920x1080', 60)),
    (GTX1650, UHD, ('Medium', '1920x1080', 60)),
    ((NV, 'NVIDIA GeForce RTX 3050 Laptop GPU', 0, 4 * GB, 12, 16), QHD, ('Medium', '1920x1080', 60)),
    # Ultra: up to about 1620p, 2160p up to 75 FPS; the display's own rate, above 60 only with 12 threads
    (RTX4070, FHD, ('Ultra', '', 60)),
    (RTX4070, (1920, 1080, 144), ('Ultra', '', 144)),
    (RTX4070, (2560, 1440, 60), ('Ultra', '', 60)),
    (RTX4070, QHD, ('Ultra', '', 144)),
    (RTX4070, (2560, 1440, 72), ('Ultra', '', 72)),
    (RTX4070, (2560, 1440, 70), ('Ultra', '', 70)),
    (RTX4070[:4] + (8, 32), (2560, 1440, 144), ('Ultra', '', 60)),
    (RTX4070, (3440, 1440, 100), ('Ultra', '', 100)),
    (RTX4070, (3840, 2160, 165), ('Ultra', '2560x1440', 165)),
    (RTX4070, (3840, 2160, 75), ('Ultra', '', 75)),
    (RTX4070, (3840, 2160, 120), ('Ultra', '2560x1440', 120)),
    (RTX4070, (3840, 2160, 50), ('Ultra', '', 60)),
    (RTX4070[:4] + (8, 32), (3840, 2160, 165), ('Ultra', '', 60)),
    # (a slower CPU or less RAM: a lower limit, the card's size)
    (RTX4070[:4] + (16, 14), (3840, 2160, 165), ('High', '2560x1440', 120)),
    (RTX4070[:4] + (6, 32), UHD, ('Medium', '', 60)),
    (RTX3060[:4] + (4, 16), QHD, ('Light', '', 30)),
    ((NV, 'NVIDIA GeForce RTX 3080', 0, 10 * GB, 16, 32), UHD, ('Ultra', '', 60)),
    # ... the fastest cards: 2160p at any rate
    *[((vendor, name, 0, 16 * GB, 16, 32), (3840, 2160, 144), ('Ultra', size, 144)) for vendor, name, size in [
        (NV, 'NVIDIA GeForce RTX 3090', '2560x1440'), (NV, 'NVIDIA GeForce RTX 4080 SUPER', ''), (NV, 'NVIDIA GeForce RTX 4090', ''),
        (NV, 'NVIDIA GeForce RTX 4090 Laptop GPU', '2560x1440'), (NV, 'NVIDIA GeForce RTX 4070 Ti SUPER', '2560x1440'),
        (NV, 'NVIDIA GeForce RTX 5070', '2560x1440'), (NV, 'NVIDIA GeForce RTX 5070 Ti', ''), (AMD, 'AMD Radeon RX 6950 XT', '2560x1440'),
        (AMD, 'AMD Radeon RX 7800 XT', '2560x1440'), (AMD, 'AMD Radeon RX 9070 XT', ''),
        (AMD, 'AMD Radeon RX 7900 GRE', '2560x1440'), (AMD, 'AMD Radeon RX 9070 GRE', '2560x1440'), (AMD, 'AMD Radeon RX 7900M', '2560x1440')]],
    # ... and the slower ones of laptops not at 60 either
    *[((vendor, name, 0, 16 * GB, 16, 32), UHD, ('Ultra', size, 60)) for vendor, name, size in [
        (NV, 'NVIDIA GeForce RTX 3080 Laptop GPU', '2560x1440'), (NV, 'NVIDIA GeForce RTX 4080 Laptop GPU', ''),
        (NV, 'NVIDIA GeForce RTX 4070 Ti SUPER', ''), (NV, 'NVIDIA GeForce RTX 5070 Laptop GPU', '2560x1440'), (NV, 'NVIDIA GeForce RTX 5070 Ti Laptop GPU', ''),
        (AMD, 'AMD Radeon RX 6700M', '2560x1440'), (AMD, 'AMD Radeon RX 6700 XT', ''), (AMD, 'AMD Radeon RX 7900M', '')]],
    # AMD, also on Linux; Intel; NVIDIA's cards with NVK
    ((AMD, 'AMD Radeon RX 9070 XT', 0, 16 * GB, 16, 32), UHD, ('Ultra', '', 60)),
    ((AMD, 'AMD Radeon RX 7900 XT (RADV NAVI31)', 0, 20 * GB, 16, 32), (3840, 2160, 144), ('Ultra', '', 144)),
    ((AMD, 'AMD Radeon RX 9060 XT', 0, 16 * GB, 16, 32), FHD, ('High', '', 60)),
    ((AMD, 'AMD Radeon RX 6700 XT', 0, 12 * GB, 16, 32), QHD, ('Ultra', '', 144)),
    ((AMD, 'AMD Radeon RX 5600 XT', 0, 6 * GB, 12, 16), UHD, ('High', '2560x1440', 60)),
    ((INTEL, 'Intel(R) Arc(TM) A770 Graphics', 0, 16 * GB, 16, 32), QHD, ('High', '1920x1080', 120)),
    ((NV, 'NVIDIA GeForce RTX 4070 (NVK AD104)', 0, 12 * GB, 16, 32), QHD, ('Ultra', '', 144)),
    # Light: about 1600x900, 1280x720 on a GPU in the processor. A small display keeps its own
    (DECK, (1280, 800, 90), ('Light', '', 30)),  # (another PC with the Deck's GPU)
    (UHD770, (1366, 768, 60), ('Light', '', 30)),
    (UHD770, FHD, ('Light', '1280x720', 30)),
    (UHD770, (1920, 1200, 60), ('Light', '1280x800', 30)),
    (UHD770, QHD, ('Light', '1280x720', 30)),
    (UHD770, UHD, ('Light', '1280x720', 30)),
    (GTX750, FHD, ('Light', '1600x900', 30)),
    (GTX750, QHD, ('Light', '1600x900', 30)),
    (GTX750, UHD, ('Light', '1600x900', 30)),
    ((NV, 'NVIDIA GeForce RTX 3060', 0, 12 * GB, 4, 16), FHD, ('Light', '', 30)),
    (RTX4070[:4] + (16, 8), FHD, ('Light', '', 30)),
    # a Steam Deck, by its model: its own settings, also with the RAM the graphics card leaves it
    (DECK, (1280, 800, 90), ('Steam Deck', '', 45), OLED),
    (DECK, (1280, 800, 60), ('Steam Deck', '', 40), LCD),
    (DECK[:5] + (11,), (1280, 800, 90), ('Steam Deck', '', 45), OLED),
    # ... on a monitor or a TV a smaller Output resolution, not two to eight times the pixels of its own screen
    (DECK, (1920, 1080, 60), ('Steam Deck', '1280x720', 45), OLED),
    (DECK, (1920, 1200, 60), ('Steam Deck', '1280x800', 45), OLED),
    (DECK, (3840, 2160, 60), ('Steam Deck', '1280x720', 45), OLED),
    (DECK, (3840, 2160, 60), ('Steam Deck', '1280x720', 40), LCD),
    (DECK, (1440, 900, 60), ('Steam Deck', '1280x800', 45), OLED),
    (DECK, (1366, 768, 60), ('Steam Deck', '', 45), OLED),  # (hardly more than its own)
    (DECK, (0, 0, 0), ('Steam Deck', '1280x720', 45), OLED),  # (not known: taken as 1920x1080)
    # Ultra's limit is the display's own rate, whatever it is
    *[(RTX4070, (2560, 1440, hz), ('Ultra', '', fps))
      for hz, fps in ((59, 60), (60, 60), (75, 75), (143, 144), (144, 144), (164, 165), (165, 165), (170, 170), (239, 240), (240, 240), (360, 360))],
    # High's: the highest of 60, 72, 75, 90, 100 and 120 that the display shows
    *[(RTX3060, (1920, 1080, hz), ('High', '', fps))
      for hz, fps in ((60, 60), (90, 90), (100, 100), (119, 120), (144, 120), (165, 120))],
    ((AMD, 'AMD Radeon RX 6600', 0, 8 * GB, 12, 16), (1920, 1080, 144), ('High', '', 120)),
    # a display that isn't known: as 1080p at 60 Hz
    (RTX4070, (0, 0, 0), ('Ultra', '', 60)),
]
def old_rate(profile):  # game versions 1.0.0 and 2.0.0
    return 60 if profile in ('High', 'Ultra') else 30


def written(profile, fps):  # (fps60, fps_target) for that limit
    return str(int(old_rate(profile) == 60)), 0 if fps == old_rate(profile) else fps


# (pixels up to 75 FPS, above)
BUDGET = {UHD770: (1280 * 720,) * 2, GTX750: (1600 * 900,) * 2, GTX1650: (1920 * 1080,) * 2, GTX1660: (1920 * 1080,) * 2,
          RX6600: (3010 * 1440, 1920 * 1080), RTX3060: (3010 * 1440,) * 2, RTX4070: (3840 * 2160, 2880 * 1620), DECK: (1280 * 720,) * 2}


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
    lines = ''.join('|'.join(map(str, card + display + (tuple(deck) or (0,)))) + ' ' + modes(display) + '\n' for card, display, _, *deck in PCS)
    out = subprocess.run([str(exe), 'pick'], input=lines, env=env, check=True, capture_output=True, text=True).stdout.splitlines()
    assert len(out) == len(PCS), out
    for (card, display, want, *_), line in zip(PCS, out):
        profile, out_size, fps, aniso, now, fps60, target, *drawn = line.split('|')
        case = (card[1], display, line)
        assert (profile, out_size.replace('0x0', ''), int(fps)) == want, (case, want)
        assert int(aniso) == (profile != 'Light'), case
        assert int(now) == int(fps), case
        if profile != 'Steam Deck':
            assert (fps60, int(target)) == written(profile, int(fps)), case
    count = len(PCS)

    # every kind of card on every display, with the sizes it reports and without: Render scale 100% (asserted in the .c), and
    # the 3D world drawn within the budget, at most 15% above it. Only where the display is so wide that 720 lines are too
    # many already is it those
    for display in [(1280, 800), (1366, 768), (1920, 1080), (1920, 1200), (2560, 1440), (2560, 1600), (3440, 1440), (3840, 2160),
                    (5120, 1440), (5120, 2880)]:
        for hz, reported in [(60, True), (165, True), (60, False)]:
            text = ''.join('|'.join(map(str, card + display + (hz, OLED if card == DECK else 0))) + ' ' + (modes(display) if reported else '') + '\n' for card in BUDGET)
            out = subprocess.run([str(exe), 'pick'], input=text, env=env, check=True, capture_output=True, text=True).stdout.splitlines()
            for card, line in zip(BUDGET, out, strict=True):
                profile, size, *_, window_w, window_h, w, h = line.split('|')
                w, h = int(w), int(h)
                budget = BUDGET[card][hz > 75]
                assert w * h <= budget * 1.15 or (h == 720 and w / h > 2.3), (card, display, reported, line)
                # (nor much less than the PC can do: a display's own size, or two thirds of the budget)
                assert size == '0x0' or w * h >= budget * .35, (card, display, reported, line)
                # in the window a new player starts with, all of it: never larger than the window
                assert int(window_h) <= 720, (card, display, reported, line)
                count += 1

    # before 2.0.2: v0.1.34's cards alone get 60 (RTX 30xx xx60+ 8 GB, RX 6600+). Not known yet: as 2.0.2
    out = subprocess.run([str(exe), 'pick'], input=lines, env=dict(env, TEST_GAME='0'), check=True,
                         capture_output=True, text=True).stdout.splitlines()
    assert [x.split('|')[0] for x in out] == [case[2][0] for case in PCS], out
    count += len(out)
    for game in ('-1',):
        out = subprocess.run([str(exe), 'pick'], input=lines, env=dict(env, TEST_GAME=game), check=True,
                             capture_output=True, text=True).stdout.splitlines()
        for (card, _, want, *_), line in zip(PCS, out):
            vendor, name, vram = card[0], card[1], card[3]
            model = next((int(w.rstrip('MS')) for w in name.split() if w.rstrip('MS').isdigit()), 0)
            slow = (vendor == NV and ('GTX ' in name or 'RTX ' in name and (model < 3000 or model % 100 < 60 or vram < 8 * GB))
                    or vendor == AMD and 'RX ' in name and (model < 6000 or model % 1000 < 600 or vram < 8 * GB))
            expect = 'Medium' if slow and want[0] in ('High', 'Ultra') else want[0]
            assert line.split('|')[0] == expect, (game, name, line, expect)
            now, fps60, target = line.split('|')[4:7]
            assert int(now) == old_rate(expect), (name, line)
            if expect != 'Steam Deck':
                assert (fps60, int(target)) == written(expect, int(line.split('|')[2])), (name, line)  # (2.0.2's rate, for later)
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

    def start(text, any_rate=1, display=(3840, 2160, 165), **more):
        global count
        count += 1
        ini.write_text(text)
        r = subprocess.run([str(exe), 'start', str(any_rate), *map(str, display)],
                           env=dict(env, LARECOMP_SETTINGS=str(ini), **more), check=True, capture_output=True, text=True)
        out = r.stdout.partition('applied')[0]
        global world
        world = tuple(map(int, re.search(r'^drawn\|(\d+)\|(\d+)$', out, re.M).groups()))  # (the 3D world's size in full screen)
        global filled
        filled = re.search(r'^full (\d \d \d)$', out, re.M)[1]  # (full screen: the window as it is made, then, and at the end)
        w, h, rec, same = map(int, out.split()[-4:])
        return rec, same, values(ini), (w, h)

    # a first start (the release's own file): applied and answered. Written for older versions too: fps60 for a game
    # version without fps_target, and a resolution for a version that doesn't know output_resolution
    release = (ROOT / 'tools/za/za-default.ini').read_text(encoding='utf-8')
    rec, same, got, _ = start(release)
    assert rec == 2 and same == 2 and got['video_recommended'] == 'done' and got['fullscreen'] == '1'
    assert [got[k] for k in picture] == ['75%', '1.5x', 'fsr1', '67', 'game', '100', 'smaa', '1', '165', '1'], got
    assert got['render'] == '2560x1440 100 75%' and got['resolution_dynamic'] == '0' and got['frame_generation'] == '0', got
    rec, same, got, _ = start(release, display=(2560, 1440, 144))
    assert [got[k] for k in picture] == ['match', 'match', 'fsr1', '67', 'game', '100', 'smaa', '1', '144', '1'], got
    rec, same, got, _ = start(release, display=(1920, 1080, 60), LARECOMP_VIDEO_PROFILE='medium')
    assert [got[k] for k in picture] == ['match', 'match', 'fsr1', '67', 'game', '100', 'smaa', '0', '60', '1'], got
    # Light: plain texture filtering, whatever the file had
    rec, same, got, _ = start(release + 'aniso16 = 1\n', display=(1920, 1080, 60), LARECOMP_VIDEO_PROFILE='light')
    assert [got[k] for k in picture] == ['75%', 'match', 'fsr1', '67', 'game', '100', 'smaa', '0', '0', '0'], got
    assert got['render'] == '1600x900 100 75%', got
    # an Output resolution is there at the next start too, and v0.1.34 reads the nearest it knows: 1080 lines are 50% of 4K, as
    # 900 are, and 2160 are 75% of a 5K display's
    for profile, display, word, render in [('medium', (3840, 2160, 60), '50%', '1920x1080 100 50%'), ('light', (3840, 2160, 60), '50%', '1600x900 100 50%'),
                                           ('ultra', (5120, 2880, 60), '75%', '3840x2160 100 75%'), ('light', (1280, 800, 60), 'match', 'native 100 match')]:
        for text in (release, None):
            rec, same, got, _ = start(text or ini.read_text(), display=display, LARECOMP_VIDEO_PROFILE=profile)
            assert (got['resolution'], got['render']) == (word, render) and same == 2, (profile, display, got['resolution'], got['render'], same)
    # what is recommended is for Aspect ratio Auto, whatever is in use: all of the display, on an upright one a 16:9 picture
    for aspect, display, box in [(a, d, b) for d, b in (((3440, 1440, 60), (3440, 1440)), ((3840, 2160, 60), (3840, 2160)), ((1440, 2560, 60), (1440, 810)))
                                 for a in ('auto', 'original', '4:3', '16:10', '21:9')]:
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
            for mine, own in [('size', {'resolution': '75%' if card is slow else '50%'}),  # (75% of 1440 lines: 50% of 4K)
                              ('filter', {'aniso16': '0'}),
                              ('limit', {'fps60': '1', 'fps_target': '40'})]:
                got = start(release, any_rate, TEST_MINE=mine, **card)[2]
                want = {k: fresh[k] for k in picture}
                if mine == 'size':
                    want['output_resolution'] = got['output_resolution']
                want.update(own)
                assert {k: got[k] for k in picture} == want, (card, any_rate, mine, {k: got[k] for k in picture}, want)
                assert 'video_recommended_wait' not in got, (card, any_rate, mine)

    # another display at a later start, a laptop on a TV: what was taken goes, and that display's own come in its place - Native
    # taken at 1080p would draw four times as much at 4K, with nothing to save it. On the first one again: the first ones
    def pictures(got):
        return {k: got[k] for k in picture + ['render']}
    fhd, laptop, qhd, tv, deck = (1920, 1080, 60), (2560, 1600, 165), (2560, 1440, 144), (3840, 2160, 60), (1280, 800, 60)
    pcs = [dict(LARECOMP_VIDEO_PROFILE='light', TEST_GPU='AMD Radeon RX 550'), dict(LARECOMP_VIDEO_PROFILE='medium'),
           dict(TEST_GPU='NVIDIA GeForce GTX 1660 SUPER'), dict(LARECOMP_VIDEO_PROFILE='high'), dict()]
    for pc in pcs:
        for here, there in [(a, b) for a in (fhd, laptop, qhd, tv, deck) for b in (fhd, laptop, qhd, tv, deck) if a != b]:
            fresh = pictures(start(release, display=there, **pc)[2])
            fresh_world = world
            for any_rate in (1, -1):  # (-1: the game's version is only known later in that start)
                first = pictures(start(release, display=here, **pc)[2])
                first_world, had = world, ini.read_text()
                rec, same, got, _ = start(had, any_rate, display=there, **pc)
                assert rec == 2 and same == 2 and world == fresh_world and pictures(got) == fresh, (pc, here, there, got, fresh)
                assert got['video_recommended_for'].startswith('%dx%d ' % there[:2]), got
                rec, same, got, _ = start(ini.read_text(), display=here, **pc)
                assert same == 2 and world == first_world and pictures(got) == first, (pc, here, there, got, first)
                # ... and the same display again writes nothing
                again = ini.read_text()
                start(again, display=here, **pc)
                assert ini.read_text() == again, (pc, here)
    gtx = dict(TEST_GPU='NVIDIA GeForce GTX 1660 SUPER')
    for here, there, first, then in [(fhd, tv, (1920, 1080), (1920, 1080)), (laptop, tv, (1920, 1200), (1920, 1080))]:
        start(release, display=here, **gtx)
        assert world == first, world
        start(ini.read_text(), display=there, **gtx)
        assert world == then, world
    # ... only what the player left alone: their picture, frame limit or filtering stays, on both
    start(release, display=laptop, **gtx)
    had = ini.read_text()
    tv_own = start(release, display=tv, **gtx)[2]
    for change, kept in [(('render = 1920x1200 100 ', 'render = 1920x1200 90 '), ['resolution', 'render']), (('fps_target = 120', 'fps_target = 40'), ['fps_target']),
                         (('aniso16 = 1', 'aniso16 = 0'), ['aniso16'])]:
        assert change[0] in had, (change, had)
        mine = had.replace(*change)
        got = start(mine, display=tv, **gtx)[2]
        want = dict(pictures(tv_own), **{k: got[k] for k in kept})
        assert change[1] in ini.read_text() and dict(pictures(got), output_resolution='') == dict(want, output_resolution=''), (change, got, want)
        start(ini.read_text(), display=laptop, **gtx)
        assert change[1] in ini.read_text(), change
    # ... after a yes too. Nobody else's: "Keep mine", also after the recommendation was in use, and a file without the line
    start(old, display=fhd, TEST_YES='1', **gtx)
    yes_file = ini.read_text()
    assert 'video_recommended_for = 1920x1080 0x0 60 High\n' in yes_file, yes_file
    start(yes_file, display=tv, **gtx)
    assert world == (1920, 1080), world
    start(yes_file.replace('video_recommended = done', 'video_recommended = none').replace('resolution = match', 'resolution = 2x'), display=fhd, TEST_YES='1', TEST_NO='1', **gtx)
    no_file = ini.read_text()
    assert 'video_recommended_for' not in no_file and 'video_recommended = done' in no_file, no_file
    for text in (no_file, had.replace(next(x for x in had.splitlines(True) if x.startswith('video_recommended_for')), ''),
                 had.replace('video_recommended_for = 2560x1600 1920x1200', 'video_recommended_for = 2560x1600')):
        start(text, display=tv, **gtx)
        assert ini.read_text() == text
    # What the player changed is theirs from then on, also where another display's recommendation has that very value: on all later
    # displays, back and forth, until they take a recommendation again. The rest goes on following the display
    size = ['resolution', 'render']
    by = lambda **profile: lambda display: dict(LARECOMP_VIDEO_PROFILE=profile['tv' if display == tv else 'other'])
    ultra, amd, high = (lambda display: dict()), (lambda display: gtx), (lambda display: dict(LARECOMP_VIDEO_PROFILE='high'))
    for pc, here, there, changes, kept in [
            (ultra, laptop, tv, {'fps_target': '0'}, ['fps60', 'fps_target']), (amd, laptop, tv, {'fps_target': '0'}, ['fps60', 'fps_target']),
            (ultra, tv, laptop, {'fps_target': '165'}, ['fps60', 'fps_target']),
            (amd, tv, fhd, {'render': 'native 100 match', 'resolution': 'match'}, size),
            (by(tv='light', other='medium'), fhd, tv, {'aniso16': '0'}, ['aniso16']), (by(tv='light', other='medium'), tv, fhd, {'aniso16': '1'}, ['aniso16'])]:
        fresh = {d: pictures(start(release, display=d, **pc(d))[2]) for d in (fhd, laptop, qhd, tv, deck)}
        def left(got, but=()):
            return {k: v for k, v in pictures(got).items() if k not in but and not (k == 'output_resolution' and 'render' in but)}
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
                    assert {k: got[k] for k in kept} == mine and left(got, kept) == left(fresh[d], kept), (here, way, d, late, changes, got)
                    text = ini.read_text()
                # (taken again: all of it follows the display again)
                got = start(text, late, display=here, TEST_SCREEN='u', **pc(here))[2]
                for d in (here, there, qhd, here):
                    got = start(ini.read_text(), late, display=d, **pc(d))[2]
                    assert pictures(got) == fresh[d] and len(got['video_recommended_for'].split()) == 4, (here, way, d, late, changes, got)
    # ... an upscaler too: the picture is theirs from then on, resolution and all. What follows the display is the rest
    for on in ({'upscaler': 'dlss', 'dlss_render': '50'}, {'temporal_aa': 'fsr3', 'temporal_aa_render': '100'}):
        start(release, display=laptop)
        text = ini.read_text()
        for key, value in on.items():
            text = re.sub(f'(?m)^{key} = .*$', f'{key} = {value}', text)
        first = {k: v for k, v in pictures(values(ini)).items() if k not in on} | on
        for d, limit in ((tv, '0'), (laptop, '165'), (qhd, '144'), (laptop, '165')):
            for late in (1, -1):
                got = start(text, late, display=d)[2]
                assert pictures(got) == dict(first, fps_target=limit), (on, d, late, got, first)
                text = ini.read_text()
        # (recommended settings taken with it on: it stays, and so does the size)
        got = start(text, display=tv, TEST_SCREEN='u')[2]
        assert pictures(got) == dict(first, fps_target='0'), (on, got, first)
        # (switched off again and taken: the display's)
        fresh = pictures(start(release, display=tv)[2])
        for key in on:
            text = re.sub(f'(?m)^{key} = .*$', f'{key} = {fresh[key]}', text)
        assert pictures(start(text, display=tv, TEST_SCREEN='u')[2]) == fresh, on
    # (a new shape is no new size: F1 > Aspect ratio makes 1440x1080 of the 1920x1080 taken at 4K. It still follows the display)
    in_shape = {d: pictures(start(release.replace('aspect = unlocked', 'aspect = 4:3'), display=d, **gtx)[2]) for d in (tv, fhd)}
    start(release, display=tv, **gtx)
    assert values(ini)['render'].startswith('1920x1080 '), values(ini)
    assert start(ini.read_text(), display=tv, TEST_SCREEN='2', **gtx)[2]['render'].startswith('1440x1080 ')
    for d in (fhd, tv, fhd):
        assert pictures(start(ini.read_text(), display=d, **gtx)[2]) == in_shape[d], (d, values(ini), in_shape[d])
    # (... also on the Steam Deck preset, which the row Graphics preset only goes past)
    for screen, want in [('d2D', '1440x1080 '), ('d21D', '1920x1080 '), ('2dD', '1440x1080 '), ('2d1D', '1920x1080 ')]:
        start(release, display=tv, **gtx)
        assert start(ini.read_text(), display=tv, TEST_SCREEN=screen, **gtx)[2]['render'].startswith(want), (screen, values(ini))
        for d in (fhd, tv):
            got = pictures(start(ini.read_text(), display=d, **gtx)[2])
            assert '2' not in screen or '1' in screen or got == in_shape[d], (screen, d, values(ini))
    # (... but a size of their own stays one)
    start(release, display=tv, **gtx)
    text = ini.read_text().replace('render = 1920x1080 100 50%', 'render = 1280x720 100 25%').replace('resolution = 50%', 'resolution = 25%')
    start(text, display=tv, TEST_SCREEN='2', **gtx)
    for d in (fhd, tv, fhd, tv):
        assert start(ini.read_text(), display=d, **gtx)[2]['render'].startswith('960x720 '), (d, values(ini))

    # ... on game versions before 2.0.2, also when the start learns the version late
    for late in (0, -1):
        start(release, 0, display=fhd, TEST_GPU='NVIDIA GeForce RTX 2060')
        got = start(ini.read_text(), late, display=tv, TEST_GPU='NVIDIA GeForce RTX 2060')[2]
        if late < 0:
            got = start(ini.read_text(), 0, display=tv, TEST_GPU='NVIDIA GeForce RTX 2060')[2]
        fresh = start(release, 0, display=tv, TEST_GPU='NVIDIA GeForce RTX 2060')[2]
        assert pictures(got) == pictures(fresh), (late, got, fresh)

    # F1 > Aspect ratio: Output resolution keeps its lines in the new shape, or Native would be drawn - and F1's row goes by that
    shapes = {'auto': 0, 'original': 1, '4:3': 2, '16:10': 3, '21:9': 4}
    done = 'video_recommended = done\n' + old
    for size, steps in [('1280x720', [('4:3', (960, 720)), ('16:10', (1152, 720)), ('original', (1280, 720)), ('21:9', (1706, 720)), ('auto', (1280, 720))]),
                        ('1600x900', [('4:3', (1200, 900)), ('21:9', (1920, 810)), ('auto', (1600, 900))]),  # (21:9 has 810 lines here: Native)
                        ('native', [('4:3', (1440, 1080)), ('auto', (1920, 1080))])]:
        text = done.replace('resolution = 1.5x', f'render = {size} 100 match\nresolution = match')
        for i, (shape, want) in enumerate(steps):  # (one after the other, as the row goes through them)
            start(text, display=fhd, TEST_ASPECT=''.join(str(shapes[x]) for x, _ in steps[:i + 1]), **gtx)
            assert max(abs(world[0] - want[0]), abs(world[1] - want[1])) <= 1, (size, shape, world, want)
            count += 1
    # ... and while the recommended size is in use, each shape gets its own. The recommended Aspect ratio is Auto: "In use" goes,
    # but nobody is asked for that alone
    for steps, want, use in [('', (1600, 900), 2), ('2', (1440, 1080), 1), ('21', (1600, 900), 1), ('20', (1600, 900), 2)]:
        same = start(release, display=fhd, TEST_ASPECT=steps, LARECOMP_VIDEO_PROFILE='light', **gtx)[1]
        assert world == want and same == use, (steps, world, same)

    # Recommended settings > Use: Aspect ratio Auto with the size in that shape. An Aspect ratio of a first start's file stays
    for aspect in ('4:3', '21:9', 'original'):
        for display, render in ((tv, '1920x1080 100 50%'), (fhd, 'native 100 match')):
            got = start(done + f'aspect = {aspect}\n', display=display, TEST_SCREEN='u', **gtx)[2]
            assert (got['aspect'], got['render']) == ('auto', render), (aspect, display, got)
            assert start(release.replace('aspect = unlocked', f'aspect = {aspect}'), display=display, **gtx)[2]['aspect'] == aspect
    # ... with a size of that shape within the budget, also where Auto's has lines that the shape doesn't (16:10 displays)
    for display, sizes in (((2560, 1600, 60), {'auto': '1920x1200', 'original': '1920x1080', '4:3': '1440x1080', '21:9': '2134x900'}),
                           ((3840, 2400, 60), {'auto': '1920x1200', 'original': '1920x1080', '4:3': '1440x1080', '21:9': '2134x900'}),
                           ((5120, 1440, 60), {'auto': '2560x720', 'original': '1920x1080', '4:3': '1440x1080', '21:9': '2134x900'})):
        for aspect, size in sizes.items():
            text = release.replace('aspect = unlocked', f'aspect = {aspect}')
            got = start(text, display=display, **gtx)[2]
            had, at = ini.read_text(), world
            w, h = map(int, size.split('x'))
            assert got['render'].split()[0] == size and abs(at[0] - w) <= 1 and at[1] == h, (display, aspect, size, got['render'], at)
            assert start(had, display=display, **gtx)[1] == (2 if aspect == 'auto' else 1), (display, aspect)
            # (over a display change and back, and over Aspect ratio, F1: never Native by accident)
            start(had, display=fhd, **gtx)
            assert start(ini.read_text(), display=display, **gtx)[2]['render'] == got['render'], (display, aspect)
            for other in range(5):
                start(had, display=display, TEST_SCREEN=str(other), **gtx)
                assert world[0] * world[1] <= 1920 * 1080 * 1.15, (display, aspect, other, world)
    # the display's rate changed since: the size in use isn't the recommended one any more. A change of shape leaves it, and the limit
    ultra = dict(TEST_GPU='NVIDIA GeForce RTX 4070')
    start(release, display=(3840, 2160, 144), **ultra)
    had = ini.read_text()
    for steps, size in (('2', (1920, 1440)), ('20', (2560, 1440))):
        start(had, display=(3840, 2160, 60), TEST_SCREEN=steps, **ultra)
        assert world == size and values(ini)['fps_target'] == '144', (steps, world, values(ini))
    # ... and where the new shape has no size with as many lines it is the recommended one, not Native
    slower = dict(TEST_GPU='AMD Radeon RX 6600')
    start(release, display=(3840, 2400, 60), **slower)
    assert world == (2560, 1600), world
    start(ini.read_text(), display=(3840, 2400, 165), TEST_SCREEN='1', **slower)
    assert world == (1920, 1080), world
    # a file with 16:9 at Native there is asked: it draws more than the recommended size
    assert start('fullscreen = 1\naspect = original\nresolution = match\nfps60 = 1\naniso16 = 1\n', display=(3840, 2400, 60), **gtx)[:2] == (1, 0)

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
    start(release, **gtx)
    assert start(ini.read_text().replace('fullscreen = 1', 'fullscreen = 0'), TEST_GAME_MODE='1', **gtx)[1] == 1
    # ... Aspect ratio changed on a TV: that shape's size, not "In use" then, and back. A yes there sets it to Auto
    for steps, want, use in [('', (1280, 720), 2), ('2', (960, 720), 1), ('20', (1280, 720), 2), ('3', (1152, 720), 1)]:
        assert start(release, **dict(deck, display=tv), TEST_ASPECT=steps)[1] == use and world == want, (steps, world)
    got = start(release, **dict(deck, display=tv), TEST_SCREEN='2u')[2]
    assert got['aspect'] == 'auto' and world == (1280, 720), (got, world)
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
    asked = dict(TEST_GPU='AMD Radeon RX 550')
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
    for change, group in [(('fps_target = 60', 'fps_target = 40'), 2), (('aniso16 = 1', 'aniso16 = 0'), 4), (('render = native 100 ', 'render = native 90 '), 1)]:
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
        assert [got[k] for k in picture] == ['75%', '1.5x', 'auto', '67', 'game', '100', 'off', '1', '165', '1'], (text, got)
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
            assert start(picked(text, 'video_recommended', 'Use them at the next start'))[2]['render'] == '2560x1440 100 75%', (id, choice)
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
    for pc in (dict(), gtx, slow):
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

    # F1's row: In use only in full screen, with Aspect ratio Auto and the texture filtering. The question before PLAY doesn't
    # ask for those alone. Anti-aliasing and an upscaler are the player's
    start(release)
    done = ini.read_text()
    for change, use in [(('', ''), 2), (('fullscreen = 1', 'fullscreen = 0'), 1), (('aniso16 = 1', 'aniso16 = 0'), 1), (('aspect = auto', 'aspect = original'), 1),
                        (('antialias = smaa', 'antialias = off'), 2), (('upscaler = fsr1', 'upscaler = dlss'), 2),
                        (('fps_target = 165', 'fps_target = 120'), 0), (('render = 2560x1440', 'render = 1920x1080'), 0)]:
        assert change[0] in done and start(done.replace(*change))[1] == use, change
    # a file from before the question: asked (nothing written meanwhile), unless it already has the same picture
    rec, same, *_ = start(old)
    assert rec == 1 and not same and ini.read_text() == old
    # a yes turns neither upscaling nor frame generation on, nor off
    for had in ('', 'upscaler = dlss\ndlss_render = 50\nframe_generation = 2\n', 'temporal_aa = fsr3\ntemporal_aa_render = 67\n'):
        for display in ((1920, 1080, 60), (3840, 2160, 165)):
            start('fullscreen = 1\nresolution = 1.5x\nantialias = off\n' + had, 1, display=display, TEST_YES='1')
            got = values(ini)
            want = dict({'upscaler': 'auto', 'temporal_aa': 'game', 'frame_generation': '0'},
                        **dict(x.split(' = ') for x in had.splitlines()), antialias='off')
            assert {k: got[k] for k in want} == want and got['render'].split()[1] == '100', (had, display, got)
    # with an upscaler: their Output resolution in Auto's shape, at Render scale 100%
    for render, aspect, now in [('native 150 match', 'auto', 'native 100 match'), ('native 100 match', '4:3', 'native 100 match'),
                                ('1920x1080 75 50%', 'auto', '1920x1080 100 50%'), ('1440x1080 100 50%', '4:3', '1920x1080 100 50%')]:
        had = f'fullscreen = 1\naspect = {aspect}\nrender = {render}\nresolution = {render.split()[2]}\nupscaler = dlss\ndlss_render = 50\nfps60 = 1\nfps_target = 165\naniso16 = 1\n'
        same = start(had, TEST_YES='1')[1]
        got = values(ini)
        assert same == (0 if ' 100 ' not in render else 1), (render, same)
        assert (got['render'], got['aspect'], got['upscaler'], got['dlss_render']) == (now, 'auto', 'dlss', '50'), (render, got)
    # compared by what is drawn in full screen, also in a window: nobody is asked for Fullscreen alone. A GTX 1660 Super at 1080p gets
    # Native, and an older file's 1x is that
    base = 'fps60 = 1\nfps60_lock = 1\naniso16 = 1\n'
    for word, full, equal in [('match', 0, 1), ('match', 1, 2), ('1x', 1, 2), ('1x', 0, 1), ('75%', 1, 0), ('75%', 0, 0), ('2x', 0, 0)]:
        rec, same, *_ = start(f'resolution = {word}\nfullscreen = {full}\n' + base, display=(1920, 1080, 60), TEST_GPU='NVIDIA GeForce GTX 1660 SUPER')
        assert rec == 1 and same == equal, (word, full, same)
    # ... at 4K 1920x1080: 50% of it is that. Native draws the same in the small window, and four times that in full screen: asked
    for word, full, equal in [('match', 0, 0), ('match', 1, 0), ('50%', 1, 2), ('50%', 0, 1), ('1x', 1, 2), ('1x', 0, 1),
                              ('50%\nrender = 1920x1080 100 50%', 0, 1), ('50%\nrender = 1920x1080 100 50%', 1, 2),
                              ('50%\nrender = 1920x1080 125 50%', 1, 0), ('75%', 1, 0)]:
        rec, same, *_ = start(f'resolution = {word}\nfullscreen = {full}\n' + base, display=(3840, 2160, 60), TEST_GPU='NVIDIA GeForce GTX 1660 SUPER')
        assert rec == 1 and same == equal, (word, full, same)
    mine = 'fullscreen = 1\nresolution = 1x\noutput_resolution = {}\nupscaler = dlss\ndlss_render = 67\nfps60 = 1\nfps_target = {}\n'
    # ... with an upscaler Output resolution is theirs: only Render scale and the limit count
    for size, fps, any_rate, equal in [('2x', 165, 1, True), ('match', 165, 1, True), ('1x', 165, 1, False), ('2x', 0, 1, False),
                                       ('2x', 0, 0, True), ('2x', 165, 0, True)]:  # (any_rate 0: a game version with 30 and 60)
        rec, same, *_ = start(mine.format(size, fps), any_rate)
        assert rec == 1 and bool(same) == equal, (size, fps, any_rate, same)

    print(f'{count} recommended video settings cases passed')
