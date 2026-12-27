# Makes runtime/nvn/shader_variants_za_files.txt: the pipelines Pokémon Z-A's own files describe, for the shader
# preparation (runtime/nvn/shader_prep.h). shader_variants_za.txt holds what somebody met in play; a move, a Pokémon or
# a street nobody recorded was built at its first draw. The files name nearly all of it, and this reads it out of them:
#   effects    each emitter names its vertex / fragment shader pair (one variation of the shader container in its file),
#              its draw path (the target it is drawn into), its blend type, and how it cuts out transparent parts
#   materials  each material names its shader and that shader's options; the shader's description (.trsha) turns the
#              options into a key, and lists for each key the variations (one for each set of the engine's own options:
#              deferred or not, instanced or not...); its transparency gives the blend state
#   layouts    the 2D layouts' (menus, HUD) and the program's own shaders: every pair, with the two blends menus use
# Not in the files: full-screen passes (lighting, post-processing). Their pairs are the engine's choice: recorded only.
# The rules (which value gives which state) are checked against the recorded list with --check: every record whose
# shaders are described here, and whether the list made here has it.
# The game makes the programs of the first and the last group a moment before it draws them, those of all materials at its
# start: the states of the former are marked, for the renderer to have them ready by then (shader_prep.h shader_prep_program).
# Only hashes of the shaders and pipeline state are written, as in the recorded list: no shader code, no game data.
# usage: python tools/za/shader_list.py --romfs extracted/romfs.bin --ooz ooz.dll [--main extracted/exefs/main]
#        [--check more_records.txt ...] [--out FILE]        (a developer's tool: ~10 s; needs lz4 for --main)
import argparse, collections, ctypes, mmap, os, re, struct, sys
from multiprocessing import Pool
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import trinity
from lod_mod import fnv as name_hash

NVN = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', 'runtime', 'nvn')
SHADERS = 'system_resource/gfx2/shader/NX64/env_ikkaku/%s/%s'
SHADER_PACKS = ['arc/system_resourcegfx2shaderNX64env_ikkaku%s.trpak' % x for x in (
    'materialstandard.bnsh', 'materialtransparent.bnsh', 'systemlight.bnsh', 'specialimgui.trsha')]
u16 = lambda d, o: struct.unpack_from('<H', d, o)[0]
u32 = lambda d, o: struct.unpack_from('<I', d, o)[0]
u64 = lambda d, o: struct.unpack_from('<Q', d, o)[0]


# ------------------------------------------------------------------ game files
def open_packs(romfs):  # data.trpfs, out of a RomFS image or a folder (prompt_textures.py open_game)
    if os.path.isdir(romfs):
        with open(os.path.join(romfs, 'arc', 'data.trpfs'), 'rb') as f:
            return memoryview(mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ))
    with open(romfs, 'rb') as f: img = memoryview(mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ))
    h = struct.unpack_from('<10Q', img, 0)
    files, o = img[h[7]:h[7] + h[8]], 0
    while o + 0x20 <= len(files):
        _, _, off, size, _, nl = struct.unpack_from('<IIQQII', files, o)
        if bytes(files[o + 0x20:o + 0x20 + nl]) == b'data.trpfs': return img[h[9] + off:h[9] + off + size]
        o += 0x20 + ((nl + 3) & ~3)
    sys.exit(f'error: {romfs}: no data.trpfs in it')


class Packs:
    def __init__(s, romfs, ooz):
        s.m, s.oodle = open_packs(romfs), trinity.Oodle(ooz)
        s.oodle.lib.ooz_fnv64.argtypes, s.oodle.lib.ooz_fnv64.restype = [ctypes.c_char_p, ctypes.c_size_t], ctypes.c_uint64
        s.fb = trinity.FB(s.m)
        root = s.fb.u64(8)
        t = s.fb.table(root + s.fb.u32(root))
        (s.n, s.off), (_, s.names) = s.fb.vec(t[1]), s.fb.vec(t[0])

    def code_hash(s, code): return s.oodle.lib.ooz_fnv64(bytes(code), len(code))

    def files(s, i):  # pack i's files: (name's hash, unpacked bytes)
        off = s.fb.u64(s.off + 8 * i)
        t = s.fb.table(off + s.fb.u32(off))
        (n, p), (_, names) = s.fb.vec(t[1]), s.fb.vec(t[0])
        for j in range(n):
            e = p + 4 * j
            f = s.fb.table(e + s.fb.u32(e))
            size = s.fb.u64(f[3]) if len(f) > 3 and f[3] else 0
            if size > 64 << 20: continue
            dn, dp = s.fb.vec(f[4])
            try: yield s.fb.u64(names + 8 * j), s.oodle.unpack(s.m[f[1]] if f[1] else 0xFF, size, s.m[dp:dp + dn])
            except ValueError: pass


class Table:  # a flatbuffer table of d by field number
    def __init__(s, d, p=None):
        s.d, s.fb = d, trinity.FB(d)
        s.t = s.fb.table(s.fb.u32(0) if p is None else p)
    def has(s, i): return i < len(s.t) and s.t[i]
    def byte(s, i): return s.d[s.t[i]] if s.has(i) else 0
    def u32(s, i): return s.fb.u32(s.t[i]) if s.has(i) else 0
    def str(s, i):
        if not s.has(i): return ''
        p = s.t[i] + s.fb.u32(s.t[i])
        return bytes(s.d[p + 4:p + 4 + s.fb.u32(p)]).decode('latin1')
    def vec(s, i): return s.fb.vec(s.t[i]) if s.has(i) else (0, 0)
    def tables(s, i):
        n, p = s.vec(i)
        return [Table(s.d, p + 4 * k + s.fb.u32(p + 4 * k)) for k in range(n)]


# ------------------------------------------------------------------ shader containers (BNSH)
def bnsh_all(d):  # where the containers start
    b = d.find(b'BNSH\0\0\0\0')
    while b >= 0:
        if b % 8 == 0 and d[b + 0xC:b + 0xE] == b'\xff\xfe' and d[(f := b + u16(d, b + 0x16)):f + 4] == b'grsc': yield b
        b = d.find(b'BNSH\0\0\0\0', b + 8)


def bnsh_programs(d, b, code_hash):  # the container's variations: (vertex, fragment code hash, vertex shader's inputs)
    c, seen, out = b + u16(d, b + 0x16) + 0x10, {}, []
    for v in range(u32(d, c + 0xC)):
        prog, h = b + u64(d, b + u64(d, c + 0x10) + 0x40 * v + 0x10), [0, 0]
        for k, stage in enumerate((0, 4)):  # (vertex, hull, domain, geometry, fragment, compute)
            pc = u64(d, prog + 8 + 8 * stage)
            if not pc: continue
            ctl, code = b + u64(d, b + pc + 8), b + u64(d, b + pc + 0x10)
            n = u32(d, ctl + 0x700) + u32(d, ctl + 0x6FC)  # (up to the end of its constants: shader_stage_hash)
            if (code, n) not in seen: seen[code, n] = code_hash(d[code:code + n])
            h[k] = seen[code, n]
        refl, names = u64(d, prog + 0x78), []
        st = u64(d, b + refl) if refl else 0
        if st and u64(d, b + st):  # (vertex stage: names in a dictionary, their locations)
            dic, slots = b + u64(d, b + st), b + u64(d, b + st + 0x38)
            for i in range(u32(d, dic + 4)):
                p = b + u64(d, dic + 0x20 + 0x10 * i)
                names.append((struct.unpack_from('<i', d, slots + 4 * i)[0], bytes(d[p + 2:p + 2 + u16(d, p)]).decode('latin1')))
        out.append((h[0], h[1], tuple(sorted(x for x in names if x[0] >= 0))))
    return out


# ------------------------------------------------------------------ a record without its shaders (shader_rec_format)
def state(a, s, c, d, m, blend='', k=0, x=''):
    on = blend != ''
    return f'f=0 a={a} s={s} c={c} d={d} n=1 m={m} b={int(on)} B={blend} k={k} t=2 p=1{x}'


STENCIL = ' x=1000000/0'  # (texture 24 is the stencil picture in some passes; not sampled: the preparation makes it one with the other)
SCENE, OTHERS = '3f,0,0,0,0,0,0,0', ',0,0,0,0,0,0,0'
# ------------------------------------------------------------------ effects (VFXB files, one section after another)
# The emitter's settings, by their place in its data: variation, mesh, draw path, blending, transparent parts
E_PROGRAM, E_MESH, E_PATH, E_BLEND_ON, E_BLEND, E_CUT = 0x914, 0x8C8, 0x764, 0x898, 0x89E, 0x931
E_BLENDS = {0: '0005060506010100', 1: '0005020502010100', 2: '0005020502030300'}  # normal, add, subtract
PATH_DISTORT, PATH_2D = (1, 2, 5), (4, 9)  # (the others: the scene)
MESH_FMT = {0x518: (0x22, 12), 0x515: (0x29, 8), 0x20E: (0x69, 4), 0x10B: (0x25, 4), 0x109: (0x0D, 2), 0x209: (0x0E, 2),
            0x300: (0x2E, 16), 0x112: (0x12, 4), 0x212: (0x13, 4), 0x512: (0x11, 4), 0x517: (0x16, 8), 0x115: (0x2A, 8)}  # -> NVN format, bytes
TWO_UVS = {0x0D: 0x25, 0x12: 0x2A, 0x11: 0x29}  # (two sets of texture coordinates are bound as one)


def sections(d, o, depth=0):
    while True:
        magic, (size, child, nxt, _, data) = bytes(d[o:o + 4]), struct.unpack_from('<5I', d, o + 4)
        yield magic, o, size, child, data
        if magic in (b'ESTA', b'ESET', b'EMTR'):
            if child != 0xFFFFFFFF and u16(d, o + 0x1C): yield from sections(d, o + child, depth + 1)
        elif depth: return
        if nxt in (0, 0xFFFFFFFF): return
        o += nxt


def effect_meshes(d, o, size, child, data):  # id -> [(name, format, offset)], stride
    names, ids, b = o + child, [], o + data
    p, end = names + u32(d, names + 0x14), names + 0x20 + u32(d, names + 4)
    while p < end:
        ids.append(u64(d, p))
        if not u32(d, p + 8): break
        p += u32(d, p + 8)
    out = {}
    for i, x in zip(ids, (x for x in range(b, min(b + size, len(d) - 4), 8) if d[x:x + 4] == b'FVTX')):
        at = []
        for k in range(u32(d, b + u64(d, x + 0x10) + 4)):
            q = b + u64(d, x + 8) + 16 * k
            nm = b + u64(d, q)
            at.append((bytes(d[nm + 2:nm + 2 + u16(d, nm)]).decode('latin1'), struct.unpack_from('>H', d, q + 8)[0], u16(d, q + 12)))
        out[i] = at
    return out


def effect_layout(inputs, mesh):  # -> a=, s= : the mesh's vertices, then one stream for each value a particle has
    a, s = [], []
    at = {n: (f, o) for n, f, o in mesh or []}
    if any(n == 'sysPosAttr' for _, n in inputs):
        if not mesh: at, stride = {'_p0': (0x300, 0), '_u0': (0x300, 0x30)}, 0x40  # (a stripe: made in play)
        elif any(f not in MESH_FMT for f, _ in at.values()): return None
        else: stride = max(o + MESH_FMT[f][1] for f, o in at.values()) + 3 & ~3
        s.append('%x/0' % stride)
    own = {'sysPosAttr': '_p0', 'sysTexCoordAttr': '_u0', 'sysNormalAttr': '_n0', 'sysVertexColor0Attr': '_c0'}
    for loc, n in inputs:
        a += ['0'] * (loc - len(a))
        if n in own:
            if own[n] not in at: a.append('0'); continue
            f, o = MESH_FMT[at[own[n]][0]][0], at[own[n]][1]
            if n == 'sysTexCoordAttr' and '_u1' in at: f = TWO_UVS.get(f, f)
            a.append('%x' % (f | o << 13))
        else:
            a.append('%x' % (0x2E | len(s) << 8)), s.append('10/1')
    return ','.join(a), ','.join(s)


def effects(d, code_hash):
    prog = [p for b in bnsh_all(d) for p in bnsh_programs(d, b, code_hash) if p[0]]
    emitters, meshes = [], {}
    for magic, o, size, child, data in sections(d, u16(d, 0x16)):
        if magic == b'EMTR': emitters.append(o + data)
        if magic == b'G3PR' and size: meshes = effect_meshes(d, o, size, child, data)
    if len(emitters) != len(prog): raise ValueError('%d emitters, %d programs' % (len(emitters), len(prog)))
    for e in emitters:
        vs, fs, inputs = prog[u32(d, e + E_PROGRAM)]
        lay = effect_layout(inputs, meshes.get(u64(d, e + E_MESH)))
        path, k = u32(d, e + E_PATH), int(d[e + E_CUT] == 2)
        blend = E_BLENDS.get(d[e + E_BLEND], E_BLENDS[0]) if d[e + E_BLEND_ON] else ''
        c, z = SCENE, '35'
        if path in PATH_DISTORT: c, blend, k = '29' + OTHERS, '0002060106010100', 0
        elif path in PATH_2D: c, z = '25' + OTHERS, '0'
        if blend: k = 0
        yield vs, fs, state(*(lay or ('', '')), c, z, 'f', blend, k), 'effects'


# ------------------------------------------------------------------ 2D layouts, the program's own shaders
USUAL, RARE = ('0005060506010100', '0005020502010100'), ('0005060506050500', '0001030103010100', '')
def layouts(d, code_hash, what='layouts'):
    for b in bnsh_all(d):
        for vs, fs, _ in bnsh_programs(d, b, code_hash):
            if not vs or not fs: continue
            program = what == 'program'  # (its full-screen copies too, and corners with a depth and a colour)
            for a, st in (('16', '8/0'), ('22', '1c/0'))[:1 + program]:
                for blend in USUAL if program else USUAL + RARE: yield vs, fs, state(a, st, '25', '0', 'f', blend), what
                for c in ('25', '25:25')[:2 * program]: yield vs, fs, state(a, st, c, '0', 'f'), what


# ------------------------------------------------------------------ materials
GBUFFER = '0,38,25,25,3f,0,0,0'
M_BLENDS = {'Blend': '0005060202010100', 'Add': '0005020202010100', 'BlendPreMultiAlpha': '0002060202010100'}
SAME_AS = {'IkCharacterTransparent': 'IkCharacter', 'IkCharacterTransparentInner': 'IkCharacter'}
Option = collections.namedtuple('Option', 'name values shift mask word default')


class Shader:  # its description: the options' places in the keys, the variations by key
    def __init__(s, t, programs):
        s.name = t.str(0)
        s.own, s.engine = ([Option(o.str(0), [v.str(0) for v in o.tables(1)], o.byte(5), o.u32(6), o.byte(4), o.byte(2))
                            for o in t.tables(i)] for i in (2, 3))
        s.nown = t.byte(5)
        words, (n, p) = s.nown + t.byte(6), t.vec(4)
        keys = [struct.unpack_from('<%dI' % words, t.d, p + 4 * words * i) for i in range(n // words)] if words else [()]
        if len(keys) != len(programs): raise ValueError(s.name)
        s.by_key = collections.defaultdict(list)
        for k, prog in zip(keys, programs): s.by_key[k[:s.nown]].append((k[s.nown:], prog))
    def key(s, options):
        k = [0] * s.nown
        for o in s.own:
            v = o.values.index(options[o.name]) if options.get(o.name) in o.values else o.default
            k[o.word] |= v << o.shift & o.mask
        return tuple(k)
    def engine_options(s, key):
        return {o.name: o.values[(key[o.word - s.nown] & o.mask) >> o.shift] for o in s.engine}


def materials(d, names):  # a material file's: (name, shader, its options, transparency)
    return {(m.str(0), s.str(0), tuple(sorted((v.str(0), v.str(1)) for v in s.tables(1))), m.str(15))
            for m in Table(d).tables(1) for s in m.tables(1) if s.str(0) in names}


# A vertex: position, normal, tangents, colours, texture coordinates (by kind and number: the location it is bound to).
# A mesh with bones: the first three come out of the skinning compute shader, each in a stream of its own.
LOCATION = {(1, 0): 0, (2, 0): 1, (3, 0): 3, (5, 0): 4, (6, 0): 5, (6, 1): 7, (6, 2): 9, (3, 1): 14}
VERTEX_FMT = {0x33: 0x22, 0x2B: 0x29, 0x30: 0x16, 0x14: 0x25, 0x36: 0x2E}
WITH_BONES, BONES = ['22', '169', '0', '269'], 'c/0,4/0,4/0,'


def mesh_layouts(d):  # a mesh file's: (material, a=, s=)
    out = set()
    for mesh in Table(d).tables(1):
        for decl in mesh.tables(3):
            at = {(a.u32(1), a.u32(2)): VERTEX_FMT.get(a.u32(3), 0) | a.u32(4) << 13 for a in decl.tables(0)}
            bones, stride = (7, 0) in at, decl.tables(1)[0].u32(0)
            a = list(WITH_BONES) if bones else []
            for (kind, n), v in sorted(at.items(), key=lambda x: LOCATION.get(x[0], 99)):
                loc = LOCATION.get((kind, n), 99)
                if loc == 99 or bones and kind <= 3: continue
                a += ['0'] * (loc - len(a)) + ['%x' % (v | (0x300 if bones else 0))]
            for part in mesh.tables(4): out.add((part.str(3), ','.join(a), (BONES if bones else '') + '%x/0' % stride))
    return out


def model_files(h, d):  # a model file's mesh and material files, by their names' hashes: next to it, in the same folder
    names = [x.decode() for x in re.findall(rb'[\w./]+\.tr(?:msh|mtr)(?=\0)', d)]
    own = re.sub(r'(_lod\d)?\.trmsh$', '.trmdl', next(x for x in names if x.endswith('.trmsh')))
    for c in reversed(own.encode()): h = h * pow(0x100000001B3, -1, 1 << 64) % (1 << 64) ^ c  # (the folder's: its hash without the name)
    out = ([], [])
    for x in names:
        k = h
        for c in x.encode(): k = (k ^ c) * 0x100000001B3 % (1 << 64)
        out[x.endswith('.trmtr')].append(k)
    return out


def material_states(sh, engine, how):  # -> (c, d, m, blend, k) of each pass a material's variation is drawn in
    deferred = engine.get('EnableDeferredRendering')
    if sh == 'Shadow': return [('0,3:3,0,0,0,0,0,0', '34', 'f0', '', k) for k in (0, 1)]
    if sh == 'DepthPrepass': return [('0' + OTHERS, '35', '0', '', 0)]
    if how == 'Mul': return [('38' + OTHERS, '35', '7', '0009010202010100', 0)]
    if how in M_BLENDS: return [] if deferred == 'True' else [(SCENE, '35', 'f', M_BLENDS[how], 0)]
    if deferred != 'False': return [(GBUFFER, '35', 'ffff0', '', k) for k in (0, 1)]  # (k: fading in or out)
    return [('38' + OTHERS, '35', 'f', '', 0)]  # (opaque, not deferred: into a picture of its own - portraits, mirrors)


# ------------------------------------------------------------------ all packs
def work(job):
    romfs, ooz, packs, names = job
    p, out, mats, meshes, models = Packs(romfs, ooz), set(), {}, {}, []
    marks = [struct.pack('<I', len(n)) + n.encode() + b'\0' for n in names]
    for i in packs:
        for h, d in p.files(i):
            if d[:4] == b'VFXB': out.update(effects(d, p.code_hash))
            elif d[:4] == b'SARC': out.update(layouts(d, p.code_hash))
            elif d[:4] in (b'BNSH', b'BNTX') or len(d) > 8 << 20: continue
            elif b'.trmbf\0' in d: meshes[h] = mesh_layouts(d)
            elif b'.trmsh\0' in d and b'.trmtr\0' in d: models.append(model_files(h, d))
            elif any(x in d for x in marks):
                try: mats[h] = materials(d, names)
                except (struct.error, IndexError, UnicodeDecodeError): pass  # (another kind of file that names a shader)
    return out, mats, meshes, models


def main_shaders(path, code_hash):  # the program's own (exefs/main: an NSO, its data compressed)
    import lz4.block
    raw = open(path, 'rb').read()
    for sg in (1, 2):
        off, _, size = struct.unpack_from('<III', raw, 0x10 + 16 * sg)
        part = raw[off:off + u32(raw, 0x60 + 4 * sg)]
        yield from layouts(lz4.block.decompress(part, size) if u32(raw, 0xC) >> sg & 1 else part, code_hash, 'program')


def records(path):  # G lines of a list -> (vs, fs, the rest)
    for l in open(path, encoding='utf-8'):
        if l[:2] == 'G ':
            _, vs, fs, rest = l.split(' ', 3)
            yield int(vs[3:], 16), int(fs[3:], 16), rest.strip()


def shaders(p):  # every material shader's description with its container's programs
    packs, files, out = {name_hash(x) for x in SHADER_PACKS}, {}, {}
    for i in range(p.n):
        if p.fb.u64(p.names + 8 * i) in packs: files.update(p.files(i))
    for d in files.values():
        if d[:4] == b'BNSH' or b'.bnsh\0' not in d: continue
        t = Table(d)
        c = next((c for g in ('material', 'special', 'system') if (c := files.get(name_hash(SHADERS % (g, t.str(1)))))), None)
        if c: s = Shader(t, bnsh_programs(c, 0, p.code_hash)); out[s.name] = s
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--romfs', default='extracted/romfs.bin')
    ap.add_argument('--ooz', required=True)
    ap.add_argument('--main', help="the game's program (exefs/main)")
    ap.add_argument('--check', action='append', default=[], metavar='FILE', help='more recorded lists (cache/shader_seen.txt)')
    ap.add_argument('--jobs', type=int, default=6)
    ap.add_argument('--out', default=os.path.join(NVN, 'shader_variants_za_files.txt'))
    a = ap.parse_args()
    p = Packs(a.romfs, a.ooz)
    sh = shaders(p)
    names = sorted(set(sh) | set(SAME_AS))
    recorded = list(dict.fromkeys(records(os.path.join(NVN, 'shader_variants_za.txt'))))
    known = list(dict.fromkeys(recorded + [r for f in a.check for r in records(f)]))
    found, mats, meshes, models = set(), {}, {}, []
    with Pool(a.jobs) as pool:
        for f, m, g, l in pool.imap_unordered(work, [(a.romfs, a.ooz, range(i, min(i + 64, p.n)), names) for i in range(0, p.n, 64)]):
            found |= f; mats.update(m); meshes.update(g); models += l
    use, of_model = set(), set()  # (shader, options, transparency) with the vertex layout it is drawn with
    for ms, mt in models:
        lay = collections.defaultdict(set)
        for h in ms:
            for part, x, y in meshes.get(h, ()): lay[part].add((x, y))
        for h in mt:
            of_model.add(h)
            for name, *m in mats.get(h, ()): use |= {(*m, *l) for l in lay[name]}
    alone = {tuple(m) for h in mats if h not in of_model for _, *m in mats[h]} - {u[:3] for u in use}
    common = collections.Counter((x, y) for g in meshes.values() for _, x, y in g).most_common(2)  # (materials put on models in play)
    use |= {(*m, *l) for m in alone for l, _ in common}
    print('%d models, %d material files, %d of no model: %d materials with a layout, %d alone' % (
        len(models), len(mats), len(set(mats) - of_model), len(use), len(alone)))
    for name, options, how, x, y in use:
        s = sh[SAME_AS.get(name, name)]
        for engine, (vs, fs, _) in s.by_key.get(s.key(dict(options)), []):
            for c, d, m, blend, k in material_states(s.name, s.engine_options(engine), how):
                found.add((vs, fs, state(x, y, c, d, m, blend, k), 'materials'))
                if c == SCENE or s.name == 'IkCharacter' and c == GBUFFER:
                    found.add((vs, fs, state(x, y, c, d, m, blend, k, STENCIL), 'materials'))
    if a.main: found |= set(main_shaders(a.main, p.code_hash))
    # ------------------------------------------------------------------ what the recorded lists confirm
    bare = lambda r: re.sub(r' x=\S+| [as]=\S*', '', r)
    have = collections.defaultdict(set)
    for vs, fs, rest, what in found: have[vs, fs].add((bare(rest), rest))
    rec = collections.defaultdict(set)
    for vs, fs, rest in known: rec[vs, fs].add(bare(rest))
    for what in ('effects', 'layouts', 'program', 'materials'):
        mine = {(vs, fs, bare(r)) for vs, fs, r, w in found if w == what}
        pairs = {r[:2] for r in mine}
        print('%-9s %6d pairs, %6d pipelines; recorded: %5d pairs, %5d pipelines' % (
            what, len(pairs), len(mine), len(pairs & set(rec)), sum(r[2] in rec.get(r[:2], ()) for r in mine)))
    for title, l in (('recorded list', recorded), ('other records', [r for r in known if r not in set(recorded)])):
        n = collections.Counter('same' if any(x[1] == re.sub(r' x=\S+', '', r) for x in have.get((v, f), ())) else
                                'other vertex layout' if any(x[0] == bare(r) for x in have.get((v, f), ())) else
                                'other state' if (v, f) in have else 'pair not in it' for v, f, r in l)
        print('%s: %d records, of them in this list: %s' % (title, len(l), dict(n)))
    # ------------------------------------------------------------------ the list
    pairs = collections.defaultdict(lambda: (set(), set()))  # states: made ahead when the game makes the program, or not
    for vs, fs, rest, what in found:
        later = what == 'materials' or what == 'layouts' and not any(f'B={b} ' in rest for b in USUAL)
        pairs[vs, fs][later].add(rest)
    count = collections.Counter(r for q in pairs.values() for r in q[0] | q[1])
    states = sorted(count, key=lambda r: (-count[r], r))
    number = {r: i for i, r in enumerate(states)}
    with open(a.out, 'w', encoding='utf-8', newline='\n') as f:
        f.write("# Pokémon Legends: Z-A 2.0.2: the pipelines the game's own files describe (tools/za/shader_list.py). Each \"= state\" is\n"
                '# a record of runtime/nvn/shader_prep.h without its shaders, numbered from 0; then the code hashes of a vertex and a\n'
                '# fragment shader and the states they are drawn with. After a ";": those not made ahead in play. No shader code.\n')
        for r in states: f.write('= %s\n' % r)
        for (vs, fs), q in sorted(pairs.items()):
            now, later = (','.join(str(n) for n in sorted(map(number.get, x))) for x in (q[0], q[1] - q[0]))
            f.write('%016x %016x %s\n' % (vs, fs, now + (later and ';' + later)))
    print('%s: %d records, %d pairs, %d states, %d KB' % (os.path.basename(a.out), sum(count.values()), len(pairs), len(states), os.path.getsize(a.out) >> 10))


if __name__ == '__main__': main()
