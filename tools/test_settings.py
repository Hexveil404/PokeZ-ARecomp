"""Native settings regression checks; no game files or player settings are used."""
import os
from pathlib import Path
import re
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
    # how many people and Pokémon are shown at once: a file from before the option keeps what its distance brought, and that is
    # what the Graphics presets with that distance set too
    menu = (ROOT / 'runtime/ui/menu_video.h').read_text(encoding='utf-8')
    presets = [[int(n) for n in row.split(',')] for row in re.findall(r'^    \{([\d, ]+)\},  //', menu[menu.index('k_presets[] = {'):], flags=re.M)[:4]]
    assert [p[8] for p in presets] == [100, 100, 150, 200] and all(len(p) == 11 for p in presets), presets
    for lines, people in [('', 20), ('volume = 1\n', 20), ('people_limit = 35\n', 35), ('appear_distance = 300\npeople_limit = 20\n', 20),
                          ('people_limit = 40\nappear_distance = 100\n', 40), ('people_limit = 33\n', 20), ('people_limit = 45\n', 20),
                          ('people_limit = 0\n', 20), ('people_limit = 33\nappear_distance = 200\n', 20), ('appear_distance = 300\n', 40),
                          ('appear_distance = 250\n', 20), *((f'appear_distance = {p[8]}\n', p[10]) for p in presets)]:
        for deck in '01':
            ini = directory / 'test.ini'
            ini.write_text(lines)
            subprocess.run([str(exe), 'people', str(people)], env=dict(os.environ, LARECOMP_SETTINGS=str(ini), LARECOMP_STEAM_DECK=deck), check=True, capture_output=True)
            assert f'\npeople_limit = {people}\n' in ini.read_text(), (lines, people, ini.read_text())
            count += 1
    # Intel XeSS and its quality beside FSR's and DLSS's: a value out of range or no number is the default, none is too
    for line, taa, share in [('xess_render = 33', 5, 33), ('xess_render = 100', 5, 100), ('xess_render = 77', 5, 77), ('xess_render = 5', 5, 59),
                             ('xess_render = 200', 5, 59), ('xess_render = fast', 5, 59), ('volume = 1', 5, 59), ('volume = 1', 3, 59), ('volume = 1', 0, 59)]:
        name = {5: 'xess', 3: 'fsr3', 0: 'game'}[taa]
        ini = directory / 'test.ini'
        ini.write_text(f'temporal_aa = {name}\ntemporal_aa_render = 67\ndlss_render = 50\n{line}\n')
        subprocess.run([str(exe), 'upscaling', str(taa), str(share)], env=dict(os.environ, LARECOMP_SETTINGS=str(ini)), check=True, capture_output=True)
        saved = ini.read_text()
        for kept in [f'temporal_aa = {name}', 'temporal_aa_render = 67', 'dlss_render = 50', f'xess_render = {share}']:
            assert kept + '\n' in saved, (kept, saved)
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
    # Handheld from an older version goes back to auto once; written in later it stays
    for lines, value in [('operation_mode = handheld', 'auto'), ('operation_mode = docked', 'docked'), ('operation_mode = auto', 'auto'),
                         ('operation_mode = handheld\noperation_mode_reset = 1', 'handheld'),
                         ('operation_mode_reset = 1\noperation_mode = handheld', 'handheld')]:
        ini = directory / 'test.ini'
        ini.write_text(lines + '\n')
        for _ in range(2):  # (what was saved is read again)
            subprocess.run([str(exe), 'resave'], env=dict(os.environ, LARECOMP_SETTINGS=str(ini)), check=True, capture_output=True)
            assert f'operation_mode = {value}\n' in ini.read_text(), (lines, ini.read_text())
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
    for line, kept in [('1920x1080 60 High', True), ('3840x2160 165 Ultra 3', True), ('1920x1080', False), ('1920x1080 0x0 60 High', False), ('?', False)]:
        ini.write_text(f'fullscreen = 1\nfullscreen_from_play = 1\nvideo_recommended = done\nvideo_recommended_for = {line}\n')
        subprocess.run([str(exe), 'video', '2', '0'], env=dict(os.environ, LARECOMP_SETTINGS=str(ini)), check=True, capture_output=True)
        text = ini.read_text()
        assert (f'video_recommended_for = {line}\n' in text) == kept == ('video_recommended_for' in text) and 'fullscreen = 1\nfullscreen_from_play = 1\n' in text, line
        count += 1
    # HUD width: Auto by default; a 0 from before Auto (no marker) becomes Auto once, a 0 written since then stays
    cases = [('volume = 1', 'auto'), ('hud_width = auto', 'auto'), ('hud_width = 0', 'auto'), ('hud_width = 10', '10'),
             ('hud_width = 55', '55'), ('hud_width = 100', '100'), ('hud_width = 250', '100'), ('hud_width = -5', 'auto'),
             ('hud_width = wide', 'auto')]
    for marked, value in [('0', '0'), ('-5', '0'), ('auto', 'auto'), ('wide', 'auto'), ('30', '30')]:
        cases += [(f'hud_width = {marked}\nhud_width_reset = 1', value), (f'hud_width_reset = 1\nhud_width = {marked}', value)]
    for lines, value in cases:
        ini = directory / 'test.ini'
        ini.write_text(lines + '\n')
        for _ in range(2):  # (what was saved is read again)
            subprocess.run([str(exe), 'hud-width', '-1' if value == 'auto' else value, '1'],
                           env=dict(os.environ, LARECOMP_SETTINGS=str(ini)), check=True, capture_output=True)
            assert f'hud_width = {value}\n' in ini.read_text(), (lines, ini.read_text())
        count += 1
    # before 2.0.2, or with the version not known, an old 0 stays one, unmarked, and becomes Auto at the first 2.0.2
    ini = directory / 'test.ini'
    ini.write_text('hud_width = 0\n')
    for is_202, value in [('0', '0'), ('0', '0'), ('1', 'auto')]:
        subprocess.run([str(exe), 'hud-width', '-1' if value == 'auto' else value, is_202],
                       env=dict(os.environ, LARECOMP_SETTINGS=str(ini)), check=True, capture_output=True)
        assert f'hud_width = {value}\n' in ini.read_text() and ('hud_width_reset' in ini.read_text()) == (value == 'auto')
        count += 1
    for build, is_202 in [('b1f12fd919eae86a', '1'), ('7222e13ecf6adb32', '0'), ('8a1c86c437394b69', '0'),
                          ('0123456789abcdef', '0'), ('0', '0')]:
        out = subprocess.run([str(exe), 'build', build], check=True, capture_output=True, text=True).stdout
        assert out.strip() == is_202, (build, out)
        count += 1
    subprocess.run([str(exe), 'hud-width-for'], check=True, capture_output=True)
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
    # Underwater detail: Auto without a line or with one it doesn't know
    for line, level, saved in [('', 0, 'auto'), ('water_floor = auto', 0, 'auto'), ('water_floor = low', 1, 'low'), ('water_floor = high', 2, 'high'),
                               ('water_floor = full', 3, 'full'), ('water_floor = 7', 0, 'auto')]:
        ini = directory / 'test.ini'
        ini.write_text(line + '\n')
        subprocess.run([str(exe), 'floor', str(level)], env=dict(os.environ, LARECOMP_SETTINGS=str(ini)), check=True, capture_output=True)
        assert f'\nwater_floor = {saved}\n' in ini.read_text(), (line, ini.read_text())
        count += 1
    print(f'{count} parser, locale, upscaler / resolution default and roundtrip cases passed (LF/CRLF, empty/nonempty seeds)')
