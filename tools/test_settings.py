"""Native settings regression checks; no game files or player settings are used."""
import os
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parent.parent
with tempfile.TemporaryDirectory() as directory:
    directory = Path(directory)
    exe = directory / ('settings-test.exe' if os.name == 'nt' else 'settings-test')
    subprocess.run(shlex.split(os.environ.get('CC', 'clang')) +
                   ['-std=gnu11', '-Iruntime', *(['-I' + os.environ['DEPS'] + '/include'] if os.environ.get('DEPS') else []), 'runtime/settings.c', 'runtime/cosmetic_colour.c', 'tools/test_settings.c', '-o', str(exe), '-lm'],
                   cwd=ROOT, check=True)
    cases = [(setting, {}, code) for setting, code in
             [('zh-CN', 'zh-Hans'), ('zh-TW', 'zh-Hant'), ('zh-Hans', 'zh-Hans'),
              ('zh-Hant', 'zh-Hant'), ('en-US', 'en-US'), ('ja', 'ja'), ('unknown', 'en-US')]]
    if sys.platform.startswith('linux'):
        for locale in ['zh_CN.UTF-8', 'zh_SG.UTF-8', 'zh-Hans', 'zh-Hans-HK', 'zh_Hans_CN', 'zh']:
            cases.append(('auto', {'LC_ALL': locale}, 'zh-Hans'))
        for locale in ['zh_TW.UTF-8', 'zh_HK.UTF-8', 'zh_MO.UTF-8', 'zh-HK', 'zh-MO',
                       'zh-Hant', 'zh-Hant-TW', 'zh_Hant_CN', 'zh_hant', 'zh_hk.UTF-8']:
            cases.append(('auto', {'LC_ALL': locale}, 'zh-Hant'))
        cases += [('auto', {'LC_MESSAGES': 'zh_HK.UTF-8', 'LANG': 'zh_CN.UTF-8'}, 'zh-Hant'),
                  ('auto', {'LANG': 'zh_MO.UTF-8'}, 'zh-Hant'),
                  ('auto', {'LC_ALL': 'zh_CN.UTF-8', 'LC_MESSAGES': 'zh_HK.UTF-8'}, 'zh-Hans'),
                  ('auto', {'LC_ALL': 'ja_JP.UTF-8'}, 'ja'), ('auto', {'LC_ALL': 'C'}, 'en-US')]
    count = 0
    for newline in ['\n', '\r\n']:
        for setting, locale, code in cases:
            for seed in ['Regression seed', '']:
                ini = directory / 'test.ini'
                lines = [f'language = {setting}', 'aspect = original', 'upscaler = bilinear',
                         'prompts = xbox', 'volume = 1.25', 'volume =', 'language =', f'rando_seed = {seed}']
                ini.write_bytes((newline.join(lines) + newline).encode())
                env = dict(os.environ, LARECOMP_SETTINGS=str(ini), LC_ALL='', LC_MESSAGES='', LANG='C')
                env.update(locale)
                subprocess.run([str(exe), code, seed], env=env, check=True, capture_output=True)
                saved = ini.read_text()
                expected = 'auto' if setting in ['auto', 'unknown'] else code
                assert f'language = {expected}\n' in saved
                assert f'rando_seed = {seed}\n' in saved
                count += 1
    # the upscaler's default follows the GPU until the player picks one (settings_resolve_defaults)
    for lines, mode in [(['upscaler = auto'], 'upscaler-auto'), (['volume = 1'], 'upscaler-auto'),
                        (['upscaler = fsr1'], 'upscaler-chosen'), (['upscaler = metalfx'], 'upscaler-chosen')]:
        ini = directory / 'test.ini'
        ini.write_text('\n'.join(lines) + '\n')
        subprocess.run([str(exe), mode], env=dict(os.environ, LARECOMP_SETTINGS=str(ini)), check=True, capture_output=True)
        if mode == 'upscaler-auto':
            assert 'upscaler = auto\n' in ini.read_text()
        count += 1
    # a Steam Deck's first start gets its own settings, once, and later ones keep the player's; a file from before that says
    # something about the picture is only asked about them. Another PC with the same GPU gets what it did
    ini = directory / 'test.ini'
    shipped = 'antialias = smaa\nresolution = 1.5x\nvideo_recommended = auto\n'
    for deck, mode, before in [('0', ['not-deck'], shipped), ('2', ['deck', 'lcd'], shipped), ('1', ['deck', 'ask'], 'resolution = auto\n'),
                               ('1', ['deck', 'first'], 'volume = 1\n'), ('1', ['deck', 'first'], shipped), ('1', ['deck', 'next'], None), ('1', ['deck', 'changed'], None),
                               ('1', ['deck-dock'], shipped), ('0', ['other-4k'], 'resolution = auto\nvideo_recommended = done\n')]:
        if before:
            ini.write_text(before)
        for more in [{}, {'LARECOMP_VIDEO_PROFILE': 'steam deck'}] if mode == ['other-4k'] else [{}]:  # (also with the Deck's profile)
            subprocess.run([str(exe), *mode], env=dict(os.environ, LARECOMP_SETTINGS=str(ini), LARECOMP_STEAM_DECK=deck, **more), check=True, capture_output=True)
        count += 1
    # ... with Dynamic resolution as well, saved on a TV and on its own screen
    ini.write_text(shipped)
    for w, h in [(3840, 2160), (1280, 800), (3840, 2160), (1920, 1080)]:
        subprocess.run([str(exe), 'deck-dynamic', str(w), str(h)], env=dict(os.environ, LARECOMP_SETTINGS=str(ini), LARECOMP_STEAM_DECK='1'),
                       check=True, capture_output=True)
        assert 'render = native auto dynamic\n' in ini.read_text() and 'resolution_dynamic = 1\n' in ini.read_text(), (w, h, ini.read_text())
        count += 1
    # its Output resolution goes with the display of each start, a TV's or its own, until the player picks one. The rest stays.
    # (render: the size as it is saved. "resolution" is for older versions, the nearest word they have)
    own, tv = '1280x800@90', '3840x2160@60'
    auto, small, whole = ('auto', 'native auto auto'), ('75%', '1280x720 100 75%'), ('match', 'native 100 match')
    for display, args, saved, before in [
            (tv, ['1280x720', '1'], auto, shipped), (own, ['native', '1'], auto, None), ('1920x1080@60', ['1280x720', '1', '1280x720'], small, None),
            (own, ['1280x720', '0'], small, None), (tv, ['1280x720', '1', 'native'], whole, None), (tv, ['native', '0', 'preset'], auto, None),
            (own, ['native', '1'], auto, None),
            (tv, ['1280x720', '1'], auto, 'volume = 1\n'), (own, ['native', '1'], auto, None),  # (nothing about the picture: a first start)
            (tv, ['1280x720', '0'], auto, 'resolution = auto\n'), (own, ['native', '0'], auto, None),  # (a file from before, unanswered)
            (tv, ['1x', '0', '1280x720'], small, 'resolution = 1x\nvideo_recommended = done\n'), (tv, ['1280x720', '0'], small, None),
            (tv, ['2x', '0'], ('2x', 'native 2x 2x'), 'resolution = 2x\nvideo_recommended = done\n')]:
        if before:
            ini.write_text(before)
        subprocess.run([str(exe), 'deck-screen', *args], env=dict(os.environ, LARECOMP_SETTINGS=str(ini), LARECOMP_STEAM_DECK='1',
                                                                  LARECOMP_VIDEO_DISPLAY=display), check=True, capture_output=True)
        assert f'\nresolution = {saved[0]}\nrender = {saved[1]}\n' in ini.read_text(), (display, args, ini.read_text())
        count += 1
    # likewise the resolution: Match display until the player picks one (also on integrated GPUs); a saved one is kept
    for lines, mode, saved in [(['resolution = auto'], 'res-auto', 'auto'), (['volume = 1'], 'res-auto', 'auto'),
                               (['resolution = match'], 'res-chosen', 'match'), (['resolution = 1x'], 'res-chosen', '1x'),
                               (['resolution = 75%'], 'res-chosen', '75%'), (['resolution = dynamic'], 'res-chosen', 'dynamic')]:
        ini = directory / 'test.ini'
        ini.write_text('\n'.join(lines) + '\n')
        env = dict(os.environ, LARECOMP_SETTINGS=str(ini))
        env.pop('LARECOMP_INTEGRATED', None)
        subprocess.run([str(exe), mode], env=env, check=True, capture_output=True)
        assert f'resolution = {saved}\n' in ini.read_text(), (lines, ini.read_text())
        count += 1
    # the recommended video settings: a file without a word about the picture is a first start (auto), one with it is asked
    # (none); the note in the game stays shown
    for lines, rec, saved in [([], 0, 'auto'), (['fullscreen = 0'], 0, 'auto'), (['fullscreen = 1'], 0, 'auto'),
                              (['fullscreen = 0', 'resolution = 1x'], 1, 'none'),
                              (['fps60 = 1'], 1, 'none'), (['video_recommended = none'], 1, 'none'),
                              (['resolution = 1x', 'video_recommended = auto'], 0, 'auto'), (['video_recommended = done'], 2, 'done')]:
        for note in (0, 1):
            ini = directory / 'test.ini'
            ini.write_text('\n'.join(lines + ['video_recommended_note = 1'] * note) + '\n')
            subprocess.run([str(exe), 'video', str(rec), str(note)], env=dict(os.environ, LARECOMP_SETTINGS=str(ini)), check=True,
                           capture_output=True)
            text = ini.read_text()
            assert f'video_recommended = {saved}\n' in text and text.count('video_recommended_note = 1\n') == note, (lines, note)
            count += 1
    # ... and what was taken for which display (video_recommended_for) comes back as it was, a damaged line doesn't
    for line, kept in [('1920x1080 0x0 60 High', True), ('3840x2160 1920x1080 165 Ultra 5', True), ('1920x1080', False), ('1920x1080 0x0 0 100 60 High', False), ('?', False)]:
        ini.write_text(f'fullscreen = 1\nfullscreen_from_play = 1\nvideo_recommended = done\nvideo_recommended_for = {line}\n')
        subprocess.run([str(exe), 'video', '2', '0'], env=dict(os.environ, LARECOMP_SETTINGS=str(ini)), check=True, capture_output=True)
        text = ini.read_text()
        assert (f'video_recommended_for = {line}\n' in text) == kept == ('video_recommended_for' in text) and 'fullscreen = 1\nfullscreen_from_play = 1\n' in text, line
        count += 1
    # Cosmetics colour rows (shared palette): older names map onto it, Custom is a hex value, unknown -> Default
    ini = directory / 'test.ini'
    ini.write_text('tunic = Yellow\nhearts = Pink\nhair = #12ab34\nshield = Sparkly\nskin = Random\n')
    subprocess.run([str(exe), 'colours'], env=dict(os.environ, LARECOMP_SETTINGS=str(ini)), check=True, capture_output=True)
    saved = ini.read_text()
    for line in ['tunic = Gold', 'hearts = Pink', 'hair = #12AB34', 'shield = Default', 'skin = Random']:
        assert line + '\n' in saved, (line, saved)
    count += 1
    # the Randomizer tab's New seed options: an older file without the key stays without it (the defaults)
    for lines, value in [(['rando_options = 50000-00004-20000-40G20-04000-0G11R', 'rando_seed = X'],
                          '50000-00004-20000-40G20-04000-0G11R'), (['rando_seed = X'], '')]:
        ini = directory / 'test.ini'
        ini.write_text('\n'.join(lines) + '\n')
        subprocess.run([str(exe), 'rando-options', value], env=dict(os.environ, LARECOMP_SETTINGS=str(ini)), check=True,
                       capture_output=True)
        saved = ini.read_text()
        assert (f'rando_options = {value}\n' in saved) if value else 'rando_options' not in saved, saved
        count += 1
    print(f'{count} parser, locale, upscaler / resolution default and roundtrip cases passed (LF/CRLF, empty/nonempty seeds)')
