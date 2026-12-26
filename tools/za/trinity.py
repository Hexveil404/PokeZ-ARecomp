# Pokémon Z-A's game files, read-only: the ONEPACK file system (arc/data.trpfs: packs of Oodle-compressed files,
# flatbuffers), SARC archives (the UI layouts) and BNTX texture containers. Oodle through ooz built as a library
# (https://github.com/powzix/ooz, a C export `int ooz_decompress(src, src_len, dst, dst_len)`; see
# prompt_textures.py's header). Used by tools/za/hd_pack.py.
import ctypes, os, struct


class Oodle:
    def __init__(self, path):
        self.lib = ctypes.CDLL(os.path.abspath(path))
        self.lib.ooz_decompress.argtypes = [ctypes.c_char_p, ctypes.c_size_t, ctypes.c_char_p, ctypes.c_size_t]

    def unpack(self, comp, size, raw):
        if comp == 0xFF or size == len(raw): return bytes(raw)
        out = ctypes.create_string_buffer(size + 64)
        if self.lib.ooz_decompress(bytes(raw), len(raw), out, size) != size: raise ValueError('ooz')
        return out.raw[:size]


class FB:  # flatbuffers, just what the tables here need
    def __init__(s, m): s.m = m
    def u32(s, p): return struct.unpack_from('<I', s.m, p)[0]
    def u64(s, p): return struct.unpack_from('<Q', s.m, p)[0]
    def table(s, p):
        vt = p - struct.unpack_from('<i', s.m, p)[0]
        n = (struct.unpack_from('<H', s.m, vt)[0] - 4) // 2
        return [(p + o) if (o := struct.unpack_from('<H', s.m, vt + 4 + 2 * i)[0]) else None for i in range(n)]
    def vec(s, fp):
        v = fp + s.u32(fp)
        return s.u32(v), v + 4


def sarc_files(d):
    """(name, bytes) of each file in a SARC archive"""
    sfat = struct.unpack_from('<H', d, 4)[0]
    doff = struct.unpack_from('<I', d, 0x0C)[0]
    n = struct.unpack_from('<H', d, sfat + 6)[0]
    names = sfat + 0xC + 0x10 * n + 8
    for i in range(n):
        _, attr, s, e = struct.unpack_from('<IIII', d, sfat + 0xC + 0x10 * i)
        name = ''
        if attr & 0x01000000:
            q = names + (attr & 0xFFFF) * 4
            name = d[q:d.index(b'\0', q)].decode('latin1')
        yield name, d[doff + s:doff + e]


class Tex:
    def __init__(s, **k): s.__dict__.update(k)


def bntx_textures(d):
    """the textures of a BNTX file: name, format, size, mip count, array layers, depth, block height (log2) and their
    data (every mip level, as stored: what the game hands the GPU); order: which channel the shader reads as red, green,
    blue, alpha (0 zero, 1 one, 2..5 the texture's r, g, b, a)"""
    cnt = struct.unpack_from('<I', d, 0x24)[0]
    infos = struct.unpack_from('<Q', d, 0x28)[0]
    for i in range(cnt):
        t = struct.unpack_from('<Q', d, infos + 8 * i)[0]
        if d[t:t + 4] != b'BRTI': continue
        mips = struct.unpack_from('<H', d, t + 0x16)[0]
        fmt = struct.unpack_from('<I', d, t + 0x1C)[0]
        w, h, depth, layers, bh = struct.unpack_from('<IIIII', d, t + 0x24)
        size = struct.unpack_from('<I', d, t + 0x50)[0]
        no = struct.unpack_from('<Q', d, t + 0x60)[0]
        m0 = struct.unpack_from('<Q', d, struct.unpack_from('<Q', d, t + 0x70)[0])[0]
        name = d[no + 2:no + 2 + struct.unpack_from('<H', d, no)[0]].decode('latin1')
        yield Tex(name=name, fmt=fmt, w=w, h=h, mips=mips, depth=depth, layers=layers, bh=bh, data=d[m0:m0 + size],
                  order=d[t + 0x58:t + 0x5C])
