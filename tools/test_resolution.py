"""F1 > Resolution and Render scale (runtime/settings.c, runtime/nvn/output_scale.c): the sizes listed for what a display
reports, how the two are saved (and what v0.1.34 reads), and that every value of an older file is drawn as before, but for
3x and 4x on small displays. No game files or player settings are used."""
from concurrent.futures import ThreadPoolExecutor
import itertools
import json
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parent.parent
DESKTOP = (1280, 800), [(1280, 800), (1280, 720), (1024, 768), (864, 486), (800, 600), (720, 480), (640, 480)]
UPRIGHT = DESKTOP[0], DESKTOP[1] + [(h, w) for w, h in DESKTOP[1]]  # (X11 reports those too)
GAMESCOPE = (3840, 2160), [(3200, 1800), (2880, 1800), (2560, 1600), (2560, 1440), (1920, 1200), (1920, 1080), (1680, 1050),
                           (1600, 1200), (1600, 900), (1440, 900), (1280, 1024), (1280, 800), (1280, 720), (1024, 768),
                           (800, 600), (640, 480), (320, 200), (3840, 2160), (1920, 1080)]
AUTO, A169, A43, A1610, A219 = 0, 1, 2, 3, 4


def display(d):
    return f'display {d[0][0]} {d[0][1]} ' + ' '.join(f'{w}x{h}' for w, h in d[1])


def size(mode, lines_one=1080):  # the N of an older file's N x
    return {'1x': 1, '1.5x': 1.5, '2x': 2, '3x': 3, '4x': 4}[mode] * lines_one


with tempfile.TemporaryDirectory() as directory:
    directory = Path(directory)
    exe = directory / ('resolution.exe' if os.name == 'nt' else 'resolution')
    subprocess.run(shlex.split(os.environ.get('CC', 'clang')) +
                   ['-std=gnu11', '-Iruntime', *(['-I' + os.environ['DEPS'] + '/include'] if os.environ.get('DEPS') else []),
                    'runtime/settings.c', 'runtime/cosmetic_colour.c', 'runtime/nvn/output_scale.c',
                    'tools/test_resolution.c', '-o', str(exe), '-lm'], cwd=ROOT, check=True)
    env = {k: v for k, v in os.environ.items() if not k.startswith('LARECOMP_')}
    env.update(LARECOMP_STEAM_DECK='0', LARECOMP_DYN_TEST='1')
    ini = directory / 'test.ini'
    count = 0

    def run(text, *commands, **more):
        ini.write_text(text)
        out = subprocess.run([str(exe), 'run'], input=''.join(c + '\n' for c in commands), capture_output=True, text=True,
                             check=True, env=dict(env, LARECOMP_SETTINGS=str(ini), **more)).stdout.splitlines()
        return [line for line in out if not line.startswith('[')]

    def saved():
        return dict(line.split(' = ', 1) for line in ini.read_text().splitlines() if ' = ' in line)

    def drawn(line):  # (the finished picture)
        return tuple(int(v) for v in line.split()[:2])

    # v0.1.34's files, against what it drew: upscaling (DLSS running, FSR or XeSS below 100%) at output_resolution, else at
    # `resolution`, with Dynamic only there. name: (keys, quality %, running)
    fsr, dlss, xess = 'temporal_aa = fsr3\ntemporal_aa_render = 59\n', 'upscaler = dlss\ndlss_render = 50\n', 'temporal_aa = xess\nxess_render = 59\n'
    ups = {'off': ('upscaler = fsr1\ntemporal_aa = game\n', 100, 0),
           'fsr': ('upscaler = fsr1\ntemporal_aa = fsr3\ntemporal_aa_render = 67\n', 67, 1),
           'fsr2': ('upscaler = fsr1\ntemporal_aa = fsr2\ntemporal_aa_render = 50\n', 50, 1),
           'xess': ('upscaler = fsr1\ntemporal_aa = xess\nxess_render = 59\n', 59, 1),
           'aa': ('upscaler = fsr1\ntemporal_aa = fsr3\ntemporal_aa_render = 100\n', 100, 1),
           'xessaa': ('upscaler = fsr1\ntemporal_aa = xess\nxess_render = 100\n', 100, 1),
           'dlaa': ('upscaler = fsr1\ntemporal_aa = dlaa\n', 100, 1),
           'dlss': ('upscaler = dlss\ndlss_render = 33\ntemporal_aa = game\n', 33, 1),
           'nodlss': ('upscaler = dlss\ndlss_render = 67\ntemporal_aa = game\n', 67, 0)}
    UPSCALING = ['fsr', 'fsr2', 'xess', 'dlss']
    # DLSS chosen with another choice behind it (F1 leaves temporal_aa alone when DLSS is picked): where DLSS doesn't run,
    # that one does
    behind = [('game', 100), ('dlaa', 100), ('xess', 59), ('xess', 100)] + [(t, q) for t in ('fsr2', 'fsr3', 'fsr4') for q in (100, 67, 59, 50)]
    for (temporal, q), running in itertools.product(behind, [0, 1]):
        name = f'dlss-{temporal}{q}-{running}'
        quality = f'xess_render = {q}' if temporal == 'xess' else f'temporal_aa_render = {q}'
        ups[name] = (f'upscaler = dlss\ndlss_render = 50\ntemporal_aa = {temporal}\n{quality}\n', 50 if running else q, running)
        if running or (temporal not in ('game', 'dlaa') and q < 100):
            UPSCALING.append(name)
    shapes = {AUTO: None, A43: 4 / 3, A169: 16 / 9, A219: 64 / 27}
    words = ['match', 'dynamic', '75%', '50%', '25%', '1x', '1.5x', '2x', '3x', '4x']
    settings = list(itertools.product(words, ['match', '1x', '1.5x', '2x', '3x', '4x'], ups))
    # (display, window): full screen, and windows of another size and shape on it
    screens = [(d, d) for d in [(1280, 800), (1920, 1080), (2560, 1440), (3440, 1440), (3840, 2160)]]
    screens += [((3840, 2160), (1280, 720)), ((1920, 1200), (1600, 900)), ((1920, 1080), (1024, 768))]
    pcs = list(itertools.product(screens, shapes, [0, 1], [0, 1]))

    def v134(mode, window_h, hand, igpu, upscales):  # (lines it draws; the display's cap came later)
        if mode in ('match', 'dynamic', '75%', '50%', '25%'):
            return window_h * {'75%': .75, '50%': .5, '25%': .25}.get(mode, 1)
        return size(mode, 720 if hand or (mode == '1x' and igpu and not upscales) else 1080)

    def box(window, aspect):  # (the picture's own shape in the window)
        w, h = window
        a = shapes[aspect]
        if a and abs(w / h / a - 1) > .02:
            w, h = min(w, h * a), min(w, h * a) / a
        return w, h

    def table(numbered):
        i, (res, out, up) = numbered
        keys, share, running = ups[up]
        path = directory / f'table{i}.ini'
        path.write_text(f'resolution = {res}\noutput_resolution = {out}\n{keys}')
        cases = ''.join(f'{d[0]} {d[1]} {aspect} {share} {running} {hand} {igpu} {win[0]} {win[1]}\n' for (d, win), aspect, hand, igpu in pcs)
        got = subprocess.run([str(exe), 'table'], input=cases, capture_output=True, text=True, check=True,
                             env=dict(env, LARECOMP_SETTINGS=str(path))).stdout.splitlines()
        got = [line for line in got if not line.startswith('[')]
        assert len(got) == len(pcs)
        for (((dw, dh), win), aspect, hand, igpu), line in zip(pcs, got):
            w, h = box(win, aspect)
            upscales = up in UPSCALING
            mode = out if upscales else res
            lines = v134(mode, h, hand, igpu, upscales)
            if mode in ('3x', '4x') and not upscales:
                lines = min(lines, 2 * box((dw, dh), aspect)[1])  # (the one change)
            got_w, got_h = drawn(line)
            case = (dw, dh, win, aspect, res, out, up, hand, igpu, line)
            assert abs(got_w - lines * w / h) <= 1.5 and abs(got_h - lines) <= 1.5, case
            world = lines * share / 100 if upscales else lines
            assert abs(int(line.split()[3]) - world) <= 1.5, case
            assert int(line.split()[4]) == (res == 'dynamic' and not upscales), case
        return len(got)

    with ThreadPoolExecutor(4) as pool:
        count += sum(pool.map(table, enumerate(settings)))

    # ... saved again, and read with v0.1.34's rules: the same picture or the nearest size it has, Dynamic kept
    screen = (3840, 2160), [(2560, 1440), (1920, 1080), (1280, 720)]

    def nearest(want, upscales, got, case):  # (v0.1.34's sizes on a 4K display)
        sizes = [2160, 1080, 1620, 3240, 4320] + ([] if upscales else [540])
        assert abs(got - want) <= min(abs(s - want) for s in sizes) + 1, (case, want, got)

    def old_reads(upscales):
        s = saved()
        mode = s['output_resolution'] if upscales else s['resolution']
        return v134(mode, 2160, 0, 0, upscales)

    for res, out, up in itertools.product(words, ['match', '1x', '2x', '4x'], ups):
        keys, share, running = ups[up]
        upscales = up in UPSCALING
        text = f'resolution = {res}\noutput_resolution = {out}\n{keys}'
        norun = [] if running else ['norun']
        first = run(text, display(screen), *norun, 'known', 'draw', 'dyn', 'save')
        assert first[1] == str(int(res == 'dynamic' and not upscales)), (text, first)
        nearest(v134(out if upscales else res, 2160, 0, 0, upscales), upscales, old_reads(upscales), (text, saved()))
        if first[1] == '1':
            assert saved()['resolution'] == 'dynamic' and saved()['resolution_dynamic'] == '1', (text, saved())
        # the second start, and DLSS running or not on it: the same
        again = ini.read_text()
        for later in [norun, [] if norun else ['norun']]:
            got = run(again, display(screen), *later, 'known', 'draw', 'dyn')
            assert got[1] == first[1] and (later != norun or got[0] == first[0]) and drawn(got[0]) == drawn(first[0]), (text, got, first)
        count += 1

    # DLSS chosen, saved before the device is known: the older lines as they were, and picked by what runs then
    behind_dlss = [('temporal_aa = game\n', False), ('temporal_aa = fsr3\ntemporal_aa_render = 67\n', True),
                   ('temporal_aa = fsr3\ntemporal_aa_render = 100\n', False)]
    for res, out, running, file, (temporal, on) in itertools.product(words, ['match', '1x', '2x', '4x'], [True, False], [True, False], behind_dlss):
        text = f'resolution = {res}\noutput_resolution = {out}\n{dlss}{temporal}'
        first, there = [] if running else ['norun'], {} if file else {'TEST_NOFILE': '1'}
        got = run(text, display(screen), *first, 'draw', 'dyn', 'save', **there)
        assert saved()['resolution'] == res and saved()['output_resolution'] == out and 'render' not in saved(), (text, saved())
        # (the start screen shows DLSS running's picture where its file is there)
        assert got[1] == str(int(res == 'dynamic' and not (file or on))), (text, file, got)
        got = run(ini.read_text(), display(screen), *first, 'known', 'draw', 'dyn', **there)
        upscales = running or on
        want = v134(out if upscales else res, 2160, 0, 0, upscales)
        if not upscales and res in ('3x', '4x'):
            want = min(want, 4320)
        assert drawn(got[0])[1] == round(want) and got[1] == str(int(res == 'dynamic' and not upscales)), (text, running, file, got)
        count += 1
    # ... changed on the start screen first: what is on the screen counts
    text = f'resolution = dynamic\noutput_resolution = 2x\n{dlss}temporal_aa = game\n'
    for change, lines, dynamic in [('scale 150', 3240, '0'), ('res 1920 1080', 2160, '0'), ('upscale 1 3 67 0', 2160, '0'),
                                   ('upscale 3 0 50 1', 2160, '1')]:
        got = run(text, display(screen), 'norun', change, 'save', 'known', 'draw', 'dyn')
        assert drawn(got[0])[1] == lines and got[1] == dynamic and 'render' in saved(), (change, got, saved())
        count += 1

    # the sizes listed for what a display reports: Native first, then smaller ones of the shape
    for d, aspect, want in [
            (DESKTOP, AUTO, '1280x800'), (UPRIGHT, AUTO, '1280x800'), (DESKTOP, A169, '1280x720 864x486'),
            (UPRIGHT, A43, '1067x800 1024x768 800x600 640x480'),
            (GAMESCOPE, AUTO, '3840x2160 3200x1800 2560x1440 1920x1080'),  # (once each; nothing under half the height)
            (GAMESCOPE, A43, '2880x2160 1600x1200'), (GAMESCOPE, A219, '3840x1620'),
            (((1920, 1080), []), AUTO, '1920x1080')]:  # (a display that reports nothing)
        assert run('', display(d), f'aspect {aspect}', 'sizes') == [want], (d, aspect, want)
        count += 1

    # a smaller Resolution and a Render scale: saved, read back, and a word v0.1.34 knows for the nearest picture
    tv = (3840, 2160), [(2560, 1440), (1920, 1080), (1280, 720)]
    for res, scale, word, line, picture in [
            ('1920 1080', 100, '50%', '1920x1080 100', (1920, 1080)), ('1920 1080', 200, 'match', '1920x1080 200', (3840, 2160)),
            ('0 0', 150, '3x', 'native 150', (5760, 3240)), ('0 0', 60, '50%', 'native 60', (2304, 1296)),
            ('2560 1440', 75, '50%', '2560x1440 75', (1920, 1080))]:
        got = run('volume = 1\n', display(tv), f'res {res}', f'scale {scale}', 'draw', 'save')
        s = saved()
        assert drawn(got[0]) == picture and s['resolution'] == word and s['render'] == f'{line} {word}', (res, scale, got, s)
        text = ini.read_text()
        assert drawn(run(text, display(tv), 'draw', 'save')[0]) == picture and ini.read_text() == text, (res, scale)
        # changed by hand, by a script or by v0.1.34 (which drops the other line): that word counts
        assert drawn(run(text.replace(f'resolution = {word}\n', 'resolution = 25%\n'), display(tv), 'draw')[0]) == (960, 540)
        count += 1
    # older words alone: saved with the one size beside them, the same words kept, and read the same
    for word in ['auto', 'match', '75%', '50%', '25%', 'dynamic', '1x', '1.5x', '2x', '3x', '4x']:
        run(f'resolution = {word}\n', display(tv), 'save')
        assert saved()['resolution'] == word and saved()['render'].split()[2] == word, (word, saved())
        text = ini.read_text()
        run(text, display(tv), 'save')
        assert ini.read_text() == text, (word, text, ini.read_text())
        count += 1

    # Render scale and Output resolution never change with upscaling, its mode or Dynamic, in any order, and the picture is
    # Output resolution x Render scale with each of them. (UPSCALE_*, TAA_*, quality, Dynamic)
    FSR1, DLSS = 1, 3
    modes = [(FSR1, 0, 100, 0), (FSR1, 0, 100, 1), (FSR1, 3, 100, 0), (FSR1, 3, 100, 1), (FSR1, 3, 67, 0), (FSR1, 3, 50, 1),
             (FSR1, 2, 100, 1), (FSR1, 5, 59, 0), (DLSS, 0, 67, 0), (DLSS, 0, 100, 1), (DLSS, 0, 33, 1)]
    for pct, (rw, rh) in itertools.product([50, 75, 100, 150, 200], [(0, 0), (1920, 1080), (1600, 900)]):
        lines = (rh or 2160) * pct / 100
        commands = ['known', f'res {rw} {rh}', f'scale {pct}']
        for m in modes + modes[::-1]:
            commands += ['upscale %d %d %d %d' % m, 'draw', 'save', 'state']
        got = run('volume = 1\n', display(tv), *commands)
        for m, picture, state in zip(modes + modes[::-1], got[::2], got[1::2]):
            share = 1 if m[0] != DLSS and (m[1] == 0 or m[2] == 100) else min(m[2], 99) / 100
            assert abs(drawn(picture)[1] - lines) <= 1 and abs(int(picture.split()[3]) - lines * share) <= 1.5, (pct, rw, m, picture)
            assert state.split()[-1] == f'{rw}x{rh}', (pct, m, state)
        assert saved()['render'].split()[:2] == [f'{rw}x{rh}' if rw else 'native', str(pct)], (pct, saved())
        # read with v0.1.34's rules, upscaling on and off: the nearest size it has
        for upscale, upscales in [((FSR1, 3, 67, 0), True), ((FSR1, 0, 100, 0), False), ((DLSS, 0, 67, 1), True)]:
            run('volume = 1\n', display(screen), 'known', f'res {rw} {rh}', f'scale {pct}', 'upscale %d %d %d %d' % upscale, 'save')
            nearest(lines, upscales, old_reads(upscales), (pct, rw, upscale, saved()))
        # DLSS chosen but not running, Dynamic switched on: v0.1.34 has it too
        run('volume = 1\n', display(screen), 'norun', 'known', f'scale {pct}', f'upscale {DLSS} 0 67 1', 'save')
        assert saved()['resolution'] == 'dynamic' and saved()['resolution_dynamic'] == '1', saved()
        count += 1
    # ... and the menu's rows for those three never set a size
    menu = (ROOT / 'runtime/ui/menu_video.h').read_text(encoding='utf-8')
    for first, end in [('static void rows_dynamic(', '    if (on && !room)'), ('static void rows_upscaling(', '// How a picture smaller')]:
        body = menu[menu.index(first):menu.index(end, menu.index(first))]
        for word in ['settings_render_set', 'res_mode =', 'res_w =', 'res_h =', 'render_pct =']:
            assert word not in body, (first, word)
        count += 1

    # while running: another display and another shape. Native for now, the choice stays saved
    deck_screen = DESKTOP
    got = run('volume = 1\n', display(tv), 'res 1920 1080', 'scale 100', 'draw', display(deck_screen), 'draw', 'save',
              display(tv), 'draw', f'aspect {A43}', 'draw', f'aspect {AUTO}', 'draw')
    assert [drawn(x) for x in got] == [(1920, 1080), (1280, 800), (1920, 1080), (2880, 2160), (1920, 1080)], got
    assert saved()['render'].startswith('1920x1080 '), saved()
    # an older file's 2x docked and undocked: the same picture on both, as before
    got = run('resolution = 2x\n', display(tv), 'draw', display(deck_screen), 'draw')
    assert [drawn(x)[1] for x in got] == [2160, 2160], got
    count += 2

    # the recommendation takes Output resolution back to Native, at Render scale 100%
    start = 'resolution = 50%\nrender = 1920x1080 125 50%\n'
    got = run(start, display(tv), 'draw', 'recommend', 'draw', 'save')
    assert drawn(got[0]) == (2400, 1350) and drawn(got[1]) == (3840, 2160) and saved()['render'] == 'native 100 match', (got, saved())
    # a usual size in the file is drawn, though the display's list ends at half its height
    got = run('resolution = 50%\nrender = 1600x900 100 50%\n', display(tv), 'draw', 'sizes', 'res 0 0', 'sizes', 'res 1600 901', 'draw')
    assert drawn(got[0]) == (1600, 900) and drawn(got[3]) == (3840, 2160), got
    assert got[1:3] == ['3840x2160 2560x1440 1920x1080 1600x900', '3840x2160 2560x1440 1920x1080'], got
    count += 2
    # ... and the Steam Deck preset's row takes it back to Native, until it moves on
    run('resolution = 50%\nrender = 1920x1080 100 50%\n', display(tv), 'deck', 'save')
    assert saved()['render'] == '1920x1080 100 50%', saved()
    count += 1
    # the Aspect ratio row: the ratios the display reports a size for, and the one in use
    for d, commands, want in [
            (DESKTOP, [], '*auto 4:3 16:10 16:9'),
            (UPRIGHT, [], '*auto 4:3 16:10 16:9'),
            (DESKTOP, [f'aspect {A219}'], 'auto 4:3 16:10 16:9 *21:9'),
            (GAMESCOPE, [], '*auto 4:3 16:10 16:9'),
            (((3440, 1440), [(3440, 1440), (1920, 1080)]), [], '*auto 16:9 21:9'),
            (((1920, 1080), []), [], '*auto 4:3 16:10 16:9 21:9')]:
        got = run('', display(d), *commands, 'ratios')
        assert got == [want], (d, commands, want, got)
        count += 1
    for word, want in [('16:9', 'original'), ('original', 'original'), ('21:9', '21:9'), ('unlocked', 'auto')]:
        got = run(f'aspect = {word}\n', display(DESKTOP), 'ratios', 'save')
        assert saved()['aspect'] == want and ('*16:9' in got[0]) == (want == 'original'), (word, got, saved())
        count += 1

    # Dynamic resolution from older files: (file) -> Dynamic, the three qualities, the word saved
    for text, state, word in [
            ('resolution = dynamic\n', '1 100 67 59', 'dynamic'),
            ('resolution = dynamic\nupscaling_dynamic = 0\n', '1 100 67 59', 'dynamic'),
            ('resolution = match\nupscaling_dynamic = 1\n', '0 100 67 59', 'match'),  # (it did nothing without upscaling)
            ('resolution = dynamic\n' + fsr, '0 59 67 59', 'match'),                  # (nor this with it)
            ('resolution = match\nupscaling_dynamic = 1\n' + fsr, '1 100 67 59', 'dynamic'),
            ('resolution = match\nupscaling_dynamic = 1\n' + dlss, '1 100 100 59', 'dynamic'),
            ('resolution = match\nupscaling_dynamic = 1\n' + xess, '1 100 67 100', 'dynamic'),
            ('resolution = match\nupscaling_dynamic = 0\n' + fsr, '0 59 67 59', 'match'),
            # the game's own dynamic resolution, a setting up to v0.1.34: Dynamic resolution in its place
            ('resolution = match\ndynamic_res = off\n', '0 100 67 59', 'match'),
            ('resolution = match\ndynamic_res = game\n', '1 100 67 59', 'dynamic'),
            ('resolution = match\ndynamic_res = game\nresolution_dynamic = 0\nrender = native 100 match\n', '1 100 67 59', 'dynamic'),
            ('resolution = match\ndynamic_res = game\n' + fsr, '1 59 67 59', 'match')]:
        for _ in range(2):  # (what was saved is read again the same)
            got = run(text, display(tv), 'known', 'state', 'save')
            assert got[0].rsplit(' ', 2)[0] == state and saved()['resolution'] == word, (text, got, saved())
            assert saved()['resolution_dynamic'] == state[0], (text, saved())
            text = ini.read_text()
        count += 1
    # Dynamic with an Output resolution and a Render scale of its own, and with an older file's N x: kept
    for text in ['resolution = dynamic\nresolution_dynamic = 1\nrender = 1920x1080 77 dynamic\n',
                 'resolution = dynamic\nresolution_dynamic = 1\nrender = native 2x dynamic\n']:
        got = run(text, display(tv), 'state', 'save')
        assert got[0].startswith('1 ') and saved()['render'] == text.split('render = ')[1].strip(), (text, got, saved())
        count += 1
    # macOS: v0.1.34 has no FSR or XeSS there, a copied file's doesn't count
    mac = directory / ('mac.exe' if os.name == 'nt' else 'mac')
    subprocess.run(shlex.split(os.environ.get('CC', 'clang')) +
                   ['-std=gnu11', '-DLARECOMP_NO_TEMPORAL', '-Iruntime', *(['-I' + os.environ['DEPS'] + '/include'] if os.environ.get('DEPS') else []),
                    'runtime/settings.c', 'runtime/cosmetic_colour.c', 'runtime/nvn/output_scale.c',
                    'tools/test_resolution.c', '-o', str(mac), '-lm'], cwd=ROOT, check=True)
    ini.write_text('resolution = 1.5x\noutput_resolution = 3x\n' + fsr)
    got = subprocess.run([str(mac), 'run'], input='state\n', capture_output=True, text=True, check=True,
                         env=dict(env, LARECOMP_SETTINGS=str(ini))).stdout.splitlines()
    assert got[-1].split()[-2] == '1.5x', got
    count += 1
    # an upscaler off after errors: the picture is drawn whole, so at 100% at most
    for scale, want in [(200, 2160), (125, 2160), (100, 2160), (50, 1080)]:
        got = run('volume = 1\n', display(tv), 'known', f'scale {scale}', 'upscale 1 3 50 0', 'draw', 'stop', 'draw')
        assert drawn(got[0])[1] == 2160 * scale / 100 and drawn(got[1])[1] == want, (scale, got)
        count += 1
    got = run('resolution = match\noutput_resolution = 4x\ntemporal_aa = fsr3\ntemporal_aa_render = 50\n', display(tv), 'known', 'draw', 'stop', 'draw')
    assert [drawn(x)[1] for x in got] == [4320, 2160], got
    count += 1
    # a fixed size's lines, for F1 and the start screen alike: 3x and 4x without upscaling end at 200% of the display
    got = run('', display(((1920, 1080), [])), 'lines 4 0 0', 'lines 4 1 0', 'lines 3 0 0', 'lines 2 0 0', 'lines 13 0 0', 'lines 3 0 1')
    assert got == ['2160', '4320', '2160', '2160', '1620', '2160'], got
    window = (ROOT / 'runtime/ui/video_recommend.mm').read_text(encoding='utf-8')
    body = window[window.index('int video_size_lines('):]
    assert 'settings_fixed_lines' in body[:body.index('\n}')]
    # the recommended settings' window: its sizes are the ones drawn, in full screen the display's, in a window the window's
    for d, wnd, commands, want in [
            ((3840, 2160), None, ['fixed 0'], '3840 2160 100'), ((3840, 2160), (1280, 720), ['fixed 0'], '1280 720 100'),
            ((3840, 2160), None, ['fixed 1'], '1920 1080 50'), ((3840, 2160), (1280, 720), ['fixed 1'], '1920 1080 150'),
            ((3840, 2160), (1280, 720), ['scale 50'], '640 360 50'),
            ((2560, 1440), None, ['fixed 13'], '2880 1620 113'), ((3440, 1440), None, ['fixed 13'], '3870 1620 113'),
            ((2560, 1600), None, ['fixed 1'], '1728 1080 68')]:  # (13: RES_X15)
        got = run('', display((d, [])), *([f'window {wnd[0]} {wnd[1]}'] if wnd else []), *commands, 'shown')[0].split()
        assert got[0:2] + got[4:5] == want.split(), (d, wnd, commands, got)
        count += 1
    kinds = [f'upscale {FSR1} 0 100 0', f'upscale {FSR1} 3 67 0', f'upscale {DLSS} 0 50 0', f'upscale {DLSS} 0 67 1', f'upscale {DLSS} 3 59 0',
             f'upscale {FSR1} 5 59 0']
    for d in [(3840, 2160), (3440, 1440), (2560, 1600), (1920, 1080), (1366, 768)]:
        for wnd in [d, (1280, 720), (1280, 800), (1920, 1001)]:
            for state in [[], ['norun'], ['stop'], ['handheld 1']]:
                cases = [(aspect, res, size, kind) for aspect in (AUTO, A43) for res in ('0 0', '1920 1080')
                         for size in ('fixed 0', 'fixed 1', 'fixed 2', 'fixed 3', 'fixed 4', 'fixed 13', 'scale 75', 'scale 125') for kind in kinds]
                got = run('', display((d, [d, (1920, 1080)])), f'window {wnd[0]} {wnd[1]}', *state,
                          *(x for aspect, res, size, kind in cases for x in (f'aspect {aspect}', f'res {res}', size, kind, 'draw', 'shown')))
                assert len(got) == 2 * len(cases), (d, wnd, state)
                for case, real, says in zip(cases, got[::2], got[1::2]):
                    real, says = list(map(int, real.split())), list(map(int, says.split()))
                    n = 2 if state == ['stop'] else 4  # (stopped: the test's upscaler goes on, only the size ends at 100%)
                    assert all(abs(a - b) <= 1 for a, b in zip(real[:n], says[:n])), (d, wnd, state, case, real, says)
                    count += 1
    # DLSS chosen that doesn't run (another card, DirectX 12, not started yet): 67% is set, the whole size is drawn and shown
    got = run('resolution = match\n' + dlss, display(tv), 'known', 'shown', 'norun', 'shown', 'draw')
    assert got[0].split()[2] != '3840' and got[1].split()[:4] == ['3840', '2160'] * 2 == got[2].split(), got
    # ... and with FSR behind it that is what runs
    got = run('resolution = match\n' + dlss + 'temporal_aa = fsr3\ntemporal_aa_render = 50\n', display(tv), 'known', 'norun', 'shown')
    assert got[0].split()[2:4] == ['1920', '1080'], got
    # the recommended picture (Native) is drawn already? In the window and in full screen: tools/test_video_recommend.py
    # has more
    for wnd, commands, same in [(None, [], '1'), ((1280, 720), [], '1'), (None, ['scale 75'], '0'), (None, ['res 1920 1080'], '0'),
                                ((1280, 720), ['res 1920 1080'], '0'), ((1600, 900), ['res 1600 900'], '0')]:
        got = run('', display(tv), 'recommend', *([f'window {wnd[0]} {wnd[1]}'] if wnd else []), *commands, 'same')
        assert got == [same], (wnd, commands, got)
        count += 1
    count += 2
    body = window[window.index('int video_window('):]
    assert 'settings_video_size(' in body and 'settings_video_rec_size(' in body and 'settings_video_drawn(' in body
    # an upscaler that stopped is tried again after another Output resolution
    exec_c = (ROOT / 'runtime/nvn/vulkan/exec.c').read_text(encoding='utf-8')
    key = exec_c[exec_c.index('unsigned vk_taa_settings_key(void) {'):]
    key = key[:key.index('\n}')]
    assert 'g_settings.res_w' in key and 'g_settings.res_h' in key, key
    count += 2
    # present_mode: older files as before (anything but fifo was mailbox), V-Sync Off's word kept
    for text, want in [('', 'mailbox'), ('present_mode = mailbox\n', 'mailbox'), ('present_mode = fifo\n', 'fifo'),
                       ('present_mode = immediate\n', 'immediate'), ('present_mode = relaxed\n', 'mailbox')]:
        run(text, display(tv), 'save')
        assert saved()['present_mode'] == want, (text, saved())
        count += 1
    # a window: only the sizes of the picture's own shape inside it are listed, and drawn
    pc = ((1920, 1080), [(1920, 1080), (1600, 900), (1280, 720)])
    for window, want_list, size in [((1920, 1001), '', ['1920', '1001']), ((1280, 720), '', ['1280', '720']),
                                    ((1600, 900), '1280x720', ['1280', '720'])]:
        got = run('', display(pc), f'window {window[0]} {window[1]}', 'res 1280 720', 'list', 'draw')
        assert got[-1].split()[:2] == size and got[0] == want_list, (window, got)
        count += 1
    # a 16:9 window on a 16:10 display: its own shape's sizes work
    got = run('', display(((1920, 1200), [(1920, 1200), (1280, 800), (1280, 720)])), 'window 1600 900', 'res 1280 720', 'list', 'draw')
    assert got[0] == '1280x720' and got[1].split()[:2] == ['1280', '720'], got
    count += 1
    # every size the row lists is the one drawn, whatever the display's shape and the aspect ratio
    listing = [(1920, 1080), (1600, 900), (1280, 720), (1680, 1050), (1440, 900), (1280, 800), (1600, 1200), (1400, 1050),
               (1024, 768), (2560, 1080), (1920, 800), (1280, 540)]
    for native in [(1920, 1200), (2560, 1600), (3440, 1440), (1600, 1200), (1920, 1080)]:
        modes = native, [native] + [m for m in listing if m[0] <= native[0] and m[1] <= native[1]]
        for aspect in [AUTO, A169, A43, A1610, A219]:
            listed = run('', display(modes), f'aspect {aspect}', 'sizes')[0].split()[1:]
            for size in listed:
                w, h = map(int, size.split('x'))
                got = drawn(run('', display(modes), f'aspect {aspect}', f'res {w} {h}', 'draw')[0])
                assert abs(got[1] - h) <= 1 and abs(got[0] - w) <= .02 * w + 2, (native, aspect, size, got)
                count += 1
    # RecompLauncher's sizes (recomplauncher.json) put into a file the game saved: each is the picture its name says, with an
    # upscaler and without, and what the game saves afterwards still is that choice there (all of its lines are compared)
    sizes = next(s for s in json.loads((ROOT / 'recomplauncher.json').read_text(encoding='utf-8'))['settings'] if s['id'] == 'resolution')
    # (if it writes the defaults of lines a file doesn't have: that never changes what is drawn, and answers no question)
    entries = json.loads((ROOT / 'recomplauncher.json').read_text(encoding='utf-8'))['settings']
    assert [s['defaults'] for s in entries if 'video_recommended' in str(s.get('defaults'))] == [{'video_recommended': 'none'}]
    for text in ['resolution = dynamic\n', 'resolution = 1.5x\noutput_resolution = 2x\n' + dlss, 'resolution = 1.5x\noutput_resolution = match\n' + fsr,
                 'resolution = 75%\nrender = 1920x1080 75 75%\n', 'resolution = 1.5x\n']:
        lines = {**sizes['defaults'], 'video_recommended': 'none', **dict(x.split(' = ') for x in text.splitlines())}
        got = [run(t, display(tv), 'known', 'draw', 'state', 'save') + [saved()['video_recommended']]
               for t in (text, ''.join(f'{k} = {v}\n' for k, v in lines.items()))]
        assert got[0] == got[1] and got[0][-1] == 'none', (text, got)
        count += 1
    for before, up in itertools.product(['resolution = 2x\n', 'resolution = dynamic\n', 'resolution = 75%\n'], ['off', 'fsr', 'dlss']):
        for choice in sizes['choices']:
            run(before + 'video_recommended = done\n' + ups[up][0], display(tv), 'known', 'save')
            text = ''.join(f'{k} = {v}\n' for k, v in {**saved(), **choice['set']}.items())
            got = run(text, display(tv), 'known', 'draw', 'dyn', 'save')
            name = choice['label']
            lines = int(name[:-1]) if name.endswith('p') else 2160 * int(name[:-1]) // 100 if name.endswith('%') else 2160
            assert drawn(got[0])[1] == lines and got[1] == str(int(name == 'Dynamic')), (before, up, name, got)
            if name != 'Dynamic' or up != 'fsr':  # (FSR with Dynamic is saved in v0.1.34's words for it)
                assert choice['set'].items() <= saved().items(), (before, up, name, saved())
            count += 1
    # a display that isn't known: saving leaves the resolution lines as they are
    for text in ['resolution = 50%\nrender = 1920x1080 100 50%\n', 'resolution = 3x\nrender = 1920x1080 3x 3x\n',
                 'resolution = match\nrender = native 110 match\n', 'resolution = dynamic\nresolution_dynamic = 1\nrender = 1280x720 90 dynamic\n']:
        run(text, 'save')
        want = dict(line.split(' = ', 1) for line in text.splitlines())
        assert saved()['resolution'] == want['resolution'] and saved()['render'] == want['render'], (text, saved())
        count += 1
    print(f'{count} resolution cases passed')
