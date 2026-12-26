"""Generate C for a whole NSO module.

Usage: gen.py <name> <nso> <base> <outdir> [--hle hle_symbols.txt] [--chunk N] [--simd asm|c]

--simd: FP/SIMD/CRC32 as AArch64 inline asm (default when this Python is an arm64 build) or portable C (default elsewhere).
"""
import argparse
import bisect
import os
import re
import struct
import sys
import sysconfig
import time
from collections import Counter

import unicorn as uc
from unicorn import arm64_const as A

import flagfuse
import localregs
import regpromote
from analyze import eh_frame_functions
from lifter import Insn, Lifter, Unsupported, bits, emit_asm_batch, hx, sext
from nso import Nso, R_AARCH64_RELATIVE

SCRATCH_MEM = 0x7300000000


def sext26(w):
    v = w & 0x03FFFFFF
    return v - 0x04000000 if v & 0x02000000 else v


# Every lifted function: a 5-byte NOP at its entry (clang emits one `nopl`) that a code mod's hook at the function's
# start becomes a jump in (runtime/hle/codehooks.c; ENTRY_PAD in cpu.h), and never inlined into its callers - a hook
# would miss the inlined copies (clang inlined 10-25% of same-file direct calls at -O1). No cost measured: the recorded
# Lumiose walk 59.07 -> 59.06 fps (2026-11-06).
FN_ATTR = '__attribute__((noinline, patchable_function_entry(5, 0)))'


def fname(a):
    return f'f_{a:x}'


def sanitize(sym):
    return 'hle_' + re.sub(r'[^A-Za-z0-9_]', '_', sym)


class Module:
    def __init__(self, name, path, base, simd='asm'):
        self.name = name
        self.nso = Nso(path)
        self.base = base
        n = self.nso
        self.lo = base + n.text[0]
        self.hi = base + n.text[0] + n.text[1]
        self.words = struct.unpack(f'<{n.text[1] // 4}I', bytes(n.image[n.text[0]:n.text[0] + n.text[1]]))
        self.lifter = Lifter(base, simd)
        self.cache = {}
        self.stats = Counter()
        self.mu = None
        self.setjmp_stubs = self._import_stubs({'setjmp', '_setjmp'})

    def _import_stubs(self, names):
        """PLT stubs (adrp x16; ldr x17, [x16, #o]; add x16, x16, #o; br x17) whose GOT slot imports one of names."""
        n = self.nso
        slot = {self.base + off: n.syms[sym][0] for off, typ, sym, add in n.relocs
                if typ == 1026 and sym < len(n.syms) and n.syms[sym][0] in names}  # R_AARCH64_JUMP_SLOT
        stubs = set()
        if not slot:
            return stubs
        w = self.words
        for i in range(len(w) - 3):
            if (w[i] & 0x9F00001F) == 0x90000010 and (w[i + 1] & 0xFFC003FF) == 0xF9400211 and w[i + 3] == 0xD61F0220:
                pc = self.lo + i * 4
                imm = ((w[i] >> 5) & 0x7FFFF) << 2 | ((w[i] >> 29) & 3)
                if imm & (1 << 20):
                    imm -= 1 << 21
                got = (pc & ~0xFFF) + (imm << 12) + ((w[i + 1] >> 10) & 0xFFF) * 8
                if got in slot:
                    stubs.add(pc)
        return stubs

    def in_text(self, a):
        return self.lo <= a < self.hi and a % 4 == 0

    def word(self, a):
        return self.words[(a - self.lo) // 4]

    def lift(self, a):
        ins = self.cache.get(a)
        if ins is None:
            try:
                ins = self.lifter.lift(self.word(a), a)
            except Unsupported as e:
                self.stats['unsupported'] += 1
                ins = Insn('trap', f'rt_udf(c, {hx(a)}); /* {e} */')
            self.cache[a] = ins
        return ins

    def boundaries(self):
        n, b = self.nso, self.base
        starts = set()
        for a in eh_frame_functions(n):
            starts.add(b + a)
        for name, info, shndx, value, size in n.syms:
            if shndx and (info & 0xF) == 2:
                starts.add(b + value)
        for off, typ, sym, add in n.relocs:
            if typ == R_AARCH64_RELATIVE:
                starts.add(b + add)
        # what rtld calls: the entry (text start) and DT_INIT / DT_FINI - nothing else reaches a code mod's (Lumiose
        # Online's DT_INIT: no bl, no relocation, no eh_frame)
        starts.add(b + n.text[0])
        for tag in (12, 13):  # DT_INIT, DT_FINI
            if tag in n.dyn:
                starts.add(b + n.dyn[tag])
        starts = sorted(a for a in starts if self.in_text(a))
        return starts

    # ------------------------------------------------------------ jump tables

    def emu(self):
        if self.mu is None:
            mu = uc.Uc(uc.UC_ARCH_ARM64, uc.UC_MODE_ARM)
            n = self.nso
            mu.mem_map(self.base, len(n.image))
            mu.mem_write(self.base, bytes(n.image))
            mu.mem_map(SCRATCH_MEM, 0x100000)
            mu.reg_write(A.UC_ARM64_REG_CPACR_EL1, 0x300000)
            self.mu = mu
        return self.mu

    def jump_table(self, br_pc, entry, end):
        """Resolve `br xN` targets from a bounds-checked jump table, or None."""
        r = self._jump_table_fallthrough(br_pc, entry, end)
        if r is None:
            r = self._jump_table_taken(br_pc, entry, end)
        if r is None:
            r = self._jump_table_masked(br_pc, entry, end)
        if r is None:
            r = self._jump_table_unbounded(br_pc, entry, end)
        return r

    def _jump_table_unbounded(self, br_pc, entry, end):
        """Form: adrp xT ; add xT ; adr xB ; ldrb/ldrh wO, [xT, xI] ; add xN, xB, wO, lsl #2 ; br xN, with nothing that
        bounds the index nearby (a value the compiler knew the range of: Pokémon Z-A's collision solver, twice per
        iteration). The table is read as it lies there, up to the function's next one, at most 32 entries: one too many
        costs a label, one missed goes on in the function's second copy (tools/localregs.py)."""
        def writer(reg, a):  # the last instruction before a that writes xreg, in address order
            while a > entry:
                a -= 4
                w = self.word(a)
                if w & 31 != reg or self.lift(a).kind not in ('op', 'asm') or (w >> 25) & 7 == 7:  # (7: FP / SIMD)
                    continue
                if (w >> 25) & 5 == 4 and (w & 0x04000000 or not bits(w, 22, 1 if (w >> 27) & 7 == 5 else 2)):
                    continue  # (a vector load, or a store)
                return a, w
            return None, 0

        def address(reg, a):
            a, w = writer(reg, a)
            if a is None:
                return None
            if (w & 0x9F000000) == 0x10000000:  # ADR
                return a + sext(bits(w, 5, 19) << 2 | bits(w, 29, 2), 21)
            if (w & 0xFFC00000) == 0x91000000:  # ADD (imm) of an ADRP
                p, q = writer(bits(w, 5, 5), a)
                if p is not None and (q & 0x9F000000) == 0x90000000:
                    return (p & ~0xFFF) + (sext(bits(q, 5, 19) << 2 | bits(q, 29, 2), 21) << 12) + bits(w, 10, 12)
            return None

        a, w = writer(bits(self.word(br_pc), 5, 5), br_pc)
        if a is None or (w & 0xFFE0FC00) != 0x8B000800:  # ADD xN, xB, xO, LSL #2
            return None
        base = address(bits(w, 5, 5), a)
        a, w = writer(bits(w, 16, 5), a)
        if a is None or base is None or (w & 0xBFE00C00) != 0x38600800:  # LDRB / LDRH (register)
            return None
        size, table = 1 + bits(w, 30, 1), address(bits(w, 5, 5), a)
        if table is None:
            return None
        near = [t for t in (address(self.word(b) & 31, b + 4) for b in range(entry, end, 4)
                            if (self.word(b) & 0xFFC00000) == 0x91000000) if t is not None and t > table]
        n = min([32] + [(t - table) // size for t in near])
        off, img = table - self.base, self.nso.image
        targets = set()
        for i in range(n):
            t = base + 4 * int.from_bytes(img[off + i * size:off + (i + 1) * size], 'little')
            if not entry <= t < end:
                break
            targets.add(t)
        return sorted(targets) or None

    def _jump_table_masked(self, br_pc, entry, end):
        """Form: and wIdx, wX, #(2^k - 1) ; <table lookup> ; add xN, xBase, xOff, lsl #2 ; br xN
        (no bounds check: the mask bounds the index; FP code may be scheduled in between)"""
        rn = bits(self.word(br_pc), 5, 5)
        a = br_pc - 4
        add = mask = None
        while a >= entry and br_pc - a <= 4 * 40:
            w = self.word(a)
            if self.lift(a).kind not in ('op', 'asm'):
                return None
            if add is None and (w & 0x7F200000) == 0x0B000000 and (w & 31) == rn:  # ADD/SUB (shifted reg)
                add = a
            elif add is not None and (w & 0x7F800000) == 0x12000000 and bits(w, 29, 2) == 0:  # AND (imm)
                sf, n, immr, imms = bits(w, 31, 1), bits(w, 22, 1), bits(w, 16, 6), bits(w, 10, 6)
                # a low mask of k ones: N == sf, immr == 0, imms == k - 1 (k <= 8, at most 256 cases)
                if n == sf and immr == 0 and imms < 8 and (sf or not imms & 0x20):
                    mask = a
                    break
            a -= 4
        if add is None or mask is None:
            return None
        w = self.word(mask)
        return self._emulate_table(br_pc, entry, end, mask + 4, w & 31, 1 << (bits(w, 10, 6) + 1), mask + 4)

    def _index_regs(self, start, at, idx):
        """The index register plus registers holding the same value in start..at: sources it was
        copied/masked from, and copies of those (the table lookup sometimes recomputes the index
        from another copy after the bounds check)."""
        def copy_src(w):
            if (w & 0x7F800000) == 0x12000000:  # AND (imm)
                return bits(w, 5, 5)
            if (w & 0x7FE0FFE0) == 0x2A0003E0:  # MOV (ORR with zr)
                return bits(w, 16, 5)
            if (w & 0x7F800000) in (0x53000000, 0x13000000):  # UBFM/SBFM (uxtb, uxth, sxtw...)
                return bits(w, 5, 5)
            return None
        regs = {idx}
        changed = True
        while changed:
            changed = False
            for a in range(start, at, 4):
                w = self.word(a)
                rd, src = w & 31, copy_src(w)
                if src is None or src >= 31 or rd >= 31:
                    continue
                for x, y in ((rd, src), (src, rd)):
                    if x in regs and y not in regs:
                        regs.add(y)
                        changed = True
        return sorted(regs)

    def _set_index(self, mu, regs, i):
        for r in regs:
            mu.reg_write(A.UC_ARM64_REG_X0 + r if r < 29 else A.UC_ARM64_REG_X29, i)

    def _emulate_table(self, br_pc, entry, end, start, idx, count, set_at):
        """Run start..br for each index value (set at address set_at), collect targets."""
        mu = self.emu()
        rn = bits(self.word(br_pc), 5, 5)

        def step_to(frm, to):
            pc = frm
            for _ in range(64):
                if pc == to:
                    return True
                mu.emu_start(pc, 0, count=1)
                pc = mu.reg_read(A.UC_ARM64_REG_PC)
            return False

        targets = []
        try:
            for i in range(count):
                for r in range(29):
                    mu.reg_write(A.UC_ARM64_REG_X0 + r, SCRATCH_MEM + 0x80000)
                mu.reg_write(A.UC_ARM64_REG_SP, SCRATCH_MEM + 0x80000)
                a2 = entry
                while a2 < start:
                    w2 = self.word(a2)
                    # (and 64-bit register moves, MOV xD, xS: a table base kept in another register first -
                    # Lumiose Online's vfprintf, `mov x26, x21` long before its `ldrh w1, [x26, w1, uxtw #1]`:
                    # every case read as 0 without it)
                    if (w2 & 0x1F000000) == 0x10000000 or (w2 & 0xFF800000) == 0x91000000 or \
                            (w2 & 0xFFE0FFE0) == 0xAA0003E0:
                        mu.emu_start(a2, 0, count=1)
                    a2 += 4
                if set_at != start and not step_to(start, set_at):
                    return None
                self._set_index(mu, [idx], i)
                if not step_to(set_at, br_pc):
                    return None
                t = mu.reg_read(A.UC_ARM64_REG_X0 + rn if rn < 29 else
                                (A.UC_ARM64_REG_X29 if rn == 29 else A.UC_ARM64_REG_X30))
                if not (entry <= t < end) or t % 4:
                    return None
                targets.append(t)
        except uc.UcError:
            return None
        return sorted(set(targets))

    def _jump_table_taken(self, br_pc, entry, end):
        """Form: cmp idx, #N ; b.ls/b.lo table ... table: <address math> ; br"""
        # start of the block holding the br
        s = br_pc
        while s - 4 >= entry and br_pc - (s - 4) <= 4 * 12 and self.lift(s - 4).kind in ('op', 'asm'):
            s -= 4
        for g in range(entry, end, 4):
            w = self.word(g)
            if (w & 0xFF000010) != 0x54000000 or bits(w, 0, 4) not in (9, 3):
                continue
            t = g + sext(bits(w, 5, 19), 19) * 4
            if t != s:
                continue
            cw = self.word(g - 4) if g - 4 >= entry else 0
            if (cw & 0x7F80001F) != 0x7100001F or bits(cw, 22, 1):
                continue
            limit = bits(cw, 10, 12)
            count = limit + 1 if bits(w, 0, 4) == 9 else limit
            if count <= 0 or count > 4096:
                continue
            return self._emulate_table(br_pc, entry, end, s, bits(cw, 5, 5), count, s)
        return None

    def _jump_table_fallthrough(self, br_pc, entry, end):
        rn = bits(self.word(br_pc), 5, 5)
        # find the guarding b.hi / b.hs and its cmp, scanning backwards
        a = br_pc - 4
        guard = cmp = None
        while a >= entry and br_pc - a <= 4 * 16:
            w = self.word(a)
            if (w & 0xFF000010) == 0x54000000 and bits(w, 0, 4) in (8, 2):
                guard = a
                break
            if self.lift(a).kind in ('b', 'bl', 'blr', 'br', 'ret', 'trap'):
                return None
            a -= 4
        if guard is None:
            return None
        a = guard - 4
        while a >= entry and guard - a <= 4 * 8:
            w = self.word(a)
            # SUBS (imm) with Rd = zr, i.e. CMP #imm
            if (w & 0x7F80001F) == 0x7100001F:
                cmp = a
                break
            if self.lift(a).kind != 'op':
                return None
            a -= 4
        if cmp is None:
            return None
        w = self.word(cmp)
        if bits(w, 22, 1):
            return None
        limit = bits(w, 10, 12)
        count = limit + 1 if bits(self.word(guard), 0, 4) == 8 else limit
        if count <= 0 or count > 4096:
            return None
        idx = bits(w, 5, 5)
        # window start: back from cmp to the first control-flow instruction
        start = cmp
        while start - 4 >= entry and cmp - (start - 4) <= 4 * 12 and self.lift(start - 4).kind in ('op', 'asm'):
            start -= 4
        idx_regs = self._index_regs(start, cmp, idx)
        mu = self.emu()
        targets = []

        def step_to(frm, to, skip_faults=False):
            # single-step: Unicorn's `until` is unreliable mid translation-block
            pc = frm
            for _ in range(64):
                if pc == to:
                    return True
                try:
                    mu.emu_start(pc, 0, count=1)
                except uc.UcError:
                    if not skip_faults:
                        raise
                    mu.reg_write(A.UC_ARM64_REG_PC, pc + 4)
                pc = mu.reg_read(A.UC_ARM64_REG_PC)
            return False

        try:
            for i in range(count):
                for r in range(29):
                    mu.reg_write(A.UC_ARM64_REG_X0 + r, SCRATCH_MEM + 0x80000)
                mu.reg_write(A.UC_ARM64_REG_SP, SCRATCH_MEM + 0x80000)
                # replay address materialization (ADRP/ADR/ADD-imm) from the function entry, so table
                # bases computed before loops or branches are known
                a2 = entry
                while a2 < start:
                    w2 = self.word(a2)
                    # (and 64-bit register moves, MOV xD, xS: a table base kept in another register first -
                    # Lumiose Online's vfprintf, `mov x26, x21` long before its `ldrh w1, [x26, w1, uxtw #1]`:
                    # every case read as 0 without it)
                    if (w2 & 0x1F000000) == 0x10000000 or (w2 & 0xFF800000) == 0x91000000 or \
                            (w2 & 0xFFE0FFE0) == 0xAA0003E0:
                        mu.emu_start(a2, 0, count=1)
                    a2 += 4
                # (a load before the cmp may fault - a pointer chain through memory we don't have, Arceus's
                # `ldr x8, [sp, #0xa0]; ldr w9, [x8, #0x220]` at 0x70017f6c78 - and is skipped: the index it
                # computes is overwritten at the cmp anyway. Unskipped, the table was left to rt_dispatch,
                # "no function at" its first case after the player's name)
                if not step_to(start, cmp, skip_faults=True):
                    return None
                self._set_index(mu, idx_regs, i)
                if not step_to(cmp, br_pc):
                    return None
                t = mu.reg_read(A.UC_ARM64_REG_X0 + rn if rn < 29 else
                                (A.UC_ARM64_REG_X29 if rn == 29 else A.UC_ARM64_REG_X30))
                if not (entry <= t < end) or t % 4:
                    return None
                targets.append(t)
        except uc.UcError:
            return None
        return sorted(set(targets))

    # ------------------------------------------------------------ functions

    def computed_target(self, br_pc, entry):
        """True if the br register comes from address arithmetic (a table) rather than a load."""
        rn = bits(self.word(br_pc), 5, 5)
        a = br_pc - 4
        while a >= entry and br_pc - a <= 4 * 16:
            w = self.word(a)
            if self.lift(a).kind not in ('op', 'asm'):
                return False
            if (w & 31) == rn:
                if (w & 0x1F000000) == 0x0B000000:  # ADD/SUB (shifted or extended register)
                    return True
                if (w & 0x9F000000) == 0x10000000:  # ADR
                    return True
                return False
            a -= 4
        return False

    def scan(self, entry, end):
        """Collect labels and external entries referenced by a function."""
        labels, ext, tables = {entry}, set(), {}
        terminated = False
        for a in range(entry, end, 4):
            ins = self.lift(a)
            if ins.kind in ('b', 'bcond'):
                t = ins.target
                if entry <= t < end:
                    labels.add(t)
                elif self.in_text(t):
                    ext.add(t)
            elif ins.kind == 'bl':
                if self.in_text(ins.target):
                    ext.add(ins.target)
                if ins.target in self.setjmp_stubs and a + 4 < end:
                    labels.add(a + 4)  # a guest longjmp comes back here (rt_setjmp_site)
                    self.stats['setjmp_sites'] += 1
            elif ins.kind == 'br':
                jt = self.jump_table(a, entry, end)
                if jt:
                    tables[a] = jt
                    labels.update(jt)
                    self.stats['jumptables'] += 1
                elif self.computed_target(a, entry):
                    # unresolved table jump: allow jumping to any instruction of the function
                    tables[a] = 'all'
                    self.stats['br_all_labels'] += 1
                else:
                    self.stats['br_dispatch'] += 1
            terminated = ins.kind in ('b', 'br', 'ret', 'trap')
        if not terminated and end < self.hi:
            ext.add(end)
        return labels, ext, tables

    def render_single(self, ins, a, jump, refs):
        """C for one lifted instruction (no batching); used for patch variants."""
        k = ins.kind
        if k == 'asm':
            return [emit_asm_batch([ins.asm])]
        if k in ('op', 'trap'):
            return [ins.code]
        if k == 'b':
            return [jump(ins.target)]
        if k == 'bcond':
            return [f'if ({ins.cond}) {{ {jump(ins.target)} }}']
        if k == 'bl':
            t = ins.target
            if self.in_text(t):
                refs.add(t)
                return [f'c->x[30] = {hx(a + 4)}; {fname(t)}(c);']
            return [f'c->x[30] = {hx(a + 4)}; c->pc = {hx(t)}; rt_dispatch(c);']
        if k == 'blr':
            return [f'c->pc = {ins.target}; c->x[30] = {hx(a + 4)}; rt_dispatch(c);']
        if k == 'br':
            return [f'c->pc = {ins.target}; __attribute__((musttail)) return rt_dispatch(c);']
        if k == 'ret':
            return ['return;']
        raise Unsupported(k)

    def emit_function(self, entry, end, labels, tables, hle):
        out = [f'{FN_ATTR} void {fname(entry)}(Cpu *c) {{']
        if entry in hle:
            out.append(f'    {sanitize(hle[entry])}(c);')
            out.append('}')
            return out
        out.append(f'    FN_ENTER({hx(entry)});')
        batch = []
        refs = set()

        def flush():
            if batch:
                out.append('    ' + emit_asm_batch(batch))
                batch.clear()

        def jump(t):
            if entry <= t < end:
                return f'goto L_{t:x};'
            if not self.in_text(t):
                return f'c->pc = {hx(t)}; __attribute__((musttail)) return rt_dispatch(c);'
            refs.add(t)
            return f'__attribute__((musttail)) return {fname(t)}(c);'

        # Functions with jump tables also get the all-instruction fallback: a table whose emulation
        # missed some cases then still reaches the right instruction instead of aborting.
        all_labels = bool(tables)
        if all_labels:
            labels = set(range(entry, end, 4))
        rando_here = [a for a in range(entry, end, 4) if a - self.base in RANDO_CODE]
        if rando_here:
            labels = set(labels)
            for a in rando_here:
                for w in RANDO_CODE[a - self.base]:
                    v = self.lifter.lift(w, a)
                    if v.kind in ('b', 'bcond') and isinstance(v.target, int) and entry <= v.target < end:
                        labels.add(v.target)
        hooks_here = [a for a in range(entry, end, 4) if a in HOOKS]
        if hooks_here:  # (a hook's jump targets need their labels)
            labels = set(labels)
            for a in hooks_here:
                for t in HOOKS[a][1]:
                    if not entry <= t < end:
                        raise ValueError(f'hook {a:#x}: target {t:#x} is outside its function')
                    labels.add(t)
        # compare + branch pairs whose flags nothing else reads: one `if` (tools/flagfuse.py). Not where entries hide.
        fuse = {}
        if not (all_labels or rando_here or hooks_here or any(a in PATCHES for a in range(entry, end, 4))):
            fuse = flagfuse.plan({a: self.lift(a) for a in range(entry, end, 4)}, entry, end, labels, tables)
            self.stats['flag_fused'] += len(fuse)
        last = None
        for a in range(entry, end, 4):
            ins = self.lift(a)
            if a in labels:
                flush()
                out.append(f'L_{a:x}:;')
            if a in fuse:  # (a compare: its statement - with its branch's jump when next to it; a branch: its `if`,
                # or nothing when inside its compare's)
                flush()
                if fuse[a]:
                    t = ins.target if ins.kind == 'bcond' else self.lift(a + 4).target
                    out.append('    ' + fuse[a].replace('{JUMP}', jump(t) if '{JUMP}' in fuse[a] else ''))
                last = 'bcond' if ins.kind == 'bcond' or '{JUMP}' in fuse[a] else 'op'
                continue
            if a - self.base in RANDO_CODE:  # randomizer patch site: the active seed picks the instruction
                flush()
                out.append(f'    {{ extern uint32_t rando_word(uint64_t); uint32_t rw = rando_word({hx(a)});')
                first = True
                for w in RANDO_CODE[a - self.base]:
                    v = self.lifter.lift(w, a)
                    out.append(f'    {"if" if first else "else if"} (rw == {hx(w)}) {{ ' + ' '.join(self.render_single(v, a, jump, refs)) + ' }')
                    first = False
                out.append('    else { ' + ' '.join(self.render_single(ins, a, jump, refs)) + ' } }')
                last = 'op'
                continue
            if a in HOOKS:  # hook site (tools/patches.py HOOKS): the runtime decides, the instruction stays as it is
                flush()
                word, targets, _ = HOOKS[a]
                w = struct.unpack_from('<I', self.nso.image, a - self.base)[0]
                if w != word:
                    raise ValueError(f'hook {a:#x}: instruction {w:#010x}, expected {word:#010x}')
                body = ' '.join(self.render_single(ins, a, jump, refs))
                jumps = ' '.join(f'else if (h_ == {k + 2}) goto L_{t:x};' for k, t in enumerate(targets))
                out.append(f'    {{ int h_ = rt_hook(c, {hx(a)}); if (h_ == 0) {{ {body} }} {jumps} }}'
                           f'  /* {a:#x}: hook (runtime/hle/hooks.c) */')
                last = 'op'
                continue
            if a in PATCHES:  # hand-written replacement for one instruction (tools/patches.py)
                flush()
                out.append('    ' + PATCHES[a](self, a))
                last = 'op'
                continue
            k = ins.kind
            if k == 'asm':
                if len(batch) >= 24:
                    flush()
                batch.append(ins.asm)
                try:
                    emit_asm_batch(batch)
                except Unsupported:
                    batch.pop()
                    flush()
                    batch.append(ins.asm)
                last = k
                continue
            flush()
            if k == 'op' or k == 'trap':
                out.append('    ' + ins.code)
            elif k == 'b':
                out.append('    ' + jump(ins.target))
            elif k == 'bcond':
                out.append(f'    if ({ins.cond}) {{ {jump(ins.target)} }}')
            elif k == 'bl':
                t = ins.target
                if t in self.setjmp_stubs and a + 4 < end:
                    refs.add(t)
                    out.append(f'    c->x[30] = {hx(a + 4)}; if (setjmp(rt_setjmp_site(c, {hx(a + 4)})->host)) {{ rt_host_fpcr(c); goto L_{a + 4:x}; }} '
                               f'{fname(t)}(c);')
                elif self.in_text(t):
                    refs.add(t)
                    out.append(f'    c->x[30] = {hx(a + 4)}; {fname(t)}(c);')
                else:
                    out.append(f'    c->x[30] = {hx(a + 4)}; c->pc = {hx(t)}; rt_dispatch(c);')
            elif k == 'blr':
                out.append(f'    c->pc = {ins.target}; c->x[30] = {hx(a + 4)}; rt_dispatch(c);')
            elif k == 'br':
                jt = tables.get(a)
                if jt == 'all':
                    out.append(f'    c->pc = {ins.target}; goto L_dispatch;')
                    continue
                if jt:
                    cases = ' '.join(f'case {hx(t)}: goto L_{t:x};' for t in jt)
                    out.append(f'    switch ({ins.target}) {{ {cases} default: break; }}')
                    out.append(f'    c->pc = {ins.target}; goto L_dispatch;')
                    continue
                out.append(f'    c->pc = {ins.target}; __attribute__((musttail)) return rt_dispatch(c);')
            elif k == 'ret':
                out.append('    return;')
            last = k
        flush()
        if last not in ('b', 'br', 'ret', 'trap'):
            out.append('    ' + jump(end) if end < self.hi else f'    rt_udf(c, {hx(end)});')
        if all_labels:
            out.append('L_dispatch:')
            cases = ' '.join(f'case {hx(t)}: goto L_{t:x};' for t in range(entry, end, 4))
            out.append(f'    switch (c->pc) {{ {cases} default: break; }}')
            out.append('    __attribute__((musttail)) return rt_dispatch(c);')
        out.append('}')
        self._refs = refs
        # the registers in a local copy (tools/localregs.py), or at least x19..x28 as C locals (tools/regpromote.py): not
        # where runtime code or a longjmp reaches the struct directly
        setjmp_site = any(self.lift(a).kind == 'bl' and self.lift(a).target in self.setjmp_stubs for a in range(entry, end, 4))
        if not (rando_here or hooks_here or setjmp_site):
            local = localregs.promote(out, fname(entry)) if self.lifter.sc else None
            if local:
                out = local
                self.stats['local_regs'] += 1
            elif not (all_labels or any(a in PATCHES for a in range(entry, end, 4))):
                out = regpromote.promote(out)
                self.stats['reg_promoted'] += 1
        return out


# tools/patches.py, for Link's Awakening's main module only (its sites are main addresses): loaded in main() once the
# game version is known from the NSO's build ID (tools/game_addresses.py). Pokémon Legends Z-A: tools/za_patches.py.
HOOKS, PATCHES = {}, {}
from za_patches import ZA_BUILDS, za_patches

import json as _json
import os as _os
_rv = _os.path.join(_os.path.dirname(_os.path.abspath(__file__)), 'rando', 'patch_variants.json')
RANDO_CODE = {}
if _os.path.exists(_rv):
    for _a, _ws in _json.load(open(_rv))['code'].items():
        RANDO_CODE[int(_a, 16)] = [int(_w, 16) for _w in _ws]


def write_if_changed(path, text):
    """Leaves unchanged chunks untouched so make only recompiles what a patch affected."""
    try:
        with open(path) as f:
            if f.read() == text:
                return
    except FileNotFoundError:
        pass
    with open(path, 'w') as f:
        f.write(text)


def apply_pchtxt(m, paths):
    """A mod's .pchtxt code patches (tools/pchtxt.py) written into the image before anything is read from it: the
    lifted code is the patched code. A patch for another build is skipped; a word one of this generator's own PATCHES
    replaces stays as it is (they check the instruction they replace: the game patch wins)."""
    import pchtxt
    own = {a - m.base for a in PATCHES}
    for path in paths:
        try:  # (a file this can't read is skipped, as one for another build: the rest of the game still builds)
            bid, patches = pchtxt.parse_pchtxt(open(path, encoding='utf-8', errors='replace').read())
        except (OSError, ValueError) as e:
            print(f'{m.name}: {path}: {e}: skipped', file=sys.stderr)
            continue
        mine = m.nso.build_id.lower()
        if not bid or not (bid.startswith(mine) or mine.startswith(bid)):
            print(f'{m.name}: {path}: for build {bid[:16] or "?"}, not this one ({mine[:16]}): skipped', file=sys.stderr)
            continue
        keep = []
        for off, data in patches:
            clash = [o for o in range(off & ~3, off + len(data), 4) if o in own]
            if clash:
                print(f'{m.name}: {path}: {off:#x} overlaps a game patch at {m.base + clash[0]:#x}: skipped', file=sys.stderr)
            else:
                keep.append((off, data))
        try:
            n = pchtxt.apply(m.nso.image, keep)
        except ValueError as e:
            print(f'{m.name}: {path}: {e}: skipped', file=sys.stderr)
            continue
        print(f'{m.name}: {path}: {len(keep)} patch(es), {n} bytes changed')
    t = m.nso.text
    m.words = struct.unpack(f'<{t[1] // 4}I', bytes(m.nso.image[t[0]:t[0] + t[1]]))
    m.setjmp_stubs = m._import_stubs({'setjmp', '_setjmp'})


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('name')
    ap.add_argument('nso')
    ap.add_argument('base', type=lambda s: int(s, 0))
    ap.add_argument('outdir')
    ap.add_argument('--hle')
    ap.add_argument('--main', help="the game's exefs/main (default: next to the NSO): a code mod's NSO lives elsewhere")
    ap.add_argument('--patch', action='append', default=[], help="a mod's .pchtxt to apply first (repeatable)")
    ap.add_argument('--chunk', type=int, default=1500)  # functions per file at most
    ap.add_argument('--chunk-bytes', type=int, default=1500000)  # and about this much C (even compile times)
    ap.add_argument('--big-fn', type=int, default=100000)  # bytes of C from which a function gets its own file
    ap.add_argument('--limit', type=int, default=0)
    # (the default follows what this Python was built for, not the machine: an x64 lasgen under emulation on Windows on
    # ARM sees an ARM64 machine but its zig cc targets x86-64 and rejects AArch64 asm - "unknown register name 'v0'", #389)
    ap.add_argument('--simd', choices=('asm', 'c'),
                    default='asm' if {'arm64', 'aarch64'} & set(re.split(r'[-_.]', sysconfig.get_platform().lower())) else 'c')
    args = ap.parse_args()

    t0 = time.time()
    m = Module(args.name, args.nso, args.base, args.simd)
    global HOOKS, PATCHES
    main_build = Nso(args.main or os.path.join(os.path.dirname(args.nso), 'main')).build_id[:16]
    if main_build in ZA_BUILDS:  # Pokémon Legends Z-A: its own patches, none of Link's Awakening's (nor its randomizer's)
        RANDO_CODE.clear()
        if args.name == 'main':
            PATCHES.update(za_patches(main_build))
            print(f'{args.name}: Pokémon Legends Z-A (build {main_build}): {len(PATCHES)} game patch(es)')
    elif args.name == 'main':
        import game_addresses
        try:
            version = game_addresses.select_build_id(m.nso.build_id)
        except game_addresses.UnknownGameVersion as e:
            sys.exit(f'{args.name}: {e}')
        import patches
        HOOKS, PATCHES = patches.HOOKS, patches.PATCHES
        label, build_id = game_addresses.VERSIONS[version]
        print(f'{args.name}: game version {label} (build {build_id[:16]}), address table {version}', file=sys.stderr)
    if args.patch:
        apply_pchtxt(m, args.patch)
    starts = m.boundaries()
    hle = {}
    if args.hle and os.path.exists(args.hle):
        want = {l.strip() for l in open(args.hle) if l.strip() and not l.startswith('#')}
        for name, info, shndx, value, size in m.nso.syms:
            if shndx and name in want:
                hle[args.base + value] = name

    # Partition text into functions; any branch/call target outside its function becomes a new
    # boundary (splitting the containing function) until a fixpoint is reached.
    start_set = set(starts)
    for i, w in enumerate(m.words):
        if (w & 0xFC000000) == 0x94000000:
            t = m.lo + i * 4 + sext26(w) * 4
            if m.in_text(t):
                start_set.add(t)
    # Code addresses materialized in registers (callbacks, vtables built at runtime): ADR, or
    # ADRP followed shortly by ADD on the same register.
    adrp_regs = {}
    for i, w in enumerate(m.words):
        pc = m.lo + i * 4
        if (w & 0x9F000000) == 0x10000000:  # ADR
            imm = ((w >> 5) & 0x7FFFF) << 2 | ((w >> 29) & 3)
            if imm & (1 << 20):
                imm -= 1 << 21
            # (not a jump table's base: `adr xN; ...; add xN, xN, xIdx, lsl #2; ...; br xN` jumps inside the function)
            rd = w & 31
            near = range(i + 1, min(i + 8, len(m.words)))
            table_base = any(m.words[j] == 0xD61F0000 | rd << 5 or
                             (m.words[j] & 0xFFE0FC00) == 0x8B000800 and m.words[j] & 31 == rd and
                             (m.words[j] >> 5) & 31 == rd for j in near)
            # (also an ADD into another register, shifted or extended by 2 - `add x1, x2, w1, sxth #2` after a
            # halfword table load, Lumiose Online's vfprintf - when a `br` of its result follows)
            for j in near:
                x = m.words[j]
                if table_base or (x >> 5) & 31 != rd:
                    continue
                if ((x & 0xFFE0FC00) == 0x8B000800 or ((x & 0xFFE00000) == 0x8B200000 and (x >> 10) & 7 == 2)) and \
                        any(m.words[k] == 0xD61F0000 | (x & 31) << 5 for k in range(j + 1, min(j + 4, len(m.words)))):
                    table_base = True
            if m.in_text(pc + imm) and not table_base:
                start_set.add(pc + imm)
        elif (w & 0x9F000000) == 0x90000000:  # ADRP
            imm = ((w >> 5) & 0x7FFFF) << 2 | ((w >> 29) & 3)
            if imm & (1 << 20):
                imm -= 1 << 21
            adrp_regs[w & 31] = ((pc & ~0xFFF) + (imm << 12), i)
        elif (w & 0xFFC00000) == 0x91000000:  # ADD (imm, 64-bit, no shift)
            rn, rd = (w >> 5) & 31, w & 31
            if rn in adrp_regs and i - adrp_regs[rn][1] <= 8:
                t = adrp_regs[rn][0] + ((w >> 10) & 0xFFF)
                if m.in_text(t):
                    start_set.add(t)
    scanned = {}
    rounds = 0
    while True:
        rounds += 1
        order = sorted(start_set)
        new = set()
        for i, a in enumerate(order):
            end = order[i + 1] if i + 1 < len(order) else m.hi
            key = (a, end)
            if key not in scanned:
                scanned[key] = m.scan(a, end)
            new |= scanned[key][1] - start_set
        if not new:
            break
        start_set |= new
    entries = {}
    for i, a in enumerate(order):
        end = order[i + 1] if i + 1 < len(order) else m.hi
        labels, ext, tables = scanned[(a, end)]
        entries[a] = (end, labels, tables)
    print(f'{args.name}: {len(starts)} boundaries, {len(entries)} functions, {rounds} rounds, {dict(m.stats)}, '
          f'{time.time() - t0:.0f}s', file=sys.stderr)

    os.makedirs(args.outdir, exist_ok=True)
    order = sorted(entries)
    if args.limit:
        order = order[:args.limit]
    nchunks = 0
    ci = 0
    pending = None  # (address, lines, refs) of a big function that starts the next file
    while ci < len(order) or pending:
        body, refs, size, fns = [], set(), 0, []
        while (pending or ci < len(order)) and len(fns) < args.chunk and size < args.chunk_bytes:
            if pending:
                a, lines, r = pending
                pending = None
            else:
                a = order[ci]
                ci += 1
                end, labels, tables = entries[a]
                lines = m.emit_function(a, end, labels, tables, hle)
                r = getattr(m, '_refs', set())
                m._refs = set()
            n = sum(len(l) + 1 for l in lines)
            if n > args.big_fn and fns:  # (a big function gets a file of its own: they compile in parallel)
                pending = (a, lines, r)
                break
            body += lines
            size += n
            fns.append(a)
            refs |= r
            if n > args.big_fn:
                break
        path = os.path.join(args.outdir, f'{args.name}_{nchunks:03d}.c')
        # (GUEST_VOLATILE: with the registers in local copies a loop that polls guest memory must read it every time)
        text = ['#ifndef GUEST_VOLATILE\n#define GUEST_VOLATILE\n#endif\n#include "cpu.h"\n' + ('#include "simd.h"\n' if m.lifter.sc else '')]
        text += [f'void {fname(r)}(Cpu *c);\n' for r in sorted(refs)]
        text += [f'void {sanitize(hle[a])}(Cpu *c);\n' for a in sorted(set(hle) & set(fns))]
        text += ['\n'.join(body), '\n']
        write_if_changed(path, ''.join(text))
        nchunks += 1
        # (the start screen's setup reads these for its progress bar: runtime/gamebuild.c)
        print(f'{args.name}: progress {ci}/{len(order)} files {nchunks}', file=sys.stderr, flush=True)
    for fn in os.listdir(args.outdir):  # an earlier run's extra chunks (Z-A has more than 1000)
        mm = re.fullmatch(re.escape(args.name) + r'_(\d{3,})\.c', fn)
        if mm and int(mm.group(1)) >= nchunks:
            os.remove(os.path.join(args.outdir, fn))
    import io
    with io.StringIO() as f:
        f.write('#include "cpu.h"\n')
        for a in order:
            f.write(f'void {fname(a)}(Cpu *c);\n')
        f.write(f'const uint64_t {args.name}_fn_addrs[] = {{\n')
        f.write(',\n'.join(hx(a) for a in order))
        f.write('};\n')
        f.write(f'const GuestFn {args.name}_fn_ptrs[] = {{\n')
        f.write(',\n'.join(fname(a) for a in order))
        f.write('};\n')
        f.write(f'const uint64_t {args.name}_fn_count = {len(order)};\n')
        write_if_changed(os.path.join(args.outdir, f'{args.name}_table.c'), f.getvalue())
    if args.name == 'main':  # (what this code was generated from: the Makefile's game code library id, GAMELIB_BUILD_ID)
        # (the main program's own build ID: any game - Pokémon Z-A has no entry in game_addresses' table)
        write_if_changed(os.path.join(args.outdir, 'main_build_id.txt'), m.nso.build_id.upper() + '\n')
    print(f'{args.name}: wrote {nchunks} chunks, {time.time() - t0:.0f}s total', file=sys.stderr)


if __name__ == '__main__':
    main()
