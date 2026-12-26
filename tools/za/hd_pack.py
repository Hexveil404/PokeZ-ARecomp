# Pokémon Z-A HD texture pack, straight from your own game files (no playing through to dump them): the colour textures
# of the city, the characters and the UI and the UI's shapes and lettering, enlarged and stored block-compressed in
# DIR/<hash>.dds, which runtime/nvn/vulkan/textures.c draws in the game's texture's place (setting tex_hd / F1 >
# Textures: Original / HD). Normal maps, masks and tables keep the game's own: an upscaler's "detail" in those reads as
# lighting noise.
#
# Run through prompt_textures.py (the release's zaprompts), which has the game file reader and ooz:
#   python tools/za/prompt_textures.py --ooz <ooz.dll> --romfs <romfs.bin> --hdpack textures/hd/made [options below]
#   --count: only say what would be made. --only ui|world, --sample N, --lang eng: less than everything
# What is taken, and with which model, is in LOOKS and choose(). A run goes: read the whole game once (which textures
# are there, and what the materials use them for: ~1 min), then batch by batch decode, enlarge (realesrgan-ncnn-vulkan,
# any ncnn model folder), put the game's fine detail and colour back, encode (texconv; hd_encode.cpp where there is
# none: Linux, macOS). Each file is written under
# another name and renamed when whole, so a run can be stopped at any moment and the next one goes on from there: a
# file that is there and of the right size is done. The work folder never holds more than a batch and goes at the end.
# Progress (--progress FILE, one line, replaced whole): "<stage> <done> <total> <failed> <percent> [<seconds left>]",
# the stage scan, make, done or error (then <done> is the exit code, and with 3 <total> and <failed> are the MB needed
# and free). DIR/.made is there once a run finished: "<size of data.trpfs> <REVISION> <made> <failed> <what was asked
# for: all, ui, world, or part (--sample, --name)> <languages|-> <made with another model than wanted>"; DIR/.models
# says which model made each file (the last line of a texture counts; --redo makes those of another model anew);
# DIR/.recipe marks the folder as this program's; DIR.lock is held while a run is at it. Exit code: 0 everything made, 2
# finished but some textures failed (the log names them; never most of them), 3 not enough free space, 4 a tool is
# missing, 5 the upscaler makes no or wrong pictures here, 6 the encoder doesn't work, 7 DIR holds textures that were
# not made here, 8 the upscaler can't write to a folder with this name, 9 another run is making DIR, 1 anything else.
import argparse, collections, concurrent.futures, contextlib, ctypes, errno, io, json, os, re, shutil, struct, subprocess, sys, threading, time, zlib
import numpy as np
from PIL import Image, ImageFilter

import lod_mod, trinity

REVISION = 'hd2'  # (what this file makes of the same texture: see Maker.recipe)
HERE = os.path.dirname(os.path.abspath(__file__))


def log(*a):  # (into a file it is written in Windows' code page: a folder's name that isn't in it ended the run here)
    e = getattr(sys.stdout, 'encoding', None) or 'utf-8'
    print(' '.join(map(str, a)).encode(e, 'backslashreplace').decode(e), flush=True)



# How each kind of picture is made. model: an ncnn model in --models (None: crisp() below, no model), which enlarges x
# times; keep: the pack's size over the game's; detail: how much of the fine grain the model smoothed away is put back
# (asphalt, stone and fabric: it takes grain for noise); mips: 'game' = the game's own texture and its levels below the
# new one, 'make' = made here, None = none; top: textures with a side longer than this keep the game's.
#   Sizes: the UI is laid out for 1920 x 1080 and drawn at the output's size, nearly all of it one to one (a tips
#   picture of 812 px is 812 px wide at 1080p) or smaller (a 160 px portrait: 130 px in the menu, about 70 in the
#   HUD). So 2x is one texel a pixel on a 4K screen, and a 4x level would never be drawn.
#   Mips: the UI's samplers take the nearest level when there is one, and the game has none. Pictures drawn one to one
#   get none either: at 1440p the smaller level would be taken, which is the game's own sharpness again. The icons,
#   drawn at half their size and less, do.
#   Models, measured on the game's textures made half their size, enlarged and compared with the originals (RMS of 255;
#   plain bilinear, what the sampler does, for scale) and looked at side by side: characters 3.5 animevideov3, 4.0
#   x4plus, 5.5 x4plus-anime (3.7); icons 7.0, 6.5, 7.5 (7.7); pictures 4.5, 5.3, 6.1 (5.8); city 8.0, 9.2, 11.3 (8.2).
#   By that number alone no model would be used: crisp() below, which invents nothing, is nearer on every kind (2.4, 5.5,
#   3.9, 6.6). The models are there for how it looks: lines and grain that a careful resize leaves soft.
#   On drawn art the first looks as sharp as the second, in a tenth of the time, and leaves the lines their colour. Soil,
#   stone and plaster only get grain from the x4 models; x4plus-anime turns them into cracks and small windows into
#   letters.
#   The city's is not the upscaler's own: 4xNomosWebPhoto_esrgan, by Philip Hofmann, CC BY 4.0
#   (https://github.com/Phhofm/models, trained on photographs). Side by side on 16 of the city's textures it keeps
#   gravel, wood and stone as they are, where x4plus smears gravel and weaves a pattern into plain walls. Only the
#   atlases of the far buildings ("clod" in their names: many small pictures on one) come out cleaner with x4plus.
#   Its file goes with the upscaler's models; without it (or where it doesn't run) the city is made with x4plus.
NOMOS, PLUS = '4xNomosWebPhoto_esrgan_fp16', 'realesrgan-x4plus'
Look = collections.namedtuple('Look', 'model x keep detail mips top')
LOOKS = {
    'city': Look(NOMOS, 4, 2, 1.0, 'game', 1024),                        # buildings, ground, props, sky
    'far': Look(PLUS, 4, 2, 1.0, 'game', 1024),                          # the far buildings' atlases
    'character': Look('realesr-animevideov3', 2, 2, 0.0, 'game', 1024),  # people, clothing, Pokémon
    'icon': Look('realesr-animevideov3', 2, 2, 0.0, 'make', 2048),       # portraits, items, clothing pictures
    'picture': Look('realesr-animevideov3', 2, 2, 0.0, None, 2048),      # the UI's other pictures, coloured lettering
    'shape': Look(None, 1, 2, 0.0, None, 2048),                          # its one and two channel shapes and lettering
}
UI = ('icon', 'picture', 'shape')
ORDER = ('icon', 'shape', 'picture', 'character', 'far', 'city')
LEAST = 16  # (runtime/nvn/vulkan/textures.c hd_candidate takes none smaller)
# (time per texel, encoding and all, and per texture, in texels of the slowest: from 250 textures timed on an RTX 4070)
COST = {None: 0.03, NOMOS: 1.0, PLUS: 1.0, 'realesrgan-x4plus-anime': 0.5, 'realesr-animevideov3': 0.12}
COST_EACH = 6000

# NX texture formats (high byte) -> (block width, bytes per block, DXGI format, its sRGB one)
FMT = {0x1a: (4, 8, 71, 72), 0x1c: (4, 16, 77, 78), 0x20: (4, 16, 98, 99), 0x0b: (1, 4, 28, 29), 0x1d: (4, 8, 80, 80),
       0x1e: (4, 16, 83, 83)}
COLOUR, SHAPES = (0x1a, 0x1c, 0x20, 0x0b), (0x1d, 0x1e)
DXGI_NAME = {71: 'BC1_UNORM', 72: 'BC1_UNORM_SRGB', 77: 'BC3_UNORM', 78: 'BC3_UNORM_SRGB', 80: 'BC4_UNORM',
             83: 'BC5_UNORM', 98: 'BC7_UNORM', 99: 'BC7_UNORM_SRGB'}
RGBA, WHITE_R, GREY_R, GREY_RA = b'\2\3\4\5', b'\1\1\1\2', b'\2\2\2\1', b'\2\2\2\3'  # (Tex.order)

# The materials' texture slots that hold colour. Every other one is data: normals, packed roughness / metal / occlusion,
# masks, light, tables (ColorTableMap: a few pixels of palette)
COLOUR_SLOTS = {'BaseColorMap', 'BaseColorMap1', 'EmissionColorMap', 'AlbedoColorMap', 'LowerEyelidColorMap',
                'UpperEyelidColorMap', 'MoonColorMap'}
COLOUR_NAME = re.compile(r'_(alb|emv|emi|emm)$', re.I)
LANG = re.compile(r'(?:_(jpn|eng|fre|ger|ita|spa|ltm|kor|sch|tch)\.arc\.trpak$)|(?:tga_(jpn|eng|fre|ger|ita|spa|ltm|kor|sch|tch))')


class Stop(Exception):  # the whole run ends: (exit code, why)
    pass


# ------------------------------------------------------------------ the native helper (hash, deswizzle)
def native():
    """hd_native: the release has it built, in zaprompts/_internal; from the sources it is built here, in build/"""
    name = 'hd_native.dll' if os.name == 'nt' else 'hd_native.so'
    path = os.path.join(getattr(sys, '_MEIPASS', HERE), name)
    if not os.path.exists(path):
        top = os.path.normpath(os.path.join(HERE, '..', '..'))
        src = [os.path.join(HERE, 'hd_native.c'), os.path.join(top, 'runtime', 'nvn', 'tex_hash.h')]
        path = os.path.join(top, 'build', 'hd', name)
        if not os.path.exists(path) or os.path.getmtime(path) < max(os.path.getmtime(p) for p in src):
            os.makedirs(os.path.dirname(path), exist_ok=True)
            cc = os.environ.get('CC') or shutil.which('gcc') or shutil.which('clang')
            if not cc: raise Stop(4, 'no C compiler to build hd_native')
            subprocess.check_call([cc, '-O2', '-shared'] + ([] if os.name == 'nt' else ['-fPIC']) + ['-o', path, src[0]])
    nat = ctypes.CDLL(os.path.abspath(path))
    # (the file names: the runtime's texture hash - the previous one with LARECOMP_TEX_FASTHASH=0, as the runtime)
    nat.name = nat.hash_full if os.environ.get('LARECOMP_TEX_FASTHASH', '1') == '0' else nat.pack_hash
    nat.name.restype = ctypes.c_uint64
    nat.name.argtypes = [ctypes.c_char_p, ctypes.c_uint64]
    nat.deswizzle.argtypes = [ctypes.c_char_p, ctypes.c_uint64, ctypes.c_char_p, ctypes.c_uint32, ctypes.c_uint32, ctypes.c_uint32]
    return nat


def encoder():
    """hd_encode: texconv's part where there is no texconv (hd_encode.cpp); found and built as native()'s"""
    path = os.path.join(getattr(sys, '_MEIPASS', HERE), 'hd_encode')
    if os.path.exists(path): return path
    top = os.path.normpath(os.path.join(HERE, '..', '..'))
    lib = os.path.join(top, 'third_party', 'bc7enc')
    src = [os.path.join(HERE, 'hd_encode.cpp'), os.path.join(lib, 'bc7enc.cpp'), os.path.join(lib, 'rgbcx.cpp')]
    path = os.path.join(top, 'build', 'hd', 'hd_encode')
    if all(map(os.path.exists, src)) and (not os.path.exists(path) or os.path.getmtime(path) < max(map(os.path.getmtime, src))):
        os.makedirs(os.path.dirname(path), exist_ok=True)
        cc = os.environ.get('CXX') or shutil.which('g++') or shutil.which('clang++')
        if not cc: raise Stop(4, 'no C++ compiler to build hd_encode')
        subprocess.check_call([*cc.split(), '-std=c++17', '-O2', '-pthread', '-o', path, *src])
    return path


def levels(nat, t):
    """every mip level of a texture as rows of blocks, the way a .dds holds them"""
    bw, bpb, _, _ = FMT[t.fmt >> 8]
    off, out = 0, []
    for i in range(t.mips):
        wb, hb = (max(t.w >> i, 1) + bw - 1) // bw, (max(t.h >> i, 1) + bw - 1) // bw
        bh = t.bh
        while bh > 0 and (8 << (bh - 1)) >= hb: bh -= 1  # (a level lower than its blocks: runtime tegra_level)
        size = (wb * bpb + 63) // 64 * 512 * (1 << bh) * ((hb + (8 << bh) - 1) // (8 << bh))
        part, lin = t.data[off:off + size], ctypes.create_string_buffer(wb * bpb * hb)
        if len(part) < size: break
        nat.deswizzle(part, len(part), lin, wb * bpb, hb, bh)
        out.append(lin.raw)
        off += size
    return out


# ------------------------------------------------------------------ .dds files
MARK = b'ZA Recomp HD pack'  # (in the unused bytes of each header here: made_by())


def dds_header(w, h, dxgi, n, top, mark=b''):
    return struct.pack('<4s7I44s', b'DDS ', 124, 0xA1007 if dxgi not in (28, 29) else 0x2100F, h, w, top, 0, n, mark) + \
        struct.pack('<2I4s5I', 32, 4, b'DX10', 0, 0, 0, 0, 0) + \
        struct.pack('<5I', 0x1000 | (0x400008 if n > 1 else 0), 0, 0, 0, 0) + struct.pack('<5I', dxgi, 3, 0, 1, 0)


def dds_size(w, h, dxgi, n):
    if dxgi in (28, 29): return w * h * 4
    return sum((max(w >> i, 1) + 3) // 4 * ((max(h >> i, 1) + 3) // 4) for i in range(n)) * (8 if dxgi in (71, 72, 80) else 16)


def dds_info(path):
    """(width, height, DXGI format, levels) of a whole .dds file; None: not there, cut or something else"""
    try:
        with open(path, 'rb') as f: d = f.read(148)
        if len(d) < 148 or d[:4] != b'DDS ' or d[84:88] != b'DX10': return None
        h, w = struct.unpack_from('<2I', d, 12)
        n, dxgi = struct.unpack_from('<I', d, 28)[0] or 1, struct.unpack_from('<I', d, 128)[0]
        return (w, h, dxgi, n) if n < 16 and os.path.getsize(path) == 148 + dds_size(w, h, dxgi, n) else None
    except OSError:
        return None


def made_by(path):
    """'ours', 'older' (without the mark, but with the header this file wrote before there was one: older() says if it is
    ours) or None. A player's own texture can be in the pack's folder, under the same name: only ours are replaced or
    deleted, and what is in doubt stays. runtime/ui/hdpack_files.h says more, and has to agree"""
    try:
        with open(path, 'rb') as f: d = f.read(148)
    except OSError: return None
    if not d.strip(b'\0'): return 'ours'  # (nothing in it: the power went off while it was written)
    if len(d) < 148 or d[:4] != b'DDS ': return None
    if d[32:].startswith(MARK): return 'ours'
    (h, w), n, dxgi = struct.unpack_from('<2I', d, 12), *struct.unpack_from('<I', d, 28), *struct.unpack_from('<I', d, 128)
    return 'older' if dxgi in DXGI_NAME and d == dds_header(w, h, dxgi, n, dds_size(w, h, dxgi, 1) & 0xffffffff) else None


def older(folder):
    """{hash: time} of the files without the mark that are ours all the same: made between .recipe and .made or .models.
    Written down (.older) the first time, before this run changes those three"""
    path = os.path.join(folder, '.older')
    def when(f):
        try: return os.stat(os.path.join(folder, f)).st_mtime
        except OSError: return None
    if os.path.exists(path):
        with open(path, encoding='ascii', errors='replace') as f: return {l.split()[0]: int(l.split()[1]) for l in f if re.fullmatch(r'[0-9a-f]{16} \d+\n', l)}
    first, last, got = when('.recipe'), max(filter(None, map(when, ('.made', '.models'))), default=None), {}
    for f in os.listdir(folder) if first and last else ():
        t = when(f) if re.fullmatch(r'[0-9a-f]{16}\.dds', f) else None
        if t and first - 60 <= t <= last + 60 and made_by(os.path.join(folder, f)) == 'older': got[f[:16]] = int(t)
    with open(path + '.part', 'w', encoding='ascii', newline='\n') as f: f.writelines(f'{h} {t}\n' for h, t in sorted(got.items()))
    os.replace(path + '.part', path)
    return got


def fresh(path):
    """an empty folder of this name, or of one like it while another program (an antivirus) holds a file in the old one"""
    for i in range(1000):
        p = f'{path}{i or ""}'
        shutil.rmtree(p, ignore_errors=True)
        try: os.makedirs(p); return p
        except (FileExistsError, PermissionError) as e: why = e
    raise why


def decode(fmt, w, h, raw):
    """a level's blocks -> its texels, h x w x 4 (BC4: h x w x 1, BC5: h x w x 2)"""
    kind = fmt >> 8
    if kind == 0x0b: return np.frombuffer(raw, np.uint8).reshape(h, w, 4)
    dxgi = FMT[kind][2]
    a = np.asarray(Image.open(io.BytesIO(dds_header(w, h, dxgi, 1, len(raw)) + raw)))
    return a.reshape(h, w, -1)[..., :2] if kind == 0x1e else a.reshape(h, w, -1)


# ------------------------------------------------------------------ what is in the game
Pic = collections.namedtuple('Pic', 'hash name fmt w h mips order pack where nth')  # (where, nth: how read() finds it)


class Use:  # what the materials do with a texture (by its name)
    def __init__(s): s.slots, s.wrap, s.opaque, s.cut = set(), [set(), set()], False, False


def materials(d, uses):
    """a material file (.trmtr, flatbuffers): each material's name, shaders [name, [option, value]], textures [slot,
    file, index] and samplers (a texture's: the one of the same index; fields 9 and 10 how u and v go on past the edge, in
    NVN's numbers: 1 repeat, 6 mirrored repeat, 0 and 7 clamp), field 15 how it blends"""
    fb = trinity.FB(d)

    def string(f):
        o = f + fb.u32(f)
        return bytes(d[o + 4:o + 4 + fb.u32(o)]).decode('latin1')

    def tables(t, k):
        if len(t) <= k or t[k] is None: return []
        n, p = fb.vec(t[k])
        if n > 4096: raise ValueError
        return [fb.table(p + 4 * i + fb.u32(p + 4 * i)) for i in range(n)]
    found = []
    for m in tables(fb.table(fb.u32(0)), 1):
        opts = {}
        for sh in tables(m, 1):
            for o in tables(sh, 1):
                if len(o) > 1 and o[0] and o[1]: opts[string(o[0])] = string(o[1])
        blend = string(m[15]) if len(m) > 15 and m[15] else 'Opaque'
        samplers = tables(m, 3)
        for i, tx in enumerate(tables(m, 2)):
            slot, path = string(tx[0]), string(tx[1])
            if not path.endswith('.bntx'): raise ValueError
            s = samplers[i] if i < len(samplers) else None
            found.append((re.split(r'[/\\]', path)[-1][:-5], slot, blend == 'Opaque' and opts.get('EnableAlphaTest') != 'True',
                          [fb.u32(s[k]) if len(s) > k and s[k] else 0 for k in (9, 10)] if s else [0, 0]))
    for name, slot, opaque, wrap in found:
        u = uses.setdefault(name, Use())
        u.slots.add(slot)
        if slot not in COLOUR_SLOTS: continue
        if opaque: u.opaque = True
        else: u.cut = True
        for k in (0, 1): u.wrap[k].add(wrap[k])


def textures_in(d, where=None):
    """[(nth, Tex)] of a BNTX file, or of the BNTX files in a SARC archive (the UI's). A damaged one (a mod's, cut off
    in a download) ended the whole run: it has none, and is named"""
    try: return list(_textures_in(d))
    except Exception as e:  # (whatever reading it stumbles over: struct, index, memory...)
        log(f'left out, damaged ({type(e).__name__}): {where}')
        return []


def _textures_in(d):
    files = [d] if d[:4] == b'BNTX' else [f for _, f in trinity.sarc_files(d) if f[:4] == b'BNTX'] if d[:4] == b'SARC' else []
    n = 0
    for f in files:
        for t in trinity.bntx_textures(f):
            yield n, t
            n += 1


class Game:
    """the packs of data.trpfs, then the mods' loose files: (where, pack name, bytes) of each file"""
    def __init__(s, trpfs, trpfd, unpack, mods=None):
        s.m, s.unpack, s.mods = trpfs, unpack, mods
        names, hashes = lod_mod.pack_names(trpfd), lod_mod.pack_hashes(trpfs)
        s.names = [names.get(h, '') for h in hashes]
        s.size = len(trpfs)

    def files(s, only=None):
        packs = None if only is None else {w[0] for w in only if w[0] >= 0}
        # (over 64 MB: the end credits' background, 20 archives)
        for pi, fh, d in lod_mod.pack_files(s.m, s.unpack, 64 << 20, packs):
            if only is None or (pi, fh) in only: yield (pi, fh), s.names[pi], d
        for root, _, names in os.walk(s.mods) if s.mods and os.path.isdir(s.mods) else ():
            for nm in names:
                p = os.path.join(root, nm)
                if only is not None and (-1, p) not in only: continue
                try:
                    with open(p, 'rb') as f: d = f.read()
                except OSError as e: log(f'left out: {e}'); continue
                if d[:4] in (b'BNTX', b'SARC'): yield (-1, p), p.replace('\\', '/'), d


def kind(pack, fmt, sarc):
    """which of LOOKS a texture is, from the pack it is in"""
    p = pack.replace('arc/', '')
    ui = sarc or p.startswith('uitex') or '/uitex/' in p
    if fmt >> 8 in SHAPES: return 'shape' if ui else None
    if ui: return 'icon' if re.search(r'uitex/?(icon|poke|chara|logo|hud_shopping|photomode)', p) else 'picture'
    if re.match(r'ik_pokemondata.*icon', p) or re.search(r'/icon/pm\d', p): return 'icon'
    return 'character' if re.match(r'ik_(chara|pokemon)', p) or '/ik_chara/' in p or '/ik_pokemon/' in p else 'city'


def choose(pic, cls, use, looks=LOOKS):
    """None: taken, else why not"""
    top = looks[cls].top if cls else 1024
    if not cls or pic.fmt >> 8 not in FMT: return 'format'
    if max(pic.w, pic.h) > top: return 'too big'
    if min(pic.w, pic.h) < LEAST: return 'too small'
    # (another order: channels used one by one - the pokédex backgrounds' masks, distortion maps)
    if pic.order not in ({0x1d: (WHITE_R, GREY_R), 0x1e: (GREY_RA,)}.get(pic.fmt >> 8, (RGBA,))): return 'channels'
    if cls in UI: return None
    # The city's and the characters': what a material uses it for. Its colour textures are sRGB; a linear one in a
    # colour slot is a mask that slot's shader reads (BaseColorMap1's _ggg, _g), but for the moon
    named, srgb = bool(COLOUR_NAME.search(pic.name)), pic.fmt & 0xFF == 6
    if use:
        if not use.slots & COLOUR_SLOTS: return 'data (material)'
        if not srgb and not named and 'MoonColorMap' not in use.slots: return 'data (not sRGB)'
        if not use.slots <= COLOUR_SLOTS and not named: return 'data (material)'
        return None
    return None if named and srgb else 'data or unused (name)'


def scan(game, nat, tell):
    """(pictures: hash -> (Pic, class, languages), uses: name -> Use); one per hash, as the runtime looks them up"""
    pics, uses, seen = {}, {}, 0
    total = len(game.names) or 1
    for where, pack, d in game.files():
        if where[0] >= 0 and where[0] - seen >= 500: seen = where[0]; tell(seen, total)
        if d[:4] not in (b'BNTX', b'SARC'):
            if b'.bntx' in d and len(d) < 4 << 20:
                try: materials(d, uses)
                except (struct.error, IndexError, ValueError, TypeError): pass  # (another kind of file)
            continue
        lang = LANG.search(pack)
        lang = lang and (lang[1] or lang[2])
        for n, t in textures_in(d, pack or where):
            if t.layers != 1 or t.depth != 1: continue
            h = nat.name(t.data, len(t.data))
            cls = kind(pack, t.fmt, d[:4] == b'SARC')
            if cls == 'city' and 'clod' in t.name: cls = 'far'
            had = pics.get(h)
            if had:
                if had[2]: had[2].add(lang) if lang else had[2].clear()
                if had[1] or not cls: continue
            pics[h] = (Pic(h, t.name.split('^')[0], t.fmt, t.w, t.h, t.mips, bytes(t.order), pack, where, n), cls,
                       had[2] if had else {lang} if lang else set())
    return pics, uses


# ------------------------------------------------------------------ enlarging
def resize(a, w, h, how=Image.LANCZOS):
    """each channel on its own: Pillow's RGBA resize goes through colour times alpha and back, which made the colour
    under alpha 0 black - the lift, drawn by an opaque material from a texture that is 96% alpha 0, was a black box"""
    if a.ndim == 2: return np.asarray(Image.fromarray(a).resize((w, h), how))
    return np.dstack([np.asarray(Image.fromarray(np.ascontiguousarray(a[..., i])).resize((w, h), how)) for i in range(a.shape[2])])


def spread(rgb, keep):
    """rgb where keep, and around it the nearest kept colours, smoothed (a pyramid of averages, filled from the coarse
    end): the empty part of a cut-out, black in the files, would otherwise be enlarged into a dark rim"""
    if keep.all() or not keep.any(): return rgb
    c, w = [np.where(keep[..., None], rgb, 0).astype(np.float32)], [keep.astype(np.float32)]
    while max(w[-1].shape) > 1:
        h2, w2 = (w[-1].shape[0] + 1) // 2, (w[-1].shape[1] + 1) // 2
        pad = lambda x: np.pad(x, [(0, h2 * 2 - x.shape[0]), (0, w2 * 2 - x.shape[1])] + [(0, 0)] * (x.ndim - 2))
        c.append(pad(c[-1]).reshape(h2, 2, w2, 2, 3).sum((1, 3)))
        w.append(pad(w[-1]).reshape(h2, 2, w2, 2).sum((1, 3)))
        s = np.maximum(w[-1], 1)
        c[-1], w[-1] = c[-1] / s[..., None], np.minimum(w[-1], 1)
    fill = c[-1]
    for lv in range(len(c) - 2, -1, -1):
        h, k = w[lv].shape
        up = np.dstack([np.asarray(Image.fromarray(fill[..., i]).resize((k, h), Image.BILINEAR)) for i in range(3)])
        fill = np.where(w[lv][..., None] > 0, c[lv], up)
    return np.clip(fill + 0.5, 0, 255).astype(np.uint8)


def crisp(a, s):
    """One channel (a shape, lettering, an alpha) s times larger with its edges as sharp as the game's: bicubic, then,
    where the texels around go from one level to another within a texel or so, that step made steeper, never past the
    levels on its two sides. Soft glows and gradients (whose range keeps growing further out) stay bicubic. No model:
    measured as LOOKS' on 149 shapes this is closest, 7.7 (the sampler's bilinear 11.3, animevideov3 8.0, x4plus 10.2),
    worse than bilinear on 1 of them where the models are on 43 and 51: they make thin glowing lines solid."""
    h, w = a.shape
    big = lambda x, how: np.asarray(Image.fromarray(x.astype(np.float32)).resize((w * s, h * s), how))
    im = Image.fromarray(np.pad(a, 2, 'edge'))
    near = lambda f, k: big(np.asarray(im.filter(f(k)))[2:-2, 2:-2], Image.BILINEAR)
    lo, hi, lo2, hi2 = near(ImageFilter.MinFilter, 3), near(ImageFilter.MaxFilter, 3), near(ImageFilter.MinFilter, 5), near(ImageFilter.MaxFilter, 5)
    up = np.clip(big(a, Image.BICUBIC), lo, hi)  # (bicubic overshoots beside a step: a faint rim)
    r, r2 = hi - lo, np.maximum(hi2 - lo2, 1)
    edge = np.clip(((2 * r - r2) / r2 - 0.25) * 2, 0, 1)
    edge = edge * edge * (3 - 2 * edge)
    t = np.clip(((up - lo) / np.maximum(r, 1) - 0.5) * 1.8 + 0.5, 0, 1)
    return np.clip(up + (lo + t * r - up) * edge + 0.5, 0, 255).astype(np.uint8)


def unlike(big, small):
    """is an enlarged picture another one altogether? (some GPUs' half floats: black or noise, in a file that looks whole)"""
    return np.abs(resize(big, small.shape[1], small.shape[0], Image.BOX).astype(np.int16) - small).mean() > 40


PAD = 16  # texels put around a tiling texture before it is enlarged, and cut off after


def tiles(a, axis):
    """do a's two opposite edges go on into each other, no worse than its rows do? (Repeat is also what the materials
    say for the textures that never do: two of three in the city. Around those the other side's colours would bleed in)"""
    a = np.moveaxis(a.astype(np.float32), axis, 0)
    return float(np.abs(a[0] - a[-1]).mean()) < 2 * float(np.abs(np.diff(a, axis=0)).mean()) + 1


def around(a, pads):
    """a with PAD texels of what the game's sampler shows past each edge: enlarged as if it ended there, a tiling
    texture shows its seams"""
    for axis, mode in enumerate(pads):  # (0 up and down, 1 left and right)
        if mode: a = np.pad(a, [(PAD, PAD) if k == axis else (0, 0) for k in range(a.ndim)], mode)
    return a


class Job:
    """a texture's texels on their way: colour (padded, holes filled) and alpha, or a shape's channels"""
    def __init__(s, pic, cls, use, tex, nat):
        s.pic, s.cls = pic, cls
        s.levels = levels(nat, tex)
        if not s.levels: raise ValueError('its data is shorter than its size')
        a = decode(pic.fmt, pic.w, pic.h, s.levels[0])
        s.flat = float(a.reshape(-1, a.shape[2]).std(0).max()) < 1  # (one colour: nothing to gain)
        s.pads = [None, None]
        s.holes = False
        if cls == 'shape':
            # (two channels: grey and alpha)
            s.shape = [a[..., 0]] if a.shape[2] == 1 else [spread(np.repeat(a[..., :1], 3, 2), a[..., 1] >= 8)[..., 0], a[..., 1]]
            return
        rgb, s.alpha = a[..., :3], a[..., 3]
        s.holes = bool(s.alpha.min() < 255)
        gone = s.alpha < 8
        if gone.any() and not gone.all():
            # An opaque material draws the colour under alpha 0: it stays as it is. Under a cut-out (alpha tested or
            # blended) it is never seen, but the enlarged edge would mix it in. No material known: as a cut-out when
            # there is nothing in it.
            if cls in UI or (use and use.cut and not use.opaque) or \
                    (not (use and (use.cut or use.opaque)) and rgb[gone].std(0).max() < 1): rgb = spread(rgb, ~gone)
        if use and cls not in UI:
            s.pads = ['wrap' if 1 in m and tiles(a, axis) else 'symmetric' if 6 in m else None
                      for axis, m in ((0, use.wrap[1]), (1, use.wrap[0]))]
        s.rgb, s.alpha = around(rgb, s.pads), around(s.alpha, s.pads)

    def finish(s, look, path=None):
        """the pack's texels (RGBA, 8 bits), from the model's picture of the colour in path"""
        k, w, h = look.keep, s.pic.w, s.pic.h
        if s.cls == 'shape':
            out = np.zeros((h * k, w * k, 4), np.uint8)
            out[..., 3] = 255
            for i, c in enumerate(s.shape): out[..., i] = crisp(c, k)
            return out
        H, W = s.alpha.shape
        lz = resize(s.rgb, W * k, H * k)
        if path is None: ai = np.dstack([crisp(s.rgb[..., i], k) for i in range(3)])
        else:
            with Image.open(path) as im: ai = np.asarray(im.convert('RGB'))
            if ai.shape != (H * look.x, W * look.x, 3): raise ValueError('the model\'s picture is %d x %d' % (ai.shape[1], ai.shape[0]))
            if look.x != k: ai = resize(ai, W * k, H * k)
            if unlike(ai, s.rgb): raise ValueError('the model\'s picture is nothing like the texture')
        blur = lambda a, r: np.asarray(Image.fromarray(a).filter(ImageFilter.GaussianBlur(r)), np.float32)
        out = ai.astype(np.float32)
        # The model shifts colours a little, area by area; the game's own texture comes back at a distance (the levels
        # below), so the two must agree: the broad colour is the original's
        out += blur(lz, 4 * k) - blur(ai, 4 * k)
        if look.detail:
            fine, had = lz.astype(np.float32) - blur(lz, 1.5), ai.astype(np.float32) - blur(ai, 1.5)
            out += min(max(1 - had.std() / max(fine.std(), 1e-3), 0), 1) * look.detail * fine
        # Alpha: the original's (a cut-out's outline is where it crosses the material's threshold, which smooth is
        # enough for; the UI blends it, so it is seen: sharp)
        al = np.full(lz.shape[:2], 255, np.uint8) if not s.holes else crisp(s.alpha, k) if s.cls in UI else resize(s.alpha, W * k, H * k)
        out = np.dstack([np.clip(out + 0.5, 0, 255).astype(np.uint8), al])
        y, x = (PAD * k if p else 0 for p in s.pads)
        return out[y:y + h * k, x:x + w * k]


def plan(pic, look, holes=False):
    """(DXGI format, levels, 'game' when the levels below the top are the game's own blocks) of the pack's texture"""
    fam, srgb = pic.fmt >> 8, pic.fmt & 0xFF == 6
    full = max(pic.w, pic.h).bit_length() + look.keep.bit_length() - 1
    # The game's format, so that its own levels go in as they are. A city texture's BC1 stays BC1, half BC7's size: that
    # costs 2.7 of 255 (RMS; BC7 0.8) where enlarging it changed 6.7. Not with holes (one bit of alpha, and the enlarged
    # edge is smooth), nor uncompressed. The UI's pictures, seen texel for pixel (BC1 4.6, BC7 2.1): BC7
    to = 0x20 if fam == 0x0b or (fam == 0x1a and holes) or (fam in COLOUR and look.mips != 'game') else fam
    dxgi = FMT[to][3 if srgb else 2]
    if look.mips == 'game' and to == fam and look.keep == 2: return dxgi, 1 + pic.mips, 'game'
    return dxgi, full if look.mips == 'make' or (look.mips == 'game' and pic.mips > 1) else 1, 'made'


# ------------------------------------------------------------------ the tools
def outside():
    """the environment for a program that isn't ours. PyInstaller has LD_LIBRARY_PATH point at the libraries that came with
    zaprompts, and keeps the player's own in _ORIG: with our older libstdc++ the system's Vulkan driver may not load, and the
    upscaler finds no graphics card"""
    env = dict(os.environ)
    if getattr(sys, 'frozen', False) and os.name != 'nt':
        own = env.pop('LD_LIBRARY_PATH_ORIG', None)
        env.pop('LD_LIBRARY_PATH', None)
        if own is not None: env['LD_LIBRARY_PATH'] = own
    return env


class Tools:
    """realesrgan-ncnn-vulkan and, on Windows, texconv (DirectXTex) in --tools; elsewhere our own hd_encode"""
    def __init__(s, folder, models=None, gpu=None):
        exe = '.exe' if os.name == 'nt' else ''
        s.up = [os.path.join(folder, 'realesrgan', 'realesrgan-ncnn-vulkan' + exe)]
        s.enc = [os.path.join(folder, 'texconv.exe') if os.name == 'nt' else encoder()]
        s.models, s.gpu = models or os.path.join(folder, 'realesrgan', 'models'), gpu
        s.log = None

    def has(s, look):
        """is the look's model there? (realesr-animevideov3's own rule: a file per scale)"""
        if look.model == NOMOS: s.param()
        return any(all(os.path.exists(os.path.join(s.models, n + e)) for e in ('.param', '.bin'))
                   for n in (look.model, f'{look.model}-x{look.x}'))

    def param(s):
        """NOMOS comes as its weights alone (.bin). The network is x4plus's, and so is the file that describes it: its
        author's own says a clip at the last layer that this upscaler's ncnn doesn't know, and crashes it"""
        a, b = (os.path.join(s.models, n + '.param') for n in (PLUS, NOMOS))
        if os.path.exists(a) and os.path.exists(b[:-6] + '.bin') and not os.path.exists(b):
            try: shutil.copyfile(a, b)
            except OSError as e: log(e)

    def check(s, looks):
        for p in (s.up[-1], s.enc[-1]):
            if not os.path.exists(p): raise Stop(4, f'{p} is missing')
        for lk in looks:
            if not lk.model: continue
            # (the program refuses a folder without "models" in its path: "unknown model dir type")
            if not s.has(lk):
                raise Stop(4, f'no model {lk.model} in {s.models}')
            if 'models' not in s.models.replace('\\', '/'): raise Stop(4, f'{s.models}: the upscaler wants "models" in the path')

    def run(s, cmd, cwd):
        r = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL, cwd=cwd,
                           env=outside(), creationflags=getattr(subprocess, 'CREATE_NO_WINDOW', 0))
        s.log = f'exit code {r.returncode}: ' + ' | '.join(r.stdout.decode('utf-8', 'replace').split('\n')[-6:])
        return r.returncode

    # Both run in the work folder and get names from there, for the players whose folders have an accent or are Japanese:
    # texconv reads its list in Windows' code page, not UTF-8, and found no file under C:\Users\José. The upscaler takes
    # any folder, but to write to it has to be in that code page (it crashed): the folder's short name then
    def enlarge(s, look, work, src, dst):  # (its exit code says little: 0 for a picture it couldn't read. The files count)
        s.run([os.path.abspath(s.up[0]), *s.up[1:], '-i', src, '-o', short_name(os.path.join(work, dst)), '-n', look.model, '-s', str(look.x),
               '-m', os.path.abspath(s.models), '-f', 'png'] + (['-g', str(s.gpu)] if s.gpu is not None else []), work)

    def encode(s, work, files, dxgi, all_levels, dst):
        """files, and dst: names in work"""
        with open(os.path.join(work, 'files.txt'), 'w', encoding='ascii') as f: f.write('\n'.join(files) + '\n')
        s.run([os.path.abspath(s.enc[0]), *s.enc[1:], '-nologo', '-y', '-m', '0' if all_levels else '1', '-f', DXGI_NAME[dxgi], '-dx10',
               '-o', dst, '-flist', 'files.txt'], work)

    def works(s, work, look=None, dxgi=None):
        """one small picture through the upscaler (look) or the encoder (dxgi): does it come out, and as it went in?"""
        t = os.path.basename(fresh(os.path.join(work, 'try')))
        os.makedirs(os.path.join(work, t, 'in')), os.makedirs(os.path.join(work, t, 'out'))
        # (a ramp in each colour, all of the range: black, noise, grey and swapped colours are all far from it)
        up = np.broadcast_to(np.arange(0, 256, 4), (64, 64))
        pic = np.dstack([up, up.T, up[:, ::-1]]).astype(np.uint8)
        try:
            if look:
                Image.fromarray(pic).save(os.path.join(work, t, 'in', 't.png'))
                s.enlarge(look, work, t + '/in', t + '/out')
                with Image.open(os.path.join(work, t, 'out', 't.png')) as im: got = np.asarray(im.convert('RGB'))
                bad = got.shape != (64 * look.x, 64 * look.x, 3) or unlike(got, pic)
            else:
                kind, srgb = next((k, dxgi != f[2]) for k, f in FMT.items() if dxgi in f[2:4])
                with open(os.path.join(work, t, 'in', 't.dds'), 'wb') as f:
                    f.write(dds_header(64, 64, 29 if srgb else 28, 1, 256) + np.dstack([pic, np.full((64, 64), 255, np.uint8)]).tobytes())
                s.encode(work, [t + '/in/t.dds'], dxgi, False, t + '/out')
                out = os.path.join(work, t, 'out', 't.dds')
                if dds_info(out) != (64, 64, dxgi, 1): return False
                with open(out, 'rb') as f: got = decode(kind << 8, 64, 64, f.read()[148:])[..., :3]
                bad = unlike(got, pic[..., :got.shape[2]])
        except (OSError, ValueError, SyntaxError): return False  # (no file, or not a whole one)
        if bad: s.log = 'the test picture came out wrong; ' + str(s.log)
        return not bad


def short_name(path):
    """a folder's 8.3 name when its own isn't plain ASCII (not every drive has those: then its own)"""
    path = os.path.abspath(path)
    if os.name != 'nt' or path.isascii(): return path
    b = ctypes.create_unicode_buffer(1024)
    return b.value if 0 < ctypes.windll.kernel32.GetShortPathNameW(path, b, 1024) < 1024 else path


def writable_name(path):
    """can a program that knows only Windows' code page (the upscaler, when it writes) name this folder?"""
    path = short_name(path)
    if os.name != 'nt' or path.isascii(): return True
    b = ctypes.create_unicode_buffer(16)  # (the system's: this program's own can be UTF-8)
    ctypes.windll.kernel32.GetLocaleInfoW(0x0800, 0x1004, b, 16)  # (LOCALE_SYSTEM_DEFAULT, LOCALE_IDEFAULTANSICODEPAGE)
    try: return bool(path.encode('cp' + b.value))
    except (UnicodeEncodeError, LookupError): return False


class Lock:
    """One run at a time into a folder. Two at once deleted each other's work files and half written textures. A file only
    one program can have open: the system closes it however that program ends, so none is ever left locked"""
    def __init__(s, path, wait=2.0):
        os.makedirs(os.path.dirname(os.path.abspath(path)), exist_ok=True)
        end = time.time() + wait  # (a program just stopped, or one that only looks: launcher_hdpack.h)
        while not s.take(path, time.time() > end):
            if time.time() > end: raise Stop(9, f'another program is making this pack ({path} is in use)')
            time.sleep(0.1)

    if os.name == 'nt':
        def take(s, path, last=False):  # (shared with nobody, deleted when closed; as launcher_hdpack.h's HdpLock)
            s.k = ctypes.WinDLL('kernel32', use_last_error=True)
            s.k.CreateFileW.restype, s.k.CloseHandle.argtypes = ctypes.c_void_p, [ctypes.c_void_p]
            s.h = s.k.CreateFileW(ctypes.c_wchar_p(os.path.abspath(path)), 0x40000000, 0, None, 4, 0x04000000, None)
            if s.h != ctypes.c_void_p(-1).value: return True
            e = ctypes.get_last_error()
            if e == 32 or (e == 5 and not last): return False  # (in use; just being deleted, or a folder nobody can write to)
            raise ctypes.WinError(e)

        def close(s): s.k.CloseHandle(s.h)
    else:
        def take(s, path, last=False):
            import fcntl
            s.h = os.open(path, os.O_RDWR | os.O_CREAT, 0o644)
            try: fcntl.flock(s.h, fcntl.LOCK_EX | fcntl.LOCK_NB)
            except BlockingIOError: os.close(s.h); return False
            return True

        def close(s): os.close(s.h)

    def __enter__(s): return s
    def __exit__(s, *_): s.close()


def time_left(points, total):
    """seconds to go, from this run's own [(time, work done)]: at the pace of the last ten minutes, as another kind of
    texture can be slower here than its COST says. None before a minute and 3% of the work: too little to tell"""
    (now, done), (began, first) = points[-1], points[0]
    if now - began < 60 or done - first < 0.03 * (total - first): return None
    t, d = next((p for p in reversed(points) if now - p[0] >= 600 and done - p[1] >= 0.03 * (total - first)), points[0])
    return round((now - t) / (done - d) * (total - done))


class Progress:
    def __init__(s, path): s.path = path

    def __call__(s, stage, done, total, failed=0, percent=None, left=None):
        if not s.path: return
        pc = percent if percent is not None else 100 * done // max(total, 1)
        try:  # (the reader may have it open just now: the next one gets through)
            with open(s.path + '.new', 'w') as f: f.write(f'{stage} {done} {total} {failed} {int(pc)}{"" if left is None else f" {left}"}\n')
            os.replace(s.path + '.new', s.path)
        except OSError: pass


# ------------------------------------------------------------------ the run
class Bad(ValueError): code = 5  # (a picture of the upscaler's that can't be used)


class Room:
    """so many texels at a time, whatever the threads: six pictures of 2048 x 2048 at once would be 6 GB"""
    def __init__(s, most): s.most, s.used, s.free = most, 0, threading.Condition()

    @contextlib.contextmanager
    def of(s, n):
        with s.free:
            s.free.wait_for(lambda: not s.used or s.used + n <= s.most)  # (a larger one: alone)
            s.used += n
        try: yield
        finally:
            with s.free:
                s.used -= n
                s.free.notify_all()


class Maker:
    BATCH = 16 << 20  # texels in a batch: about a minute with a slow model, ~1 GB of work files

    def __init__(s, game, nat, tools, out, work, looks=LOOKS, progress=None, threads=None):
        s.game, s.nat, s.tools, s.out, s.looks, s.want = game, nat, tools, out, dict(looks), dict(looks)
        # (a folder of its own in it, and only that goes at the end: --work can be one with other things in it. Named after
        # the pack, which is locked, and this process: a tool of a run that was killed may still be writing in the old one)
        s.parent, s.mine = work, 'hd_pack.%08x.' % zlib.crc32(os.path.normcase(os.path.realpath(out)).encode('utf-8', 'surrogatepass'))
        s.work = os.path.join(work, f'{s.mine}{os.getpid()}.tmp')
        s.dry = collections.Counter()  # (exit code -> textures lost in a row: nothing())
        s.room = Room(4 << 20)  # (finish() takes 250 MB for each million texels: about 1 GB)
        s.tell = progress or Progress(None)
        s.pool = concurrent.futures.ThreadPoolExecutor(threads or max(1, min(6, (os.cpu_count() or 2) // 2)))
        s.failed, s.flat, s.made, s.holds, s.redo = [], 0, 0, 'part -', False
        s.blame = collections.Counter()  # (exit code -> textures that failed for it)
        s.models = {}  # (hash -> the model that made its file: .models)
        s.older, s.stay = {}, set()  # (older(); the textures with a file that isn't ours: it stays)
        s.clock, s.at = collections.Counter(), time.time()

    def recipe(s): return json.dumps([REVISION, s.looks], sort_keys=True)

    def file(s, pic): return os.path.join(s.out, '%016x.dds' % pic.hash)

    def is_done(s, pic, look):
        i = dds_info(s.file(pic))
        return bool(i) and i[:2] == (pic.w * look.keep, pic.h * look.keep)

    def other_model(s, pic, look):
        """is its file known to be made with another model than this?"""
        return s.models.get('%016x' % pic.hash, look.model or 'none') != (look.model or 'none')

    def ours(s, path):
        by = made_by(path)
        try: return by == 'ours' or (by == 'older' and abs(s.older.get(os.path.basename(path)[:16], -9) - os.stat(path).st_mtime) <= 2)
        except OSError: return False

    def theirs(s, pic):
        """is there a file of the player's own for it, or one that may be?"""
        return os.path.lexists(s.file(pic)) and not s.ours(s.file(pic))

    def missing(s, todo, again):
        def redo(p, c): return s.redo and s.looks[c] == s.want[c] and s.other_model(p, s.want[c])  # (never for a stand-in)
        left = [j for j in todo if again or not s.is_done(j[0], s.looks[j[1]]) or redo(j[0], j[1])]
        s.stay = {j[0].hash for j in left if s.theirs(j[0])}
        return [j for j in left if j[0].hash not in s.stay]

    def select(s, only=None, lang=None, name=None, sample=0, count=False):
        """[(Pic, class, Use)] to have in the pack; prints the counts"""
        s.tell('scan', 0, 1)
        pics, uses = scan(s.game, s.nat, lambda a, b: s.tell('scan', a, b))
        why, got = collections.Counter(), collections.defaultdict(list)
        for pic, cls, langs in pics.values():
            use = uses.get(pic.name)
            no = choose(pic, cls, use, s.looks)
            if not no and lang and langs and not langs & lang: no = 'another language'
            if not no and ((only == 'ui' and cls not in UI) or (only == 'world' and cls in UI)): no = 'not asked for'
            if not no and name and not re.search(name, pic.name): no = 'not asked for'
            if no: why[cls or 'other', no] += 1
            else: got[cls].append((pic, cls, use))
        if sample:  # (some of each kind, spread over the game)
            each = -(-sample // max(len(got), 1))
            for c in got:
                got[c].sort(key=lambda j: j[0].name)
                got[c] = got[c][::max(1, len(got[c]) // each)][:each]
        log(f'{len(pics)} different textures in the game, {len(uses)} named by materials')
        for c in ORDER:
            n, px = len(got[c]), sum(p.w * p.h for p, _, _ in got[c])
            mb = sum(148 + dds_size(p.w * s.looks[c].keep, p.h * s.looks[c].keep, *plan(p, s.looks[c])[:2]) for p, _, _ in got[c]) / 1e6
            log(f'  {c}: {n} taken, {px / 1e6:.0f} million texels, {mb:.0f} MB in the pack; left out:',
                ', '.join(f'{v} {r}' for (k, r), v in sorted(why.items()) if k == c) or 'none')
        log('  other: left out:', ', '.join(f'{v} {r}' for (k, r), v in sorted(why.items()) if k == 'other'))
        return [j for c in ORDER for j in sorted(got[c], key=lambda j: str(j[0].where))]

    def run(s, todo, again=False):
        rec, old = os.path.join(s.out, '.recipe'), None
        there = os.listdir(s.out) if os.path.isdir(s.out) else []
        if '.recipe' not in there and any(f.lower().endswith(('.dds', '.png')) for f in there):
            raise Stop(7, f'{os.path.abspath(s.out)} has textures that were not made here: choose another folder, or move them')
        ours = not os.path.isdir(s.parent)
        for f in [] if ours else os.listdir(s.parent):  # (of a run into this folder that was killed)
            if f.startswith(s.mine): shutil.rmtree(os.path.join(s.parent, f), ignore_errors=True)
        for d in (s.out, s.work): os.makedirs(d, exist_ok=True)
        try:
            s.older = older(s.out)
            with open(os.path.join(s.out, '.models'), 'a+', encoding='ascii', errors='replace', buffering=1) as s.record:
                s.record.seek(0)
                lines = s.record.read().split('\n')
                if lines[-1]: s.record.write('\n')  # (cut off by a kill)
                s.models = dict(l.split() for l in lines if len(l.split()) == 2)
                return s.make(todo, again, rec, old, there)
        finally:
            shutil.rmtree(s.work, ignore_errors=True)
            if ours:
                try: os.rmdir(s.parent)
                except OSError: pass  # (something else is in it by now)

    def make(s, todo, again, rec, old, there):
        for f in there:  # (a file being written when an earlier run was stopped)
            if re.fullmatch(r'\.[0-9a-f]{16}\.part', f) or (re.fullmatch(r'[0-9a-f]{16}\.dds\.part', f) and s.ours(os.path.join(s.out, f))):
                os.remove(os.path.join(s.out, f))
        if os.path.exists(rec):
            with open(rec, encoding='utf-8') as f: old = f.read()
        left = s.missing(todo, again)
        if old and old != s.recipe() and len(left) < len(todo):
            log('the textures already there were made with other settings and stay (--again makes them anew)')
        if any(s.looks[c].model == NOMOS and not s.tools.has(s.looks[c]) for _, c, _ in left):
            s.without_nomos('is not in ' + s.tools.models)
            left = s.missing(todo, again)
        s.tools.check({s.looks[c] for _, c, _ in left})
        need = sum(148 + dds_size(p.w * s.looks[c].keep, p.h * s.looks[c].keep, *plan(p, s.looks[c])[:2]) for p, c, _ in left)
        for d, n in ((s.out, need), (s.work, 15 * 5 * s.BATCH)):
            free = shutil.disk_usage(d).free
            if os.stat(s.out).st_dev == os.stat(s.work).st_dev: n = need + 15 * 5 * s.BATCH
            if free < n: raise Stop(3, f'{n / 1e9:.1f} GB needed on {os.path.abspath(d)}, {free / 1e9:.1f} GB free', n, free)
        # Each tool tried on a small picture first: one that can't work here (the graphics card, the folder's name, an
        # antivirus) is said now, not after the first batch, or for every texture at the end of an hour
        nomos = [s.looks[c] for _, c, _ in left if s.looks[c].model == NOMOS]
        if nomos and not s.tools.works(s.work, nomos[0]):
            s.without_nomos('makes no pictures here, or wrong ones')
            left = s.missing(todo, again)
        for look in {s.looks[c].model: s.looks[c] for _, c, _ in left if s.looks[c].model}.values():
            if look.model != NOMOS and not s.tools.works(s.work, look): raise s.broken(5)
        if left and not s.tools.works(s.work, dxgi=98): raise s.broken(6)
        # (what says that the folder is finished goes until it is, but when it was finished for the same as now: then this
        # run tries some again, and each file there stays until its new one is whole)
        end = os.path.join(s.out, '.made')
        if os.path.exists(end):
            with open(end) as f: was = f.read().split()
            if 'part' in was or was[:2] + was[4:6] != [str(s.game.size), REVISION, *s.holds.split()]: os.remove(end)
        if not old or again:
            with open(rec + '.part', 'w', encoding='utf-8') as f: f.write(s.recipe())
            os.replace(rec + '.part', rec)
        log(f'{len(todo)} textures in the pack, {len(todo) - len(left)} there already, {need / 1e9:.2f} GB to write')
        cost = lambda j: j[0].w * j[0].h * COST.get(s.looks[j[1]].model, 1.0) + COST_EACH
        # (the percent is of the whole pack's work, so a run that goes on starts where the last one was)
        total, before = sum(map(cost, todo)) or 1, len(todo) - len(left)
        spent = total - sum(map(cost, left))
        s.tell('make', before, len(todo), 0, 100 * spent // total)
        pace = [(time.time(), spent)]
        for i, batch in s.batches(left):
            s.batch(batch)
            spent += sum(map(cost, batch))
            s.lap('writing')
            pace.append((time.time(), spent))
            s.tell('make', before + i, len(todo), len(s.failed), 100 * spent // total, time_left(pace, total))
            log(f'{before + i}/{len(todo)} ({batch[0][1]}), {len(s.failed)} failed, {s.flat} of one colour left out')
            s.mostly(max(before + i - s.flat, 40))
        s.mostly(len(todo) - s.flat)
        log('time:', ', '.join(f'{k} {v:.0f} s' for k, v in s.clock.items()))
        for pic, why in s.failed: log(f'failed: {pic.hash:016x} {pic.name}: {why}')
        if s.stay: log(f'{len(s.stay)} have a file that was not made here, or may not have been: it stays as it is')
        other = sum(s.other_model(p, s.want[c]) and s.is_done(p, s.want[c]) and not s.theirs(p) for p, c, _ in todo)
        if other: log(f'{other} were made with another model than wanted (--redo makes them anew)')
        with open(end + '.part', 'w') as f:
            f.write(f'{s.game.size} {REVISION} {len(todo) - len(s.failed) - s.flat} {len(s.failed)} {s.holds} {other}\n')
        os.replace(end + '.part', end)
        s.tell('done', len(todo) - len(s.failed), len(todo), len(s.failed), 100)
        return 2 if s.failed else 0

    def without_nomos(s, why):
        log(f'{NOMOS} {why}: the city is made with {PLUS} instead')
        for c, k in s.looks.items():
            if k.model == NOMOS: s.looks[c] = k._replace(model=PLUS)

    def batches(s, jobs):
        """(textures up to and with this batch, batch): one kind at a time, by size"""
        at, n = [], 0
        for i, j in enumerate(jobs):
            px = j[0].w * j[0].h
            if at and (j[1] != at[-1][1] or n + px > s.BATCH or len(at) >= 1000): yield i, at; at, n = [], 0
            at.append(j)
            n += px
        if at: yield len(jobs), at

    def lap(s, what):  # (where the time went, for the log)
        now = time.time()
        s.clock[what] += now - s.at
        s.at = now

    def broken(s, code):
        """why the run ends: the tool's exit code, or what kept the tool from working"""
        why = {5: 'the upscaler makes no pictures, or wrong ones: ', 6: 'the encoder writes no files, or wrong ones: '}.get(code, '') + str(s.tools.log)
        if shutil.disk_usage(s.work).free < 64 << 20: return Stop(3, 'the disk is full (' + why + ')', 0, 0)
        if code == 5 and not writable_name(s.work):
            return Stop(8, f'the upscaler can\'t write to {os.path.abspath(s.work)}: letters outside Windows\' code page in its name')
        return Stop(code, why)

    def mostly(s, done):
        """a run most of whose textures fail is no finished one, and goes on for nothing (done: without the flat ones, as in
        .made: the start screen takes a pack with more failed than made for unfinished)"""
        if len(s.failed) * 2 <= done: return
        for pic, why in s.failed[:5]: log(f'failed: {pic.hash:016x} {pic.name}: {why}')
        s.tools.log = f'{len(s.failed)} of {done} textures failed. {s.tools.log}'
        raise s.broken(s.blame.most_common(1)[0][0])

    def fail(s, pic, why, code=1):
        s.blame[code] += 1
        if getattr(why, 'errno', None) == errno.ENOSPC: raise Stop(3, 'the disk is full', 0, 0)  # (so would the rest be)
        s.failed.append((pic, str(why) or type(why).__name__))

    def nothing(s, code, n, **kw):
        """n textures went into a tool and none came out, twice: is it them, or does the tool not work (any more)?"""
        s.dry[code] += n
        if s.dry[code] >= 50 or not s.tools.works(s.work, **kw): raise s.broken(code)

    def each(s, f, items):
        """f(item) on the pool -> [(item, result)], the ones that raised counted as failed"""
        out = []
        for (job, fut) in [(j, s.pool.submit(f, j)) for j in items]:
            try: out.append((job, fut.result()))
            except (OSError, ValueError, MemoryError, struct.error, SyntaxError) as e: s.fail(getattr(job, 'pic', None) or job[0], e, getattr(e, 'code', 1))
        return out

    def batch(s, batch):
        look, s.at = s.looks[batch[0][1]], time.time()
        src, up, raw, enc = (fresh(os.path.join(s.work, d)) for d in ('in', 'up', 'raw', 'enc'))
        base = os.path.basename  # (the tools run in the work folder)
        want = {(j[0].where, j[0].nth): j for j in batch}
        texs = []
        for where, _, d in s.game.files({j[0].where for j in batch}):
            for n, t in textures_in(d, where):
                if (where, n) in want: texs.append(want.pop((where, n)) + (t,))
        for j in want.values(): s.fail(j[0], 'not found again in the game files')
        jobs = [r for _, r in s.each(lambda j: Job(j[0], j[1], j[2], j[3], s.nat), texs)]
        s.flat += sum(j.flat for j in jobs)
        jobs = [j for j in jobs if not j.flat]
        s.lap('reading')
        name = {id(j): 't%05d' % i for i, j in enumerate(jobs)}  # (not the hash: the runtime takes <hash>.png for a pack's)
        png = lambda j, d: os.path.join(d, name[id(j)] + '.png')
        if look.model and jobs:
            s.each(lambda j: Image.fromarray(j.rgb).save(png(j, src), compress_level=1), jobs)
            for go in range(3):  # (what is missing is asked for again: a driver reset or a crash ends a run half way)
                s.tools.enlarge(look, s.work, base(src), base(up))
                left = [j for j in jobs if not os.path.exists(png(j, up))]
                if len(left) == len(jobs) and go: why = str(s.tools.log); s.nothing(5, len(jobs), look=look); s.tools.log = why; break
                if not left: break
                for f in os.listdir(src):
                    if os.path.exists(os.path.join(up, f)):
                        try: os.remove(os.path.join(src, f))
                        except OSError: pass  # (held: it is only enlarged again)
            for j in left: s.fail(j.pic, 'the upscaler made no picture: ' + str(s.tools.log), 5)
            jobs = [j for j in jobs if os.path.exists(png(j, up))]
        s.lap('enlarging')

        def texels(j):
            try:
                with s.room.of(j.pic.w * j.pic.h): a = j.finish(look, png(j, up) if look.model else None)
            except (OSError, ValueError, SyntaxError) as e: raise Bad(str(e)) if look.model else e
            srgb = j.pic.fmt & 0xFF == 6
            with open(os.path.join(raw, name[id(j)] + '.dds'), 'wb') as f:
                f.write(dds_header(a.shape[1], a.shape[0], 29 if srgb else 28, 1, a.shape[1] * 4))
                f.write(np.ascontiguousarray(a).tobytes())
            return plan(j.pic, look, j.holes)
        groups = collections.defaultdict(list)
        for j, (dxgi, n, below) in s.each(texels, jobs): groups[dxgi, below == 'made' and n > 1].append((j, n, below))
        if groups: s.dry[5] = 0
        elif look.model and jobs: s.nothing(5, len(jobs), look=look)  # (pictures, and none of them right)
        s.lap('finishing')
        for (dxgi, all_levels), g in groups.items():
            for go in range(2):
                s.tools.encode(s.work, [f'{base(raw)}/{name[id(j)]}.dds' for j, _, _ in g], dxgi, all_levels, base(enc))
                if any(os.path.exists(os.path.join(enc, name[id(j)] + '.dds')) for j, _, _ in g): s.dry[6] = 0; break
            else: why = str(s.tools.log); s.nothing(6, len(g), dxgi=dxgi); s.tools.log = why
            s.lap('encoding')
            for j, n, below in g:
                try: s.keep(j, os.path.join(enc, name[id(j)] + '.dds'), dxgi, n, below, look)
                except (OSError, ValueError) as e: s.fail(j.pic, e, 6)

    def keep(s, j, path, dxgi, n, below, look):
        """the encoder's file, checked, with the game's levels under it, into the pack"""
        w, h = j.pic.w * look.keep, j.pic.h * look.keep
        if dds_info(path) != (w, h, dxgi, 1 if below == 'game' else n):
            raise ValueError(f'the encoder made no whole file: {s.tools.log}')
        with open(path, 'rb') as f: d = f.read()[148:]
        if below == 'game': d, n = d + b''.join(j.levels), 1 + len(j.levels)
        dst, part = s.file(j.pic), os.path.join(s.out, '.%016x.part' % j.pic.hash)
        with open(part, 'wb') as f:
            f.write(dds_header(w, h, dxgi, n, dds_size(w, h, dxgi, 1), MARK) + d)
        if s.theirs(j.pic): s.stay.add(j.pic.hash); os.remove(part); return  # (put there since this run began)
        os.replace(part, dst)
        s.models['%016x' % j.pic.hash] = look.model or 'none'
        s.record.write(f'{j.pic.hash:016x} {look.model or "none"}\n')
        s.made += 1


def main(romfs, out, mods, open_game, unpack, argv):
    """prompt_textures.py --hdpack: the options it doesn't know are these"""
    ap = argparse.ArgumentParser(prog='--hdpack DIR', allow_abbrev=False)
    ap.add_argument('--only', choices=('ui', 'world'), help='only the UI, or only the city and the characters')
    ap.add_argument('--sample', type=int, default=0, help='about this many textures of all kinds (a first try)')
    ap.add_argument('--lang', help="the UI's lettering in these languages only (jpn eng fre ger ita spa ltm kor sch tch, "
                                   'with commas), and all that is in no language')
    ap.add_argument('--name', help='only textures whose name matches this regex')
    ap.add_argument('--count', action='store_true', help='say what would be made, and make nothing')
    ap.add_argument('--again', action='store_true', help='make those already there anew')
    ap.add_argument('--redo', action='store_true', help='also make those anew that another model made (.models): the one wanted was missing')
    ap.add_argument('--tools', default='tools/hdtools', help='the folder with realesrgan/ (and texconv.exe on Windows)')
    ap.add_argument('--models', help='the folder of ncnn models (default: the upscaler\'s own; "models" must be in its path)')
    ap.add_argument('--model', action='append', default=[], metavar='KIND=NAME[:X]',
                    help='another model for ' + ', '.join(LOOKS) + ' ("none": no model), which enlarges X times (default 4)')
    ap.add_argument('--gpu', type=int)
    ap.add_argument('--work', default='cache/hd_pack.work', help='a folder for the work files (in one of their own, gone when finished)')
    ap.add_argument('--progress', metavar='FILE', help='"<stage> <done> <total> <failed> <percent>"')
    ap.add_argument('--threads', type=int)
    looks = dict(LOOKS)
    try:
        a = ap.parse_args(argv)
        for m in a.model:
            if not re.fullmatch(r'(%s)=[^:]+(:\d)?' % '|'.join(looks), m): ap.error(f'--model {m}: KIND=NAME[:X]')
    except SystemExit as e: return 1 if e.code else 0  # (argparse's own code for a wrong option is 2: "finished, some failed")
    for m in a.model:
        r = re.fullmatch(r'(\w+)=([^:]+?)(?::(\d))?', m)
        looks[r[1]] = looks[r[1]]._replace(model=None if r[2] == 'none' else r[2], x=int(r[3] or 4))
    if a.progress and sys.platform.startswith('linux'):
        # started by the start screen: ends with it, also when that crashes or is killed (Windows' job object does this).
        # Else it went on unseen, with the graphics card fully used and the pack locked. (1: PR_SET_PDEATHSIG, 15: SIGTERM)
        try: ctypes.CDLL(None).prctl(1, 15, 0, 0, 0)
        except (OSError, AttributeError): pass
    try: lock = contextlib.nullcontext() if a.count else Lock(os.path.abspath(out) + '.lock')
    except Stop as e:  # (and nothing in the progress file: it is the other run's)
        log('error:', e.args[1])
        return e.args[0]
    with lock: return locked(romfs, out, mods, open_game, unpack, a, looks, Progress(a.progress))


def locked(romfs, out, mods, open_game, unpack, a, looks, tell):
    try:
        game = Game(*open_game(romfs), unpack, mods)
        mk = Maker(game, native(), Tools(a.tools, a.models, a.gpu), out, a.work, looks, tell, a.threads)
        lang = set(a.lang.split(',')) | {'eng'} if a.lang else None
        todo = mk.select(a.only, lang, a.name, a.sample)
        mk.holds = f"{'part' if a.name or a.sample else a.only or 'all'} {','.join(sorted(lang)) if lang else '-'}"
        if a.count: return 0
        mk.redo = a.redo
        return mk.run(todo, a.again)
    except Stop as e:
        log('error:', e.args[1])
        tell('error', e.args[0], *(int(-(-n // 1e6)) for n in e.args[2:4] or (0, 0)), 0)
        return e.args[0]
    except Exception:  # (a bug or a broken game file: the log has it, and whoever reads the progress isn't left waiting)
        tell('error', 1, 0, 0, 0)
        raise
