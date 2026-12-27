"""The HD texture pack maker (tools/za/hd_pack.py) on synthetic textures and materials, no game data and without the
real upscaler and Windows' encoder (our own, hd_encode.cpp, is the real one here except on Windows): what is taken and what isn't, colour under alpha 0 kept for opaque materials and filled from
the edge for cut-outs, tiling textures without a seam, the files' formats and levels, and a run that is stopped, cut
short, short of space or whose tools fail, the two qualities and changing between them, and a player's own textures in the pack's folder, which stay, also when the
pack is removed (runtime/ui/hdpack_files.h). Needs numpy, Pillow, a C compiler (hd_native) and a C++ one ($CXX)."""
import os
import shutil
import struct
import subprocess
import sys
import tempfile

import numpy as np
from PIL import Image

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), 'za'))
import hd_pack as H  # noqa: E402

nat = H.native()
SRGB, LINEAR = 6, 1


# ---- the game's files, made here
def swizzle(lin, row, rows, bh):
    """rows of `row` bytes -> the GPU's layout: 64 x 8 byte blocks, 1 << bh of them on top of each other"""
    gobs, high = (row + 63) // 64, 8 << bh
    out = bytearray(gobs * 64 * high * ((rows + high - 1) // high))
    for y in range(rows):
        for x in range(row):
            o = y // high * gobs * high * 64 + x // 64 * high * 64 + y % high // 8 * 512
            o += x % 64 // 32 * 256 + y % 8 // 2 * 64 + x % 32 // 16 * 32 + y % 2 * 16 + x % 16
            out[o] = lin[y * row + x]
    return bytes(out)


def bntx(name, fmt, w, h, mips, order=H.RGBA):
    """a BNTX file with one texture; mips: each level's rows of texels (RGBA8) or blocks"""
    bw, bpb = H.FMT[fmt >> 8][:2]
    data, bh = b'', 0
    while bh < 4 and (8 << bh) < (h + bw - 1) // bw: bh += 1
    for i, m in enumerate(mips):
        wb, hb, b = (max(w >> i, 1) + bw - 1) // bw, (max(h >> i, 1) + bw - 1) // bw, bh
        while b > 0 and (8 << (b - 1)) >= hb: b -= 1
        data += swizzle(m, wb * bpb, hb, b)
    d = bytearray(0x400)
    d[:4] = b'BNTX'
    struct.pack_into('<IQ', d, 0x24, 1, 0x40)
    struct.pack_into('<Q', d, 0x40, 0x80)
    d[0x80:0x84] = b'BRTI'
    struct.pack_into('<H', d, 0x80 + 0x16, len(mips))
    struct.pack_into('<I', d, 0x80 + 0x1C, fmt)
    struct.pack_into('<5I', d, 0x80 + 0x24, w, h, 1, 1, bh)
    struct.pack_into('<I', d, 0x80 + 0x50, len(data))
    d[0x80 + 0x58:0x80 + 0x5C] = order
    struct.pack_into('<Q', d, 0x80 + 0x60, 0x200)
    struct.pack_into('<Q', d, 0x80 + 0x70, 0x300)
    struct.pack_into('<Q', d, 0x300, 0x400)
    n = name.encode()
    struct.pack_into('<H', d, 0x200, len(n))
    d[0x202:0x202 + len(n)] = n
    return bytes(d) + data


class FB:  # (a flatbuffer: tables, strings and vectors of tables, each after what points at it)
    def __init__(s): s.b, s.later = bytearray(4), []

    def table(s, fields):
        while len(s.b) % 4: s.b.append(0)
        vt, n = len(s.b), len(fields)
        s.b += struct.pack('<HH', 4 + 2 * n, 4 + 4 * n) + b'\0' * (2 * n)
        while len(s.b) % 4: s.b.append(0)
        t = len(s.b)
        s.b += struct.pack('<i', t - vt) + b'\0' * (4 * n)
        for i, f in enumerate(fields):
            if f is None: continue
            struct.pack_into('<H', s.b, vt + 4 + 2 * i, 4 + 4 * i)
            if isinstance(f, int): struct.pack_into('<I', s.b, t + 4 + 4 * i, f)
            else: s.later.append((t + 4 + 4 * i, f))
        return t

    def file(s, fields):
        struct.pack_into('<I', s.b, 0, s.table(fields))
        while s.later:
            pos, f = s.later.pop(0)
            while len(s.b) % 4: s.b.append(0)
            at = len(s.b)
            struct.pack_into('<I', s.b, pos, at - pos)
            if isinstance(f, str): s.b += struct.pack('<I', len(f)) + f.encode() + b'\0'
            else:
                s.b += struct.pack('<I', len(f)) + b'\0' * (4 * len(f))
                for k, x in enumerate(f):
                    t = s.table(x)
                    struct.pack_into('<I', s.b, at + 4 + 4 * k, t - (at + 4 + 4 * k))
        return bytes(s.b)


def trmtr(*mats):
    """(blend, alpha test, [(slot, texture, wrap u, wrap v)]) -> a material file"""
    out = []
    for blend, test, texs in mats:
        shader = ['Standard', [['EnableAlphaTest', 'True' if test else 'False']]]
        out.append(['mat', [shader], [[slot, name + '.bntx', i] for i, (slot, name, _, _) in enumerate(texs)],
                    [[None] * 9 + [u, v] for _, _, u, v in texs]] + [None] * 11 + [blend])
    return FB().file([None, out])


rng = np.random.default_rng(5)


def noise(w, h, a=255):
    p = np.zeros((h, w, 4), np.uint8)
    p[..., :3] = np.asarray(Image.fromarray(rng.integers(40, 216, (h // 4, w // 4, 3), np.uint8)).resize((w, h), Image.BICUBIC))
    p[..., 3] = a
    return p


def rgba8(name, p, low=SRGB, order=H.RGBA): return bntx(name, 0x0b00 | low, p.shape[1], p.shape[0], [p.tobytes()], order)


def blocks(fam, w, h, mips):  # (each block of one level: its first bytes at random)
    n = H.FMT[fam][1]
    return [rng.integers(0, 256, ((max(w >> i, 1) + 3) // 4 * ((max(h >> i, 1) + 3) // 4), n), np.uint8).tobytes() for i in range(mips)]


def solid_bc1(w, h, mips):  # (opaque: the first colour above the second)
    return [b''.join(struct.pack('<HHI', 0x8000 | int(rng.integers(0x7000)), int(rng.integers(0x7000)), int(rng.integers(1 << 32)))
                     for _ in range((max(w >> i, 1) + 3) // 4 * ((max(h >> i, 1) + 3) // 4))) for i in range(mips)]


# ---- decoding: the layout the runtime's own reader undoes, and what is stored comes out
p = noise(48, 32)
t = next(H.trinity.bntx_textures(rgba8('x', p)))
assert (H.decode(t.fmt, 48, 32, H.levels(nat, t)[0]) == p).all() and bytes(t.order) == H.RGBA
raw = solid_bc1(64, 64, 7)
t = next(H.trinity.bntx_textures(bntx('x', 0x1a06, 64, 64, raw)))
assert H.levels(nat, t) == raw

# ---- a frozen zaprompts hands the player's own library path to the tools, not that of its own libraries
if os.name != 'nt':
    kept = dict(os.environ)
    try:
        sys.frozen = True
        os.environ.update(LD_LIBRARY_PATH='/ours', LD_LIBRARY_PATH_ORIG='/theirs')
        assert H.outside().get('LD_LIBRARY_PATH') == '/theirs' and 'LD_LIBRARY_PATH_ORIG' not in H.outside()
        del os.environ['LD_LIBRARY_PATH_ORIG']
        assert 'LD_LIBRARY_PATH' not in H.outside()
        del sys.frozen
        assert H.outside()['LD_LIBRARY_PATH'] == '/ours'
    finally:
        os.environ.clear(), os.environ.update(kept)
        if hasattr(sys, 'frozen'): del sys.frozen
# ---- our own encoder, where there is no texconv: every format, sizes that aren't whole blocks, all levels (in linear light
# for colour), and a file that isn't one ends it with an error
if os.name != 'nt':
    tools, box = object.__new__(H.Tools), tempfile.mkdtemp()
    tools.enc, tools.log = [H.encoder()], None
    try:
        for d in ('in', 'out'): os.mkdir(os.path.join(box, d))
        for w, h in ((64, 64), (52, 20), (7, 3), (1, 1)):
            y, x = np.mgrid[0:h, 0:w]
            pic = np.dstack([x * 200 // w + 20, x * 100 // w + 60, 230 - x * 200 // w, 255 - y * 120 // h]).astype(np.uint8)
            for kind, (bw, _, unorm, srgb) in H.FMT.items():
                if bw == 1: continue
                for dxgi, tools.quick in [(d, q) for d in {unorm, srgb} for q in (False, True)]:  # (quick: --quality good)
                    n = max(w, h).bit_length()
                    with open(os.path.join(box, 'in', 't.dds'), 'wb') as f:
                        f.write(H.dds_header(w, h, 29 if dxgi == srgb != unorm else 28, 1, w * 4) + pic.tobytes())
                    tools.encode(box, ['in/t.dds'], dxgi, True, 'out')
                    out = os.path.join(box, 'out', 't.dds')
                    assert H.dds_info(out) == (w, h, dxgi, n), (w, h, dxgi, H.dds_info(out))
                    with open(out, 'rb') as f: raw = f.read()[148:]
                    light = np.where(np.arange(4) < 3, 2.2 if dxgi == srgb != unorm else 1, 1)  # (each channel's gamma; not alpha's)
                    for i in range(n):
                        lw, lh = max(w >> i, 1), max(h >> i, 1)
                        size = H.dds_size(lw, lh, dxgi, 1)
                        got, raw = H.decode(kind << 8, lw, lh, raw[:size]).astype(int), raw[size:]
                        c = min(got.shape[2], 3 if kind == 0x1a else 4)  # (BC1: opaque)
                        # (whole multiples only: for the others the two ways to halve an odd size differ)
                        if w % lw or h % lh: continue
                        want = ((pic / 255.) ** light).reshape(lh, h // lh, lw, w // lw, 4).mean((1, 3)) ** (1 / light) * 255
                        assert np.abs(got[..., :c] - want[..., :c]).mean() < 6, (w, h, dxgi, i, got[0, 0], want[0, 0])
                    assert not raw
        with open(os.path.join(box, 'in', 't.dds'), 'wb') as f: f.write(H.dds_header(64, 64, 28, 1, 256) + bytes(99))
        os.remove(os.path.join(box, 'out', 't.dds'))
        try: tools.encode(box, ['in/t.dds'], 98, True, 'out')
        except Exception: pass
        assert not os.path.exists(os.path.join(box, 'out', 't.dds'))
    finally: shutil.rmtree(box, ignore_errors=True)

# ---- resizing: each channel alone, so what is under alpha 0 stays
p = noise(32, 32, 0)
assert (H.resize(p, 64, 64)[..., :3] == H.resize(p[..., :3], 64, 64)).all()


# ---- a texture's way through: what the model gets, and what comes back
def job(p, cls, use, x=2, change=None):
    t = next(H.trinity.bntx_textures(rgba8('x', p)))
    pic = H.Pic(1, 'x', t.fmt, t.w, t.h, 1, H.RGBA, '', 0, 0)
    j = H.Job(pic, cls, use, t, nat)
    f = os.path.join(tmp, 'model.png')
    big = H.resize(j.rgb, j.rgb.shape[1] * x, j.rgb.shape[0] * x)
    Image.fromarray(change(big) if change else big).save(f)
    return j, j.finish(H.LOOKS[cls]._replace(x=x), f)


def use(cut, wrap=0):
    u = H.Use()
    u.slots, u.wrap = {'BaseColorMap'}, [{wrap}, {wrap}]
    u.cut, u.opaque = cut, not cut
    return u


tmp = tempfile.mkdtemp()
try:
    # (the lift: 96% alpha 0, drawn by an opaque material: its colour is seen everywhere)
    p = noise(64, 64)
    p[:, 4:, 3] = 0
    j, out = job(p, 'city', use(False))
    assert (j.rgb == p[..., :3]).all()
    assert np.abs(H.resize(out[..., :3], 64, 64, Image.BOX).astype(int) - p[..., :3]).mean() < 4 and out[:, 40:, 3].max() == 0
    # (a cut-out: black outside, and none of it in the enlarged edge)
    p = np.zeros((64, 64, 4), np.uint8)
    p[16:48, 16:48] = (200, 120, 60, 255)
    j, out = job(p, 'city', use(True))
    assert np.abs(j.rgb.astype(int) - (200, 120, 60)).max() <= 1
    seen = out[out[..., 3] > 0][:, :3].astype(int)
    assert np.abs(seen - (200, 120, 60)).max() <= 3, np.abs(seen - (200, 120, 60)).max()
    # (in the UI everything is blended; a smooth texture's grain and broad colour stay the game's)
    assert np.abs(job(p, 'icon', None)[0].rgb.astype(int) - (200, 120, 60)).max() <= 1
    p = noise(64, 64)
    out = job(p, 'city', use(False), change=lambda b: np.clip(b.astype(int) + 12, 0, 255).astype(np.uint8))[1]
    assert np.abs(out[16:-16, 16:-16, :3].astype(float).mean((0, 1)) - H.resize(p, 128, 128)[16:-16, 16:-16, :3].mean((0, 1))).max() < 2
    # (4x and 2x models give the same size; another size, or a picture of something else, is refused)
    assert job(p, 'city', use(False), x=4)[1].shape == (128, 128, 4)
    for bad in (lambda b: b[:-2], lambda b: np.zeros_like(b)):
        try: job(p, 'city', use(False), change=bad)
        except ValueError: pass
        else: raise AssertionError('a wrong picture was taken')

    # (--quality good: the grain the model smoothed away comes back where it is missing, and only there)
    p = np.full((64, 64, 4), 128, np.uint8)
    p[..., :3] += np.random.default_rng(3).integers(0, 40, (64, 64, 1), np.uint8)
    p[..., 3] = 255
    def smooth(b): b = b.copy(); b[:, :64] = b[:, :64].mean((0, 1)); return b
    grain = lambda a: float((a[..., :3].astype(np.float32) - np.asarray(Image.fromarray(a[..., :3]).filter(H.ImageFilter.GaussianBlur(1.5)), np.float32)).std())
    all_of_it = job(p, 'city', use(False), change=smooth)[1]
    kept, H.LOOKS['city'] = H.LOOKS['city'], H.GOOD['city']
    by_area, whole = job(p, 'city', use(False), change=smooth)[1], job(p, 'city', use(False))[1]
    H.LOOKS['city'] = kept
    assert grain(by_area[:, 8:48]) > 0.8 * grain(whole[:, 8:48]) and grain(by_area[:, 8:48]) > 1.3 * grain(all_of_it[:, 8:48])
    assert abs(grain(by_area[:, 80:120]) / grain(whole[:, 80:120]) - 1) < 0.1

    # ---- tiling: the model sees the other side; one whose edges don't meet, or that is clamped, is left alone
    yy, xx = np.mgrid[:64, :64] * (2 * np.pi / 64)
    p = np.dstack([128 + 90 * np.sin(xx * 2 + 1), 128 + 90 * np.cos(yy), 128 + 60 * np.sin(xx + yy), 0 * xx + 255]).astype(np.uint8)
    j, out = job(p, 'city', use(False, 1))
    assert j.pads == ['wrap', 'wrap'] and j.rgb.shape == (96, 96, 3) and out.shape == (128, 128, 4)
    assert (j.rgb[:H.PAD, H.PAD:-H.PAD] == p[-H.PAD:, :, :3]).all()
    two, inside = np.tile(out[..., :3].astype(int), (2, 2, 1)), np.abs(np.diff(out[..., :3].astype(int), axis=0)).max()
    assert np.abs(two[128] - two[127]).max() <= inside + 1 and np.abs(two[:, 128] - two[:, 127]).max() <= inside + 1
    assert job(p, 'city', use(False, 0))[0].pads == [None, None] and job(p, 'city', use(False, 6))[0].pads == ['symmetric'] * 2
    p[:, :, 0] = np.arange(64) * 4
    assert job(p, 'city', use(False, 1))[0].pads == ['wrap', None]

    # ---- shapes: a step stays a step (steeper than bicubic), a gradient a gradient, never past the levels around
    a = np.zeros((32, 32), np.uint8)
    a[:, 16:] = 200
    c, soft = H.crisp(a, 2), H.resize(a, 64, 64, Image.BILINEAR)
    assert c.max() == 200 and ((c > 20) & (c < 180)).sum() < ((soft > 20) & (soft < 180)).sum()
    a = np.tile(np.arange(32, dtype=np.uint8) * 8, (32, 1))
    assert np.abs(H.crisp(a, 2).astype(int) - H.resize(a, 64, 64, Image.BICUBIC)).max() <= 4

    # ---- a shape's grey under alpha 0: filled from beside it, but for a mask (the two channels the same), whose black is
    # drawn: without it every move in the move panel was blue (#498)
    def shape(grey, alpha):
        bc4 = lambda c: np.stack([np.r_[v, v, [0] * 6].astype(np.uint8) for v in c[::4, ::4].reshape(-1)])
        t = next(H.trinity.bntx_textures(bntx('t', 0x1e01, 32, 32, [np.hstack([bc4(grey), bc4(alpha)]).tobytes()], H.GREY_RA)))
        return H.Job(H.Pic(1, 't', t.fmt, t.w, t.h, t.mips, H.GREY_RA, '', 0, 0), 'shape', None, t, nat).finish(H.LOOKS['shape'])
    half, light = np.zeros((32, 32), np.uint8), np.zeros((32, 32), np.uint8)
    half[:, 16:], light[:, 16:] = 255, 200
    out = shape(half, half)
    assert (out[..., 0] == out[..., 1]).all() and (out[:, :28, 0] == 0).all() and (out[:, 36:, 0] == 255).all()
    out = shape(light, half)
    assert (out[..., 0] == 200).all() and (out[:, :28, 1] == 0).all()
    with tempfile.TemporaryDirectory() as t:  # (an older pack's, filled in one channel, is known and made again)
        mk, pic, f = H.Maker(None, nat, None, t, t, threads=1), H.Pic(H.MOVE_MASK, 't', 0x1e01, 32, 32, 1, H.GREY_RA, '', 0, 0), os.path.join(t, '%016x.dds' % H.MOVE_MASK)
        for first, done in ((255, False), (0, True)):  # (white over black, and black in both)
            with open(f, 'wb') as o: o.write(H.dds_header(64, 64, 83, 1, H.dds_size(64, 64, 83, 1)) + (bytes([first, 0]) + bytes(14)) * 256)
            assert H.dds_info(f) and H.same_twice(f) == done and mk.is_done(pic, H.LOOKS['shape']) == done

    # ---- what is taken
    uses = {}
    H.materials(trmtr(('Opaque', False, [('BaseColorMap', 'wall', 1, 6), ('NormalMap', 'wall_nrm', 1, 1), ('BaseColorMap', 'odd', 1, 1)]),
                      ('Opaque', True, [('BaseColorMap', 'leaf', 7, 0), ('MaskMap', 'odd', 1, 1)]),
                      ('Blend', False, [('EmissionColorMap', 'glass_emv', 1, 1), ('LightMap', 'table_alb', 1, 1)])), uses)
    assert uses['wall'].opaque and not uses['wall'].cut and uses['wall'].wrap == [{1}, {6}]
    assert uses['leaf'].cut and not uses['leaf'].opaque and uses['glass_emv'].cut

    def why(name, cls='city', fmt=0x2006, w=256, h=256, order=H.RGBA):
        return H.choose(H.Pic(1, name, fmt, w, h, 1, order, '', 0, 0), cls, uses.get(name))
    assert why('wall') is None and why('leaf') is None and why('glass_emv') is None
    assert why('wall_nrm') and why('table_alb') and why('odd') and why('wall', fmt=0x2001)
    assert why('free_alb') is None and why('free_alb', fmt=0x2001) and why('free') and why('free_nrm')
    assert why('wall', order=b'\2\3\0\4') and why('wall', w=2048) and why('wall', h=8) and why('wall', fmt=0x1f01)
    assert why('ui_noise_n', 'picture', 0x2001) is None and why('cutin', 'picture', 0x1c01, 2048, 1024) is None
    assert why('s', 'shape', 0x1d01, order=H.GREY_R) is None and why('s', 'shape', 0x1e01, order=H.GREY_RA) is None
    assert why('s', 'shape', 0x1e01, order=H.RGBA) and why('s', None, 0x1d01)
    assert H.kind('arc/uitexiconitem.trpak', 0x2001, False) == 'icon' and H.kind('arc/ui_menu.arc.trpak', 0x1d01, True) == 'shape'
    assert H.kind('arc/ik_pokemonpm0152.trpak', 0x2006, False) == 'character' and H.kind('arc/fieldt1.trpak', 0x2006, False) == 'city'

    def bc7(a):
        """a picture as BC7 blocks of one colour each (mode 6: both ends of the block's line the same)"""
        out = b''
        for y in range(0, a.shape[0], 4):
            for x in range(0, a.shape[1], 4):
                v, at = 1 << 6, 7
                for c in a[y:y + 4, x:x + 4].reshape(-1, 4).mean(0):
                    v |= (int(c) >> 1) << at | (int(c) >> 1) << at + 7
                    at += 14
                out += v.to_bytes(16, 'little')
        return out
    ramp = np.dstack([np.add.outer(np.arange(32), np.arange(32)) * 4] * 4).astype(np.uint8)
    assert np.abs(H.decode(0x2001, 32, 32, bc7(ramp)).astype(int) - ramp).max() < 20

    # ---- whole runs, with stand-ins for the two tools
    class Game:
        size, names = 1234, ['arc/fieldt1.trpak', 'arc/uitexicon.trpak', 'arc/ui_menu.arc.trpak']

        def __init__(s, files): s.list = files

        def files(s, only=None):
            for i, (pack, d) in enumerate(s.list):
                if only is None or (pack, i) in only: yield (pack, i), s.names[pack], d

    class Tools(H.Tools):
        """what the two programs do with their command lines, as they are given (texconv's list too), from the folder
        they run in. Both with Windows' code page: texconv reads its list in it, and the upscaler writes to no other"""
        calls, lost, broken, none, mute, gone, crash, used, bc, once = 0, (), (), False, False, (), (), (), set(), ()
        black, small_ok, blank = 0, False, False  # (only one picture in every <black> comes out right, the others black; the first try all the same)

        def __init__(s): s.log, s.up, s.enc, s.models, s.gpu = 'stand-in', ['up'], ['enc'], 'models', None

        def check(s, looks): pass

        def has(s, look): return look.model not in s.gone

        def run(s, cmd, cwd):
            arg = lambda k: cmd[cmd.index(k) + 1]
            assert os.path.isabs(cmd[0])
            dst = os.path.join(cwd, arg('-o'))
            if cmd[0].endswith('up'):
                src, x = os.path.join(cwd, arg('-i')), int(arg('-s'))
                if arg('-n') in s.crash: return
                s.calls += os.listdir(src) != ['t.png']
                s.used += (arg('-n'),)
                try: dst.encode('mbcs' if os.name == 'nt' else 'utf-8')
                except UnicodeEncodeError: return  # (it crashes)
                for i, f in enumerate(sorted(os.listdir(src))):
                    with Image.open(os.path.join(src, f)) as im: a = np.asarray(im)
                    if s.none or (a.shape[1] in s.lost and f != 't.png'): continue
                    if s.black and i % s.black != s.black - 1 and not (f == 't.png' and s.small_ok): a = a * 0
                    Image.fromarray(H.resize(a, a.shape[1] * x, a.shape[0] * x)).save(os.path.join(dst, f))
                return
            with open(os.path.join(cwd, arg('-flist')), 'rb') as f: files = f.read().decode('cp1252').split()
            dxgi = {v: k for k, v in H.DXGI_NAME.items()}[arg('-f')]
            s.bc = s.bc | {arg('-bc') if '-bc' in cmd else ''}
            for f in files:
                f = os.path.join(cwd, f)
                if s.mute or not os.path.exists(f): continue
                if os.path.basename(f) in s.once: s.once = (); continue
                w, h, src, _ = H.dds_info(f)
                assert src in (28, 29)
                n = max(w, h).bit_length() if arg('-m') == '0' else 1
                quick = '-bc' in cmd and dxgi in (98, 99)  # (another file than the normal one)
                d = H.dds_header(w, h, dxgi, n, 0) + (b'\6' if quick else b'\7') * H.dds_size(w, h, dxgi, n)
                if f.endswith('in/t.dds') and not s.blank:
                    with open(f, 'rb') as o: d = d[:148] + bc7(np.frombuffer(o.read()[148:], np.uint8).reshape(h, w, 4))
                with open(os.path.join(dst, os.path.basename(f)), 'wb') as o: o.write(d[:-1] if os.path.basename(f) in s.broken else d)

    bc1, grey = solid_bc1(64, 64, 7), blocks(0x1d, 32, 32, 1)
    game = Game([(0, trmtr(('Opaque', False, [('BaseColorMap', 'wall', 1, 1), ('BaseColorMap', 'flat', 1, 1), ('NormalMap', 'n', 1, 1)]))),
                 (0, bntx('wall', 0x1a06, 64, 64, bc1)), (0, rgba8('flat', np.full((32, 32, 4), 90, np.uint8))),
                 (0, bntx('n', 0x2001, 64, 64, blocks(0x20, 64, 64, 1))), (1, rgba8('icon1', noise(64, 32), LINEAR)),
                 (1, rgba8('icon2', noise(32, 32), LINEAR)), (2, bntx('shape', 0x1d01, 32, 32, grey, H.WHITE_R))])
    # (a SARC's textures are the UI's: here a BNTX stands in for it)
    kind = H.kind
    H.kind = lambda pack, fmt, sarc: kind(pack, fmt, sarc or 'ui_menu' in pack)
    # (a player's folder with an accent, and one in Japanese where the drive has short names for it)
    home = os.path.join(tmp, 'José あ')
    os.makedirs(home)
    if os.name == 'nt' and not H.short_name(home).isascii(): home = os.path.join(tmp, 'José'); os.makedirs(home)
    out, work, prog = (os.path.join(home, n) for n in ('pack', 'work', 'progress'))

    def maker(tools): return H.Maker(game, nat, tools, out, work, progress=H.Progress(prog), threads=2)

    def run(tools, again=False):
        mk = maker(tools)
        todo = mk.select()
        assert sorted(j[0].name for j in todo) == ['flat', 'icon1', 'icon2', 'shape', 'wall']
        return mk.run(todo, again), mk
    rc, mk = run(Tools())
    assert open(prog).read().split() == ['done', '5', '5', '0', '100']
    assert open(os.path.join(out, '.made')).read().split() == ['1234', H.REVISION, '4', '0', 'part', '-', '0', 'great']
    name = {j[0].name: mk.file(j[0]) for j in mk.select()}
    assert rc == 0 and mk.made == 4 and mk.flat == 1 and not mk.failed and not os.path.exists(work)
    assert {n: H.dds_info(f) for n, f in name.items()} == {
        'wall': (128, 128, 72, 8), 'icon1': (128, 64, 98, 8), 'icon2': (64, 64, 98, 7), 'shape': (64, 64, 80, 1), 'flat': None}
    d = open(name['wall'], 'rb').read()
    assert d.endswith(b''.join(bc1))  # (the game's own levels, as they are, under the new one)
    assert not [f for f in os.listdir(out) if not f.endswith('.dds') and f not in ('.recipe', '.made', '.models', '.older')]

    # (stopped half way: what is whole stays, what was cut or half written is made again)
    os.remove(name['icon1'])
    with open(name['shape'], 'r+b') as f: f.truncate(200)
    cut = [name['icon2'] + '.part', os.path.join(out, '.' + os.path.basename(name['icon2'])[:16] + '.part')]
    for f in cut: open(f, 'wb').close()
    before = os.stat(name['wall']).st_mtime_ns
    told, tell = [], H.Progress.__call__
    H.Progress.__call__ = lambda s, *a, **k: (told.append(a), tell(s, *a, **k))
    rc, mk = run(Tools())
    H.Progress.__call__ = tell
    first = next(a for a in told if a[0] == 'make')  # (the percent goes on where it was: two are there)
    assert first[1:4] == (2, 5, 0) and 30 < first[4] < 70, first
    assert rc == 0 and mk.made == 2 and H.dds_info(name['icon1']) and H.dds_info(name['shape'])
    assert os.stat(name['wall']).st_mtime_ns == before and not any(map(os.path.exists, cut))

    # (one picture the upscaler never makes, one file the encoder cuts: named, counted, and the rest is there)
    for f in name.values():
        if os.path.exists(f): os.remove(f)
    bad = Tools()
    bad.lost = (64,)  # (icon1's width)
    mk = maker(bad)
    todo = [j for j in mk.select() if j[0].name in ('icon1', 'icon2', 'shape')]
    assert mk.run(todo) == 2 and len(mk.failed) == 1 and mk.made == 2 and bad.calls == 3
    assert open(prog).read().split() == ['done', '2', '3', '1', '100']
    bad = Tools()
    bad.broken = ('t00001.dds',)  # (the second of the icons)
    rc, mk = run(bad, again=True)
    assert rc == 2 and mk.failed and all('no whole file' in w for _, w in mk.failed)
    rc, mk = run(Tools())
    assert rc == 0 and all(H.dds_info(f) for n, f in name.items() if n != 'flat')
    once = Tools()
    once.once = ('t00001.dds',)  # (one of the encoders that run at once made nothing: its files are asked for again)
    rc, mk = run(once, again=True)
    assert rc == 0 and mk.made == 4 and not once.once
    # (one the upscaler never makes, alone in its batch: it is that texture's fault, the tool works)
    wall = [j for j in mk.select() if j[0].name == 'wall']
    bad = Tools()
    bad.lost = (96,)  # (its width, with what is put around it)
    rc, mk = run(bad, again=True)
    assert rc == 2 and [p.name for p, _ in mk.failed] == ['wall'] and H.dds_info(name['wall'])

    # (--work with something else in it: only what is ours goes)
    os.makedirs(work)
    open(os.path.join(work, 'mine.txt'), 'wb').close()
    assert run(Tools(), again=True)[0] == 0 and os.listdir(work) == ['mine.txt']

    def stops(code, f):
        try: f()
        except H.Stop as e: assert e.args[0] == code, e.args
        else: raise AssertionError('went on')
    # (an upscaler that makes nothing at all, no room, a full disk, a missing tool: the run ends, with its own code)
    # (a folder of textures without our mark is somebody else's pack)
    os.rename(out, out + '2')
    os.makedirs(out)
    open(os.path.join(out, '0123456789abcdef.dds'), 'wb').close()
    stops(7, lambda: run(Tools()))
    assert os.listdir(out) == ['0123456789abcdef.dds']
    shutil.rmtree(out)
    os.rename(out + '2', out)
    none = Tools()
    none.none = True
    stops(5, lambda: run(none, again=True))
    usage = shutil.disk_usage
    shutil.disk_usage = lambda d: usage(d)._replace(free=1 << 20)
    stops(3, lambda: run(Tools(), again=True))
    shutil.disk_usage = usage
    stops(3, lambda: maker(Tools()).fail(todo[0][0], OSError(28, 'no space')))
    stops(4, lambda: H.Tools(tmp).check(H.LOOKS.values()))
    mute = Tools()
    mute.mute = True
    stops(6, lambda: run(mute, again=True))
    blank = Tools()
    blank.blank = True  # (files of the right size with nothing right in them)
    stops(6, lambda: run(blank, again=True))
    assert mute.calls == 0  # (known from the first try, before any texture)
    # (the encoder stops working after the first try: not one failed texture after the other to the end)
    late = Tools()
    works = late.works
    late.works = lambda *a, **k: works(*a, **k) if not late.mute else False
    enc, late.encode = late.encode, lambda work, files, *a: (setattr(late, 'mute', not files[0].endswith('in/t.dds')), enc(work, files, *a))
    assert os.path.exists(os.path.join(out, '.made'))
    stops(6, lambda: run(late, again=True))
    assert not os.path.exists(os.path.join(out, '.made'))  # (not finished: not said to be)

    # (a graphics card that writes black: known from the first try. One that only does so with larger pictures: after the
    # first of them. Most of them failed is no finished pack, a few are)
    many = Game([(1, rgba8(f'i{n}', noise(32, 32), LINEAR)) for n in range(80)])
    kept, game = game, many
    for black, small_ok, code, begun in ((999, False, 5, 0), (999, True, 5, 1), (2, True, 0, 1), (3, True, 5, 1)):
        t = Tools()
        t.black, t.small_ok = black, small_ok
        mk = maker(t)
        todo = mk.select()
        if code: stops(code, lambda: mk.run(todo, again=True))
        else: assert mk.run(todo, again=True) == 2 and len(mk.failed) == 40
        assert t.calls == begun and os.path.exists(os.path.join(out, '.made')) == (not code), (black, t.calls)
        if not code: os.remove(os.path.join(out, '.made'))
    # (a tool that stops working when most of the pack is there: ten failures are few, but nothing at all comes out of it)
    for code, kw in ((5, {'black': 999}), (6, {'mute': True})):
        mk = maker(Tools())
        todo = mk.select()
        assert mk.run(todo) == 0
        for p, _, _ in todo[:10]: os.remove(mk.file(p))
        t = Tools()
        t.__dict__.update(kw)
        real = t.works
        t.works = lambda work, look=None, dxgi=None, n=[0]: n.__setitem__(0, n[0] + 1) or n[0] < 3 or real(work, look, dxgi)
        mk = maker(t)
        stops(code, lambda: mk.run(mk.select()))
        assert len(mk.failed) == 0 or code == 5, mk.failed
    game = kept

    # (the city's model not there, or crashing: made with the upscaler's own)
    for kw in ({}, {'gone': (H.NOMOS,)}, {'crash': (H.NOMOS,)}):
        t = Tools()
        t.__dict__.update(kw)
        mk = maker(t)
        assert mk.run(wall, again=True) == 0 and set(t.used) == {H.PLUS if kw else H.NOMOS}, (kw, t.used)
        assert (H.NOMOS in open(os.path.join(out, '.recipe')).read()) == (not kw) and H.LOOKS['city'].model == H.NOMOS
        assert open(os.path.join(out, '.made')).read().split()[6] == ('1' if kw else '0')
    # (a later run leaves it at that; asked to, and with the model there, it makes only that one again)
    def again(redo, **kw):
        t = Tools()
        t.__dict__.update(kw)
        mk = maker(t)
        mk.redo = redo
        return mk.run(mk.select()), mk.made, open(os.path.join(out, '.made')).read().split()[6]
    run(Tools())
    assert again(False) == (0, 0, '1') and again(True, gone=(H.NOMOS,)) == (0, 0, '1')
    assert again(True) == (0, 1, '0') and again(True) == (0, 0, '0')
    assert again(True, gone=(H.NOMOS,)) == (0, 0, '0')  # (and never the other way round)
    # (--quality: "good" makes the city with the fast model and quick BC7, and the folder says so, for the next run)
    real, tools = (H.Game, H.Tools), []
    H.Game, H.Tools = lambda *a: game, lambda *a: tools.append(Tools()) or tools[-1]
    def quality(*args):
        """of a run: how often the upscaler worked, the BC7 asked for ("": the normal one), and then the city's model, .made's end"""
        assert H.main('', out, None, lambda p: (b'', b''), None, [*args, '--work', work]) == 0
        with open(os.path.join(out, '.models')) as f: models = dict(l.split() for l in f)
        with open(os.path.join(out, '.made')) as f: made = f.read().split()
        return tools[-1].calls, *tools[-1].bc, models[os.path.basename(name['wall'])[:16]], made[6:]
    shutil.rmtree(out)
    fast = H.FAST + '/good'
    assert quality('--quality', 'good') == (2, 'q', fast, ['0', 'good']) and H.begun_with(out) == 'good'
    os.remove(name['wall'])
    assert quality() == (1, 'q', fast, ['0', 'good'])  # (stopped and gone on with: as it was begun)
    # (the other one chosen: what is there stays; with --redo the city is made again, and what quick BC7 encoded; that is
    # all but the shapes. It takes the place of what is there: no more space is asked for than the work files', and for 'flat',
    # which is never written, 5.7 kB)
    was = {n: os.stat(name[n]).st_mtime_ns for n in ('wall', 'icon1', 'icon2', 'shape')}
    assert quality('--quality', 'great') == (0, '', fast, ['3', 'great']) and H.begun_with(out) == 'great'
    usage, H.shutil.disk_usage = H.shutil.disk_usage, lambda d: usage(d)._replace(free=H.Maker.WORK + 6000)
    try: assert quality('--quality', 'great', '--redo') == (2, '', H.NOMOS, ['0', 'great'])
    finally: H.shutil.disk_usage = usage
    assert [n for n in was if os.stat(name[n]).st_mtime_ns != was[n]] == ['wall', 'icon1', 'icon2']
    # (from great to good: the better one stays, what is missing is made as good)
    os.remove(name['icon1'])
    assert quality('--quality', 'good') == (1, 'q', H.NOMOS, ['1', 'good'])
    assert quality('--quality', 'great', '--redo') == (1, '', H.NOMOS, ['0', 'great'])
    assert H.main('', out, None, None, None, ['--quality', 'best']) == 1
    H.Game, H.Tools = real

    # (the weights come alone: described by x4plus's file, and nobody else's is written over)
    models = os.path.join(home, 'models')
    os.makedirs(models)
    t = H.Tools(home, models)
    assert not t.has(H.LOOKS['city'])
    for f in (H.NOMOS + '.bin', H.PLUS + '.param', H.PLUS + '.bin'):
        with open(os.path.join(models, f), 'w') as o: o.write(f)
    assert t.has(H.LOOKS['city']) and open(os.path.join(models, H.NOMOS + '.param')).read() == H.PLUS + '.param'

    # (what was asked for is written down: a part of the game is not taken for all of it)
    real, H.Game, H.Tools = (H.Game, H.Tools), lambda *a: game, lambda *a: Tools()
    for args, says in ((['--only', 'ui', '--lang', 'ger'], ['ui', 'eng,ger']), (['--sample', '2'], ['part', '-']), ([], ['all', '-'])):
        assert H.main('', out, None, lambda p: (b'', b''), None, args + ['--work', work]) == 0
        assert open(os.path.join(out, '.made')).read().split()[4:6] == says
    assert H.main('', out, None, None, None, ['--sample', 'x']) == 1 and H.main('', out, None, None, None, ['--model', 'town=x']) == 1
    H.Game, H.Tools = real

    # (a mod's file cut off anywhere: left out, never the end of the run)
    whole = bntx('cut', 0x0b06, 64, 64, [noise(64, 64).tobytes()])
    log, H.log = H.log, lambda *a: None
    for n in range(0, len(whole), 37):
        for _, t in H.textures_in(whole[:n], 'mods/x.bntx'):
            nat.name(t.data, len(t.data))
            try: H.Job(H.Pic(0, 'cut', t.fmt, t.w, t.h, t.mips, bytes(t.order), '', (0, 0), 0), 'icon', None, t, nat)
            except (ValueError, IndexError, H.struct.error): pass
    H.log = log

    # (two runs into one folder: the second says so and touches nothing, not even the first one's progress. A lock goes
    # with its process, however that ends)
    lock = out + '.lock'
    with open(prog, 'w') as f: f.write('make 1 2 0 50')
    Hold = H.Lock.__init__.__defaults__
    H.Lock.__init__.__defaults__ = (0.2,)
    with H.Lock(lock):
        assert H.main('', out, None, None, None, ['--work', work, '--progress', prog]) == 9 and open(prog).read() == 'make 1 2 0 50'
    H.Lock.__init__.__defaults__ = Hold
    code = f'import sys, time; sys.path.insert(0, {os.path.dirname(H.__file__)!r}); import hd_pack as H; l = H.Lock({lock!r}); print("held", flush=True); time.sleep(60)'
    p = H.subprocess.Popen([sys.executable, '-c', code], stdout=H.subprocess.PIPE)
    assert p.stdout.readline().strip() == b'held'
    stops(9, lambda: H.Lock(lock, 0.2))
    p.kill()
    p.wait()
    H.Lock(lock).close()
    assert os.name != 'nt' or not os.path.exists(lock)

    # (a folder the upscaler can't name, on a drive without short names: said as it is, and nobody blames the driver)
    if os.name == 'nt':
        short, H.short_name = H.short_name, os.path.abspath
        far = os.path.join(tmp, 'Κώστας あ', 'work')
        assert not H.writable_name(far) and H.writable_name(tmp)
        stops(8, lambda: H.Maker(game, nat, Tools(), out, far, threads=2).run(wall, again=True))
        H.short_name = short

    # (the time left: this run's own pace, not told too early, and after a change of pace the new one)
    t = [(0, 500), (30, 540)]
    assert H.time_left(t, 1000) is None and H.time_left([(0, 500), (90, 505)], 1000) is None
    assert H.time_left(t + [(100, 600)], 1000) == 400
    slow = [(60 * i, 10 * i) for i in range(11)] + [(600 + 60 * i, 100 + 5 * i) for i in range(1, 21)]
    assert H.time_left(slow, 1000) == 9600, H.time_left(slow, 1000)

    # ---- a player's own textures in the pack's folder, under our names: neither replaced nor deleted
    full = lambda again=False, t=None: run(t or Tools(), again)
    def dds(w, h, depth=0): return bytearray(H.dds_header(w, h, 98, 1, H.dds_size(w, h, 98, 1)) + b'\5' * H.dds_size(w, h, 98, 1))
    def put(path, data, t=None):
        with open(path, 'wb') as f: f.write(data)
        if t: os.utime(path, (t, t))
    def get(path):
        with open(path, 'rb') as f: return f.read()
    shutil.rmtree(out)
    assert full()[0] == 0
    pack = {n: name[n] for n in ('wall', 'icon1', 'icon2', 'shape')}
    assert {H.made_by(f) for f in pack.values()} == {'ours'} and not get(os.path.join(out, '.older'))
    mine, conv = dds(32, 32), dds(256, 256)
    conv[24] = 1  # (texconv's header: depth 1)
    put(name['icon1'], mine), put(name['wall'], conv)
    assert H.made_by(name['icon1']) == 'older' and H.made_by(name['wall']) is None
    for again, made in ((False, 0), (True, 2)):
        t = Tools()
        rc, mk = full(again, t)
        assert t.calls == bool(made)  # (icon2; nothing is enlarged for a file that stays)
        assert rc == 0 and mk.made == made and len(mk.stay) == 2 and get(name['icon1']) == mine and get(name['wall']) == conv
    # (put there while the pack is made; nothing but zeros, after a power cut, is nobody's)
    put(name['shape'], bytes(500))
    late = Tools()
    late.enlarge = lambda look, work, *a: (put(name['icon2'], mine), H.Tools.enlarge(late, look, work, *a))
    os.remove(name['icon2'])
    rc, mk = full(t=late)
    assert rc == 0 and mk.made == 1 and get(name['icon2']) == mine and H.made_by(name['shape']) == 'ours'

    # (a pack of a version without the mark: known by header and time, once. The player's have the same header here)
    def bare():
        shutil.rmtree(out)
        assert full()[0] == 0
        for f in ('.models', '.older'): os.remove(os.path.join(out, f))
        t = int(os.stat(os.path.join(out, '.made')).st_mtime) - 90000
        for n, f in pack.items():
            d = get(f)
            put(f, d[:32] + bytes(44) + d[76:], t + 500)
        put(name['icon1'], mine, t - 5000)  # (downloaded long ago)
        put(name['wall'], get(name['wall'])[:-9], t + 600)  # (ours, cut)
        for f, d in (('.recipe', 0), ('.made', 1000)): os.utime(os.path.join(out, f), (t + d, t + d))
        return t
    t = bare()
    rc, mk = full()
    listed = {l.split()[0]: int(l.split()[1]) for l in get(os.path.join(out, '.older')).decode().split('\n') if l}
    assert listed == {os.path.basename(pack[n])[:16]: t + (600 if n == 'wall' else 500) for n in ('wall', 'icon2', 'shape')}, listed
    assert rc == 0 and mk.made == 1 and H.made_by(name['wall']) == 'ours' and get(name['icon1']) == mine
    put(name['icon2'], mine)  # (put there since: listed, but of another time)
    assert full()[1].made == 0 and get(name['icon2']) == mine

    # Remove, in the start screen: the same rule, in its own words
    cxx = os.environ.get('CXX') or next(c for c in ('clang++', 'g++', 'c++') if shutil.which(c))
    exe = os.path.join(tmp, 'remove.exe')
    with open(os.path.join(tmp, 'remove.cpp'), 'w') as f:
        f.write('#include "hdpack_files.h"\nint main(int n, char **v) { if (n == 2) return hdpf_older("pack").empty(); if (n > 2) { '
                'const HdpfPack p = hdpf_look("pack", v[1], false); const HdpfPlan q = hdpf_plan(p, *v[2] == 49, *v[3] == 49, v[4]); '
                'printf("%d%d%d%d %.2f", q.have, q.part, q.redo, q.mend, hdpf_left(p, 7.9, atof(v[5]), v[4])); return 0; } '
                'HdpfRemoved r = hdpf_remove("pack", [] { return false; }); printf("%d %lld", r.ok, r.left); }\n')
    ui = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), 'runtime', 'ui')
    subprocess.check_call([cxx, '-std=c++20', '-O1', '-Wall', '-I', ui, os.path.join(tmp, 'remove.cpp'), '-o', exe])
    left = lambda: sorted(os.listdir(out)) if os.path.isdir(out) else None
    def remove(): return subprocess.run([exe], cwd=home, stdout=subprocess.PIPE, text=True, check=True).stdout
    shutil.rmtree(out)
    assert full()[0] == 0 and remove() == '1 0' and left() is None and remove() == '0 0'
    assert full()[0] == 0
    put(name['icon1'], conv), put(name['shape'], bytes(9)), put(os.path.join(out, '.0123456789abcdef.part'), b'x'), put(os.path.join(out, 'a.PNG'), b'x')
    assert remove() == '1 2' and left() == sorted(['a.PNG', os.path.basename(name['icon1'])]) and get(name['icon1']) == conv
    stops(7, full)  # (what is left there is a player's folder now)
    bare()
    H.older(out)
    ours = get(os.path.join(out, '.older'))
    os.remove(os.path.join(out, '.older'))
    assert subprocess.run([exe, 'older'], cwd=home).returncode == 0 and get(os.path.join(out, '.older')) == ours and ours
    os.remove(os.path.join(out, '.made'))  # (as after a removal that was cut short: the list is there already)
    put(name['icon2'], conv[:24] + bytes(1) + conv[25:])  # (put there since: our header and listed, but of another time)
    assert remove() == '1 2' and left() == sorted(os.path.basename(name[n]) for n in ('icon1', 'icon2')) and get(name['icon1']) == mine
    shutil.rmtree(out)

    # What it offers to do with a pack, and what comes of it. Great asked for gives the great pack, whatever was made before
    def offer(all, good, lang='eng', have=0):
        r = subprocess.run([exe, H.REVISION, str(int(all)), str(int(good)), lang, str(have)], cwd=home, stdout=subprocess.PIPE, text=True, check=True).stdout.split()
        return ''.join(w for w, x in zip(('have ', 'part ', 'redo ', 'mend '), r[0]) if x == '1').strip(), float(r[1])
    def press(all, good, lang='eng'):
        """the button, as launcher_hdpack.h hdp_make() starts the maker"""
        redo = 'redo' in offer(all, good, lang)[0]
        args = ['--lang', lang] + (['--quality', 'good' if good else 'great'] if all else ['--only', 'ui']) + ['--redo'] * redo
        assert H.main('', out, None, lambda p: (b'', b''), None, [*args, '--work', work]) == 0
    real, H.Game, H.Tools = (H.Game, H.Tools), lambda *a: game, lambda *a: Tools()
    assert offer(True, False) == ('', 7.9)
    press(True, False)
    def files():
        """the pack's textures, and what .models says of them"""
        with open(os.path.join(out, '.models')) as f: how = dict(l.split() for l in f)
        return {n: (get(f), how[os.path.basename(f)[:16]]) for n, f in pack.items()}
    great = files()
    assert offer(True, False)[0] == offer(True, True)[0] == offer(False, False)[0] == 'have' and offer(True, False, 'ger')[0] == ''
    # (the textures that are one picture twice, wrong in the packs up to v0.1.34, #498: gone, or filled in one channel, a
    # finished pack is to be repaired; one that is right, or a player's own, is left alone)
    twice = [os.path.join(out, '%016x.dds' % h) for h in sorted(H.SAME)]
    def bc5(first, mark=True):
        return H.dds_header(8, 8, 83, 1, H.dds_size(8, 8, 83, 1), H.MARK if mark else b'') + (bytes([first, 0]) + bytes(14)) * 4
    with open(os.path.join(out, '.models'), 'a') as f: f.writelines(f'{h:016x} none\n' for h in H.SAME)
    assert offer(True, False)[0] == offer(True, True)[0] == offer(False, False)[0] == 'part mend'
    assert offer(True, False, 'ger')[0] == '' and offer(True, False, 'fre', 7.93)[1] == 0.25  # (another language is more than these)
    for f in twice: put(f, bc5(0))
    assert offer(True, False)[0] == offer(False, False)[0] == 'have'
    for f in twice:
        put(f, bc5(255))
        assert offer(True, False)[0] == 'part mend'
        put(f, bc5(255, False))  # (no mark, and put there since)
        assert offer(True, False)[0] == 'have'
        d = bc5(255, False)
        put(f, d[:28] + b'\x07' + d[29:])  # (another program's)
        assert offer(True, False)[0] == 'have'
        put(f, bc5(0))
    os.remove(twice[0]), os.rename(os.path.join(out, '.models'), os.path.join(out, '.m'))  # (a version before .models made it)
    assert offer(True, False)[0] == 'part mend'
    shutil.rmtree(out)
    press(True, True)
    assert offer(True, True)[0] == 'have' and offer(True, False)[0] == 'have redo' and offer(False, False)[0] == 'have'
    with open(os.path.join(out, '.models')) as f: listed = f.read()
    with open(os.path.join(out, '.models'), 'a') as f: f.write(f'{H.MOVE_MASK:016x} none\n')  # (the mask gone, and "great" is asked for)
    assert offer(True, True)[0] == offer(True, False)[0] == 'part mend'  # (the repair first)
    with open(os.path.join(out, '.models'), 'w') as f: f.write(listed)
    assert offer(True, False, 'ger')[0] == 'redo' and [n for n, f in files().items() if f == great[n]] == ['shape']
    # (everything as good, stopped; the menus alone, to the end; everything as great: .made says only what the menus' run did)
    os.remove(os.path.join(out, '.made')), os.remove(name['icon1'])
    assert offer(True, False)[0] == 'part redo' and offer(True, True)[0] == offer(False, False)[0] == 'part'
    press(False, False)
    assert offer(False, False)[0] == 'have' and offer(True, True)[0] == '' and offer(True, False)[0] == 'redo'
    # (a texture of another game language, made as good: this pack is whole without it, and doesn't ask for ever)
    put(os.path.join(out, '00000000000000aa.dds'), get(name['icon1']))
    with open(os.path.join(out, '.models'), 'a') as f: f.write(f'{"aa":0>16} {H.FAST}/good\n')
    press(True, False)
    assert files() == great and offer(True, False)[0] == 'have' and offer(True, False, 'ger')[0] == 'redo'
    # (one of the player's own in the place of one made as good is not made again either)
    put(os.path.join(out, '00000000000000aa.dds'), conv)
    assert offer(True, False, 'ger')[0] == ''
    # (space: the whole less what is there; other languages' lettering comes on top)
    assert offer(True, False, 'eng', 7.93)[1] == 0.1 and offer(True, False, 'fre', 7.93)[1] == 0.25 and offer(True, False, 'eng', 1.4)[1] == 6.5
    press(True, False, 'ger')
    assert offer(True, False, 'fre', 8.4)[1] == 0.25 and offer(True, False, 'ger', 8.16)[1] == 0.1
    H.Game, H.Tools = real
    shutil.rmtree(out)

    # (an antivirus that has a work file open, of the first tries and of each batch: they go on in a new folder)
    held, holds = [], Tools()
    def hold(work, d):
        held.append(open(os.path.join(work, d, sorted(os.listdir(os.path.join(work, d)))[0]), 'rb'))
    enl, enc = holds.enlarge, holds.encode
    holds.enlarge = lambda look, work, src, dst: (hold(work, src), enl(look, work, src, dst))
    holds.encode = lambda work, files, dxgi, lv, dst: (hold(work, os.path.dirname(files[0])), enc(work, files, dxgi, lv, dst))
    ran = holds.run
    holds.run = lambda cmd, cwd: ('-flist' in cmd and held.append(open(os.path.join(cwd, cmd[cmd.index('-flist') + 1]), 'rb')), ran(cmd, cwd))
    try: rc, mk = full(t=holds)
    finally:
        for f in held: f.close()
    assert rc == 0 and mk.made == 4 and len(held) > 6
    assert full(True)[0] == 0 and os.listdir(work) == ['mine.txt']  # (what was held then is cleared by the next run)

    # (the steps of a run: each on its own thread and all in order, never more on their way than there are steps. One that
    # fails ends the run, and what the others wait for with it)
    seen, on, most = [], [0], [0]
    def first(i, _): on[0] += 1; most[0] = max(most[0], on[0]); return [i]
    def then(i, l): H.time.sleep(0.002 * (i % 3)); return l + [H.threading.get_ident()]
    for i, l in H.through([first, then, then], range(20), None): seen.append(i); on[0] -= 1; assert l[0] == i and len(set(l[1:])) == 2
    assert seen == list(range(20)) and most[0] == 3 and list(H.through([first], [], None)) == []
    real = object.__new__(H.Tools)  # (the real one's own run() and end(), with a program that would go on for a minute)
    real.running = set()
    def wait(i, _): real.run([sys.executable, '-c', 'import time; time.sleep(60)'], tmp)
    def fail(i, _):
        while not real.running: H.time.sleep(0.01)
        raise H.Stop(3, 'full')
    began = H.time.time()
    pools = [lambda i, _: wait(i, _) if i else None, lambda i, _: fail(i, _) if not i else None]
    stops(3, lambda: list(H.through(pools, range(4), real.end)))
    assert H.time.time() - began < 30 and not real.running
    stops(1, lambda: real.run([sys.executable, '-c', ''], tmp))

    # (large pictures wait for each other)
    room, most, now, lock = H.Room(4 << 20), [0], [0], H.threading.Lock()
    def big(n):
        with room.of(n):
            with lock: now[0] += n; most[0] = max(most[0], now[0])
            H.time.sleep(0.01)
            with lock: now[0] -= n
    with H.concurrent.futures.ThreadPoolExecutor(6) as pool: list(pool.map(big, [4 << 20, 1 << 20, 9 << 20] * 4))
    assert most[0] == 9 << 20, most
finally:
    shutil.rmtree(tmp, ignore_errors=True)
print('PASS: HD pack - selection, colour under alpha 0, cut-out edges, tiling, shapes, formats and levels, stopped and failed runs, the two qualities, a player\'s own files')
