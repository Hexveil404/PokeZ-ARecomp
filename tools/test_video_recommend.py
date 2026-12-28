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
DECK = (AMD, 'AMD Custom GPU 0932 (RADV VANGOGH)', 1, 8 * GB, 8, 16)
LCD, OLED = 1, 2  # DECK_*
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
    # ... and no slower ones: 30, and no Native AA
    ((NV, 'NVIDIA GeForce RTX 3050 Laptop GPU', 0, 4 * GB, 12, 16), FHD, RUNS, ('Medium', '1x', OFF, 100, 30)),
    ((NV, 'NVIDIA GeForce GTX 1050 Ti', 0, 4 * GB, 12, 16), FHD, NO_FILE, ('Medium', '1x', OFF, 100, 30)),
    (GTX1650, FHD, NO_FILE, ('Medium', '1x', OFF, 100, 30)),
    ((NV, 'NVIDIA GeForce GTX 1060 6GB', 0, 6 * GB, 12, 16), (1920, 1200, 60), NO_FILE, ('Medium', '1x', OFF, 100, 30)),
    ((AMD, 'Radeon RX 580 Series', 0, 8 * GB, 12, 16), FHD, MESA, ('Medium', '1x', OFF, 100, 30)),
    ((AMD, 'AMD Radeon RX 6500 XT', 0, 4 * GB, 12, 16), FHD, MESA, ('Medium', '1x', OFF, 100, 30)),
    (RTX4070[:4] + (6, 32), FHD, RUNS, ('Medium', '1x', OFF, 100, 30)),  # (6 threads)
    # the same card on other displays: about 1080p drawn, the picture the fixed size nearest to the display
    (RTX3060, (1366, 768, 60), RUNS, ('High', '1x', DLSS, 100, 60)),
    (RTX3060, (1920, 1200, 60), RUNS, ('High', '1x', DLSS, 100, 60)),
    (RTX3060, (2560, 1080, 60), RUNS, ('High', '1x', DLSS, 67, 60)),
    (RTX3060, QHD, RUNS, ('High', '1.5x', DLSS, 67, 60)),
    (RTX3060, (2560, 1600, 165), RUNS, ('High', '1.5x', DLSS, 67, 60)),
    (RTX3060, (3440, 1440, 100), RUNS, ('High', '1.5x', DLSS, 58, 60)),
    (RTX3060, (3440, 1440, 100), REFUSED, ('High', '1.5x', FSR3, 59, 60)),
    (RTX3060, (3840, 1600, 100), RUNS, ('High', '1.5x', DLSS, 58, 60)),
    (RTX3060, (5120, 1440, 120), RUNS, ('High', '1.5x', DLSS, 50, 60)),
    (RTX3060, UHD, RUNS, ('High', '2x', DLSS, 50, 60)),
    (RTX3060, UHD, REFUSED, ('High', '2x', FSR3, 50, 60)),
    (RTX3060, (7680, 4320, 60), RUNS, ('High', '2x', DLSS, 50, 60)),
    # under 8 GB: rebuilt at 1.5x at the most
    (GTX1660, UHD, NO_FILE, ('High', '1.5x', FSR3, 67, 60)),
    # ... and Medium never: what that costs there isn't measured
    (GTX1650, QHD, NO_FILE, ('Medium', '1x', OFF, 100, 30)),
    (GTX1650, UHD, NO_FILE, ('Medium', '1x', OFF, 100, 30)),
    ((NV, 'NVIDIA GeForce RTX 3050 Laptop GPU', 0, 4 * GB, 12, 16), QHD, RUNS, ('Medium', '1x', OFF, 100, 30)),
    # Ultra: about 1620p drawn, never less than 1.5x's picture; above 60 FPS with upscaling that draws less, a faster
    # display, 120 at the most, and 12 threads
    (RTX4070, FHD, RUNS, ('Ultra', '1.5x', DLSS, 100, 60)),
    (RTX4070, (1920, 1080, 144), NO_FILE, ('Ultra', '1.5x', FSR3, 67, 120)),
    (RTX4070, (2560, 1440, 60), RUNS, ('Ultra', '1.5x', DLSS, 100, 60)),
    (RTX4070, QHD, RUNS, ('Ultra', '1.5x', DLSS, 67, 120)),
    (RTX4070, (2560, 1440, 72), RUNS, ('Ultra', '1.5x', DLSS, 67, 72)),
    (RTX4070, (2560, 1440, 70), RUNS, ('Ultra', '1.5x', DLSS, 100, 60)),
    (RTX4070[:4] + (8, 32), (2560, 1440, 144), RUNS, ('Ultra', '1.5x', DLSS, 100, 60)),
    (RTX4070, (3440, 1440, 100), RUNS, ('Ultra', '1.5x', DLSS, 67, 100)),
    (RTX4070, (3840, 2160, 165), RUNS, ('Ultra', '2x', DLSS, 67, 120)),
    (RTX4070, (3840, 2160, 75), NO_FILE, ('Ultra', '2x', FSR3, 67, 75)),
    (RTX4070, (3840, 2160, 50), RUNS, ('Ultra', '2x', DLSS, 67, 60)),
    (RTX4070[:4] + (8, 32), (3840, 2160, 165), RUNS, ('Ultra', '2x', DLSS, 67, 60)),
    (RTX4070[:4] + (16, 14), (3840, 2160, 165), RUNS, ('High', '2x', DLSS, 50, 60)),
    ((NV, 'NVIDIA GeForce RTX 3080', 0, 10 * GB, 16, 32), UHD, RUNS, ('Ultra', '2x', DLSS, 67, 60)),
    # not NVIDIA's own driver (AMD, also on Linux; Intel; NVK; DirectX 12): the sizes from before, by the profile alone
    ((AMD, 'AMD Radeon RX 9070 XT', 0, 16 * GB, 16, 32), UHD, MESA, ('Ultra', '1.5x', OFF, 100, 60)),
    ((AMD, 'AMD Radeon RX 7900 XT (RADV NAVI31)', 0, 20 * GB, 16, 32), (3840, 2160, 144), MESA, ('Ultra', '1.5x', OFF, 100, 60)),
    ((AMD, 'AMD Radeon RX 9060 XT', 0, 16 * GB, 16, 32), FHD, MESA, ('High', '1x', OFF, 100, 60)),
    ((AMD, 'AMD Radeon RX 6700 XT', 0, 12 * GB, 16, 32), QHD, MESA, ('Ultra', '1.5x', OFF, 100, 60)),
    ((AMD, 'AMD Radeon RX 5600 XT', 0, 6 * GB, 12, 16), UHD, MESA, ('High', '1x', OFF, 100, 60)),
    ((INTEL, 'Intel(R) Arc(TM) A770 Graphics', 0, 16 * GB, 16, 32), QHD, MESA, ('High', '1x', OFF, 100, 60)),
    ((NV, 'NVIDIA GeForce RTX 4070 (NVK AD104)', 0, 12 * GB, 16, 32), QHD, MESA, ('Ultra', '1.5x', OFF, 100, 60)),
    # Light: never an upscaler that rebuilds; 75% as before, on bigger displays no more than 1x (integrated: 1280x720)
    (DECK, (1280, 800, 90), MESA, ('Light', '75%', OFF, 100, 30)),  # (another PC with the Deck's GPU)
    (UHD770, FHD, MESA, ('Light', '75%', OFF, 100, 30)),
    (UHD770, (1920, 1200, 60), MESA, ('Light', '75%', OFF, 100, 30)),
    (UHD770, QHD, MESA, ('Light', '1x', OFF, 100, 30)),
    (UHD770, UHD, MESA, ('Light', '1x', OFF, 100, 30)),
    ((NV, 'NVIDIA GeForce GTX 750 Ti', 0, 2 * GB, 8, 16), QHD, NO_FILE, ('Light', '75%', OFF, 100, 30)),
    ((NV, 'NVIDIA GeForce GTX 750 Ti', 0, 2 * GB, 8, 16), UHD, NO_FILE, ('Light', '1x', OFF, 100, 30)),
    ((NV, 'NVIDIA GeForce RTX 3060', 0, 12 * GB, 4, 16), FHD, NO_FILE, ('Light', '75%', OFF, 100, 30)),
    (RTX4070[:4] + (16, 8), FHD, RUNS, ('Light', '75%', OFF, 100, 30)),
    # a Steam Deck, by its model: its own settings, also with the RAM the graphics card leaves it
    (DECK, (1280, 800, 90), MESA, ('Steam Deck', 'match', OFF, 100, 45), OLED),
    (DECK, (1280, 800, 60), MESA, ('Steam Deck', 'match', OFF, 100, 30), LCD),
    (DECK[:5] + (11,), (1280, 800, 90), MESA, ('Steam Deck', 'match', OFF, 100, 45), OLED),
    # ... on a monitor or a TV: 1x, which is 1280x720 there, not two to eight times the pixels of its own screen
    (DECK, (1920, 1080, 60), MESA, ('Steam Deck', '1x', OFF, 100, 45), OLED),
    (DECK, (1920, 1200, 60), MESA, ('Steam Deck', '1x', OFF, 100, 45), OLED),
    (DECK, (3840, 2160, 60), MESA, ('Steam Deck', '1x', OFF, 100, 45), OLED),
    (DECK, (3840, 2160, 60), MESA, ('Steam Deck', '1x', OFF, 100, 30), LCD),
    (DECK, (1440, 900, 60), MESA, ('Steam Deck', '1x', OFF, 100, 45), OLED),
    (DECK, (1366, 768, 60), MESA, ('Steam Deck', 'match', OFF, 100, 45), OLED),  # (hardly more than its own)
    (DECK, (0, 0, 0), MESA, ('Steam Deck', '1x', OFF, 100, 45), OLED),  # (not known: taken as 1920x1080)
    # a display that isn't known: as 1080p at 60 Hz
    (RTX4070, (0, 0, 0), RUNS, ('Ultra', '1.5x', DLSS, 100, 60)),
]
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
    env['LARECOMP_STEAM_DECK'] = '0'  # (run on one: the PCs below aren't)
    lines = ''.join('|'.join(map(str, card + display + driver + (tuple(deck) or (0,)))) + '\n' for card, display, driver, _, *deck in PCS)
    out = subprocess.run([str(exe), 'pick'], input=lines, env=env, check=True, capture_output=True, text=True).stdout.splitlines()
    assert len(out) == len(PCS), out
    for (card, display, driver, want, *_), line in zip(PCS, out):
        profile, size, up, share, fps, whole, aniso, missing, *drawn = line.split('|')
        case = (card[1], display, line)
        up, share = int(up), int(share)
        assert (profile, size, up, share, int(fps)) == want, (case, want)
        assert int(aniso) == (profile != 'Light'), case
        # the line about NVIDIA's file: where FSR 3.1 is taken only because the file isn't there
        assert int(missing) == (up == FSR3 and driver == NO_FILE and 'RTX' in card[1]), case
        window, full, old_window, old_full = [(int(drawn[i]), int(drawn[i + 1])) for i in range(0, 8, 2)]
        if size not in ('75%', 'match'):  # the same in the 1280x720 window that the game starts in and in full screen (Auto: its shape)
            assert abs(window[1] - full[1]) <= 1, case
        # never smaller than v0.1.34 drew it by more than the upscaler's own share. (Light on a big display: meant to be)
        assert window[1] >= old_window[1] * share // 100 - 1, case
        assert full[1] >= old_full[1] * share // 100 - 1 or (profile, size) == ('Light', '1x'), case
        if up:  # near the budget: at most 15% over it, unless Performance is still too much
            assert full[0] * full[1] <= BUDGET[profile] * 1.15 or share == 50, case
            # what is left when upscaling is turned off in F1: the size without it
            assert whole == ('1.5x' if profile == 'Ultra' else '1x'), case
    count = len(PCS)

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
        count += len(out)
    for build, is_202 in [('b1f12fd919eae86a', '1'), ('7222e13ecf6adb32', '0'), ('8a1c86c437394b69', '0'),
                          ('0123456789abcdef', '0'), ('0', '0')]:
        out = subprocess.run([str(exe), 'build', build], env=env, check=True, capture_output=True, text=True).stdout
        assert out.strip() == is_202, (build, out)
        count += 1

    # the frame limit on game versions that know 30 and 60 only
    out = subprocess.run([str(exe), 'fps'], env=env, check=True, capture_output=True, text=True).stdout.splitlines()
    assert out == ['30 30 30', '40 30 30', '45 30 30', '50 30 30', '60 60 60', '72 60 60', '120 60 60'], out
    count += len(out)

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
        return rec, bool(same), values(ini), (w, h) if rec != 1 else int(smaa)

    # a first start (the release's own file): applied and answered. Written for older versions too: fps60 for a game
    # version without fps_target, and a resolution for a version that doesn't know output_resolution
    release = (ROOT / 'tools/za/za-default.ini').read_text(encoding='utf-8')
    rec, same, got, _ = start(release)
    assert rec == 2 and same and got['video_recommended'] == 'done'
    assert [got[k] for k in picture] == ['1.5x', '2x', 'dlss', '67', 'game', '100', 'off', '1', '120', '1'], got
    rec, same, got, _ = start(release, dlss=0, display=(2560, 1440, 144))
    assert [got[k] for k in picture] == ['1.5x', '1.5x', 'fsr1', '67', 'fsr3', '67', 'off', '1', '120', '1'], got
    rec, same, got, _ = start(release, display=(1920, 1080, 60), LARECOMP_VIDEO_PROFILE='medium')
    assert [got[k] for k in picture] == ['1x', 'match', 'fsr1', '67', 'game', '100', 'smaa', '0', '0', '1'], got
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
    # ... but never over what the player changed meanwhile: on 2.0.2 and on an older version it stays
    for any_rate in (1, 0):
        got = start(release, any_rate, TEST_MINE='1', **slow)[2]
        assert got['fps60'] == '1' and got['resolution'] == '75%' and 'video_recommended_wait' not in got, (any_rate, got)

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
        *_, got, _ = start(release, any_rate, TEST_MINE='1', **deck)
        assert (got['draw_distance'], got['appear_distance']) == far and got['resolution'] == '75%', (any_rate, got)

    # a player who answered: nothing changes, not a byte
    for answered in [old + 'video_recommended = done\n', 'resolution = 1x\nfps60 = 0\nvideo_recommended = done\n']:
        rec, same, *_ = start(answered)
        assert rec == 2 and not same and ini.read_text() == answered
    # a file from before the question: asked (nothing written meanwhile), unless it already has the same picture
    rec, same, *_ = start(old)
    assert rec == 1 and not same and ini.read_text() == old
    # upscaling out, on a card that gets none: SMAA on again. Off stays off for a player who had no upscaling
    for had, smaa in [('upscaler = dlss\ndlss_render = 50\n', 1), ('temporal_aa = fsr3\n', 1), ('upscaler = fsr1\n', 0)]:
        *_, now = start('resolution = 1.5x\nantialias = off\n' + had, display=(1920, 1080, 60), LARECOMP_VIDEO_PROFILE='medium')
        assert now == smaa, (had, now)
    mine = 'resolution = 1x\noutput_resolution = {}\nupscaler = dlss\ndlss_render = 67\nfps60 = 1\nfps_target = {}\n'
    for size, fps, any_rate, equal in [('2x', 120, 1, True), ('match', 120, 1, True), ('1x', 120, 1, False), ('2x', 0, 1, False),
                                       ('2x', 0, 0, True), ('2x', 120, 0, True)]:  # (any_rate 0: a game version with 30 and 60)
        rec, same, *_ = start(mine.format(size, fps), any_rate)
        assert rec == 1 and same == equal, (size, fps, any_rate, same)
    print(f'{count} recommended video settings cases passed')
