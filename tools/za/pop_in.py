# Pokémon Z-A's pop-in (F1 > People & Pokémon distance, City detail distance): the world's scene files say from how far away things
# come into being at all, which draw_dist.py's tables (how far away what exists is drawn, and in how much detail) don't:
#   OuterPlayerTrigger      a cylinder around each spawner (people, Pokémon, trainers, items: about 18,000 of them,
#                           nearly all 50 m wide): what it spawns appears once the player is inside
#   trinity_GridStremingGroup (the game's spelling)  {name, .., load distance, unload distance in m}: a piece of the
#                           world, loaded from its scene file when the player is that near (mostly 70 to 250 m)
#   trinity_ConditionalStreamingArea  {shape, centre, half its sizes to load, the same to unload}: a block of Lumiose (25 of
#                           200 x 200 m), its buildings and ground, loaded while the player is within 200 m of its centre
#                           on both axes. Until then one simple model stands there (t1_clod*); the buildings have no
#                           other detail steps, so neither draw_dist.py nor lod_mod.py reaches them
# Not all alike (limits()): what the game places as a challenge or a find keeps its distance, and the scenes that hold the
# spawners load as far as their things appear, whatever the loading distance (a spawner's things may stay for as long as
# its scene is loaded: with that alone further out, people would pile up behind a walking player).
# make() writes the scene files that hold them with those distances times the factors, everything else byte for byte,
# as loose files under out/romfs at their own paths (runtime/services/fs.c layers them, as draw_dist.py's). Nothing of
# the game is shipped: prompt_textures.py --popin (zaprompts) runs this on the player's own files.
#
# The paths: a pack names only its main file; the other scene files are known by their path's FNV-1a 64 hash alone. But
# scenes name each other ("../t1_wild_a0302_w01_pokemon_spawner_/t1_wild_a0302_w01_pokemon_spawner.trscn"), so every
# such name is tried in every folder known so far until nothing new turns up (558 of the 566 files on 2.0.2, 8 s).
# usage (from LASRecomp/): python tools/za/pop_in.py --ooz <ooz.dll> --romfs extracted/romfs --appear 2 --load 2 --out <dir>
import argparse, os, posixpath, re, struct, sys
import numpy as np
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import trinity
import lod_mod

REVISION = 2  # (in the sets' .made: one made by other rules is made again. runtime/settings.h POPIN_RULES)
GRID, TRIGGER, BLOCK = b'trinity_GridStremingGroup', b'OuterPlayerTrigger', b'trinity_ConditionalStreamingArea'
# the trigger's shape, a flatbuffer table {centre, radius, height, turn}: its vtable, then the table's own first word
SHAPE = struct.pack('<8H', 12, 36, 4, 16, 20, 24, 12, 0)
PRIME, M64 = 0x100000001b3, (1 << 64) - 1


def limits(path, appear, load):
    """the factors for one scene file, by its name (the game's own misspellings too): appear, load, the city's blocks"""
    name = posixpath.basename(path)
    if re.search(r'random_pop|royale|medal|trainer|dim_battle|ba_area|ba_battle|_a\d+_b\d+_placement', name): a = 1
    elif re.search(r'gim+i|item_ball', name): a = min(appear, 1.5)
    else: a = appear
    alive = re.search(r'pokemon|npc|item|gim+i|medal|royale|random_pop|_mob|spaw?n|sapwner', name)
    return a, a if alive else min(load, 2), load


def text(b, s, at):
    r = at + s.u32(at)
    return bytes(b[r + 4:r + 4 + s.u32(r)])


def scale_scene(d, appear, load, blocks=1):
    """d (a .trscn) with its spawn triggers times appear, its streaming distances times load and the sizes of a city
    block's area times blocks -> (bytes, triggers changed, groups and blocks changed); the size is kept"""
    out, n = bytearray(d), [0, 0]
    fb = trinity.FB(d)

    def objects(at, inside):
        cnt, p = fb.vec(at)
        for i in range(cnt):
            e = p + 4 * i
            t = fb.table(e + fb.u32(e))
            if len(t) < 2 or t[0] is None: continue
            typ, name = text(d, fb, t[0]), b''
            if t[1] is not None and typ in (b'trinity_SceneObject', b'trinity_CollisionComponent', GRID, BLOCK):
                vn, vp = fb.vec(t[1])
                b = bytes(d[vp:vp + vn])
                s = trinity.FB(b)
                ct = s.table(s.u32(0)) if typ != b'trinity_CollisionComponent' else []
                if typ == b'trinity_SceneObject':
                    if ct and ct[0] is not None: name = text(b, s, ct[0])
                elif typ == GRID and load != 1 and len(ct) >= 2:
                    # (the last two fields. Under 40 m: single sounds; 10000: always there)
                    dist = [(o, struct.unpack_from('<f', b, o)[0]) for o in ct[-2:] if o is not None]
                    if len(dist) == 2 and all(40 <= v < 5000 for _, v in dist):
                        for o, v in dist: struct.pack_into('<f', out, vp + o, v * load)
                        n[1] += 1
                elif typ == BLOCK and blocks != 1 and len(ct) >= 4 and ct[2] and ct[3]:
                    # (fields 2 and 3: x, y, z. The opening's own places have 400 m and more)
                    size = [struct.unpack_from('<3f', b, o) for o in ct[2:4]]
                    if size[0][0] >= 100 and size[1][0] <= 250:
                        for o, v in zip(ct[2:4], size): struct.pack_into('<3f', out, vp + o, *(x * blocks for x in v))
                        n[1] += 1
                elif typ == b'trinity_CollisionComponent' and inside == TRIGGER and appear != 1:
                    k = b.find(SHAPE)
                    if k >= 0 and k + 36 <= vn:
                        r, h = struct.unpack_from('<2f', b, k + 28)
                        if 20 <= r < 1000 and 0 <= h < 1000:
                            struct.pack_into('<2f', out, vp + k + 28, r * appear, h * appear)
                            n[0] += 1
            if len(t) > 2 and t[2] is not None: objects(t[2], name)
    root = fb.table(fb.u32(0))
    if len(root) > 4 and root[4] is not None: objects(root[4], b'')
    return bytes(out), n[0], n[1]


def fold(h, bs):
    for c in bs: h = ((h ^ c) * PRIME) & M64
    return h


# where a folder can begin in a pack's name (its path, the slashes left out)
CUT = re.compile(r'(?<!_)(?=t\d|sub_scene|ik_|field|area|zone|unity_output|parts|a\d|wild|common|light|npc|battle|gimmick|'
                 r'pokemon|item|object|event|chapter|main|demo|imap|template|dim|z_|za|boss|lb|random|placement|spawner|'
                 r'trainer|streaming|dungeon|sewer|hotel|center|warp|shop|[bids]\d)')


def pack_path(pack, hashes):
    """a scene pack's main file's path, from the pack's name and the hashes of the files in it, or None"""
    base = re.sub(r'^arc/', '', re.sub(r'\.trpak$', '', pack))
    for k in range(1, len(base)):
        m = re.fullmatch(r'([A-Za-z0-9][A-Za-z0-9_]*)_\1_(\d+)\.(trscn|trsog)', base[k:])
        if not m: continue
        folder, tail = base[:k], f'/{m[1]}_/{m[1]}_{m[2]}.{m[3]}'
        ends = [c.start() for c in CUT.finditer(folder) if c.start() and folder[c.start() - 1] != '_'] + [k]
        if len(ends) > 17: continue

        def go(i, h, path):
            part = folder[ends[i - 1] if i else 0:ends[i]]
            h, path = fold(h, part.encode()), path + part
            if i + 1 == len(ends): return path + tail if fold(h, tail.encode()) in hashes else None
            return go(i + 1, fold(h, b'/'), path + '/') or go(i + 1, h, path)
        if path := go(0, lod_mod.fnv(''), ''): return path
    return None


def scene_paths(scenes, packs, log=print):
    """hash -> path, for the scene files {hash: bytes}; packs: [(name, the hashes in it)]"""
    known = {}
    for name, hs in packs:
        if path := pack_path(name, hs): known[lod_mod.fnv(path)] = path
    tails = set()
    for d in scenes.values():
        for x in set(re.findall(rb'[A-Za-z0-9_./]+\.trs(?:cn|og)', d)):
            stem, ext = posixpath.splitext(re.sub(r'/+', '/', x.decode()).split('../')[-1].lstrip('./'))
            tails.update(f'{stem}{s}{ext}' for s in ('', '_0', '_1', '_2', '_3'))
        if BLOCK in d:  # (the blocks' other versions, t1_nb*: in another scene's pack and named by none, but by themselves)
            s = trinity.FB(d)
            if at := s.table(s.u32(0))[0]: tails.add('{0}_/{0}_0.trscn'.format(text(d, s, at).decode('utf-8', 'replace')))
    want, tried = np.array(sorted(scenes), dtype=np.uint64), set()
    prime = np.uint64(PRIME)
    with np.errstate(over='ignore'):
        while True:
            dirs = set()
            for p in known.values():
                p = posixpath.dirname(p)
                while '/' in p: dirs.add(p); p = posixpath.dirname(p)
            dirs = sorted(dirs - tried)
            if not dirs: break
            tried.update(dirs)
            start = np.array([lod_mod.fnv(p + '/') for p in dirs], dtype=np.uint64)
            for t in tails:
                h = start
                for c in t.encode(): h = (h ^ np.uint64(c)) * prime
                at = np.minimum(np.searchsorted(want, h), len(want) - 1)
                for k in np.nonzero(want[at] == h)[0]: known.setdefault(int(h[k]), f'{dirs[k]}/{t}')
            log(f'{len(known)} scene paths')
    return known


def make(trpfs, trpfd, unpack, out, appear, load, log=print):
    """out/romfs/<scene file> for every scene with the distances; -> (files, triggers, groups, without a path)"""
    names, phash = lod_mod.pack_names(trpfd), lod_mod.pack_hashes(trpfs)
    want = {i for i, h in enumerate(phash) if re.search(r'\.trs(cn|og)\.trpak$', names.get(h, ''))}
    scenes, packs = {}, {}
    for pi, fh, d in lod_mod.pack_files(trpfs, unpack, 16 << 20, want):
        scenes.setdefault(fh, bytes(d))
        packs.setdefault(names[phash[pi]], set()).add(fh)
    has = lambda d: GRID in d or TRIGGER in d or BLOCK in d
    if not any(has(d) for d in scenes.values()): return 0, 0, 0, 0
    known = scene_paths(scenes, list(packs.items()), log)
    files = a = g = miss = 0
    for fh, d in scenes.items():
        if not has(d): continue
        if fh not in known: miss += 1; continue
        try: data, na, ng = scale_scene(d, *limits(known[fh], appear, load))
        except (struct.error, IndexError): continue  # (not a scene as expected: left alone)
        if not (na or ng): continue
        dst = os.path.join(out, 'romfs', known[fh])
        os.makedirs(os.path.dirname(dst), exist_ok=True)
        with open(dst, 'wb') as f: f.write(data)
        files, a, g = files + 1, a + na, g + ng
    log(f'{files} scenes in {out}: {a} spawn triggers x{appear:g}, {g} streaming groups x{load:g}; {miss} without a known path')
    return files, a, g, miss


if __name__ == '__main__':
    ap = argparse.ArgumentParser()
    ap.add_argument('--ooz', required=True)
    ap.add_argument('--romfs', default='extracted/romfs')
    ap.add_argument('--appear', type=float, default=1)
    ap.add_argument('--load', type=float, default=1)
    ap.add_argument('--out', default='mods/PopIn')
    args = ap.parse_args()
    import mmap
    with open(os.path.join(args.romfs, 'arc', 'data.trpfs'), 'rb') as f:
        m = memoryview(mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ))
    with open(os.path.join(args.romfs, 'arc', 'data.trpfd'), 'rb') as f:
        fd = f.read()
    make(m, fd, trinity.Oodle(args.ooz).unpack, args.out, args.appear, args.load)
