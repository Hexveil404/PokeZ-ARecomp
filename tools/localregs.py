"""The guest's registers in a local copy (gen.py emit_function).

The guest's registers live in the Cpu struct; every generated statement reads and writes them there. The C compiler
can't keep one in a host register across a guest store (it may alias the struct) or a call, so each instruction goes
through memory: Pokémon Z-A's collision solver (main+0x48720) spent four fifths of its time on that. So a function
works on `l_`, a Cpu of its own whose address never leaves it: the compiler splits it into separate variables and drops
what isn't used. The struct (`g`) is brought up to date where other code may look at it:

- before a call: what the function writes of the registers that can carry arguments (x0..x8, v0..v7), and x29, x30, sp.
  After it those are read back. x19..x28 and v8..v15 need neither: AAPCS64 says every callee leaves them as it found
  them, so the local copies stay right and the callee saves and restores possibly stale ones. The scratch registers
  (x9..x18, v16..v31) carry nothing across a call. (Checked over every function of Pokémon Z-A 2.0.2's main and sdk: no
  callee takes an input in one, and no caller reads one a callee left, except where the call never returns.)
- before a return: the same, and what it writes of x19..x28 and v8..v15. Before a tail call or a jump the function can't
  follow, and around a call of the runtime's: everything, the flags too (the next piece of code may be a part of the
  same function; the runtime may look at any register, also through kernel_current_cpu).

Of x0..x8, v0..v7, x29, x30 and sp the struct gets only what the function has written since the two last agreed (its
entry, or the read after a call): the rest holds the same value there already (_stores). Half the writes before a call.

A function with a jump table used to have a label on every instruction, in case the table's emulation missed a target:
nothing could be optimised across them. Now the function has its real labels only, and an unknown target continues in
a second copy of it (f_<addr>_any), as generated, with all the labels.

Guest memory is still read and written in order, every time (GUEST_MEM, runtime/cpu.h).

Not for functions with entries or exits this can't see: a guest setjmp site (a longjmp restores the registers through
the struct), hook and randomizer sites (runtime code reads the struct there), FPCR / FPSR accesses.
Checked by tools/test_localregs.py.
"""
import re

_X = re.compile(r'c->x\[(\d+)\]')
_ASSIGN = r'\s*(?:(?:[-+*/%&|^]|<<|>>)?=(?!=)|\+\+|--)'
_XW = re.compile(rf'(?:c->x\[(\d+)\]{_ASSIGN}|&c->x\[(\d+)\])')
_V = re.compile(r'c->v\[(\d+)\]|\bV(?:S\d+|SF\d+)\((\d+)\)|\bVREG\(\w+, (\d+)\)|\bVQ\(\w+, \d, (\d+)\)|\bVW\(\w+, \d, (\d+),'
                r'|\bSV_FOP_[SD]\(\w+, \d, (\d+),|\bFP_SET[SD]\((\d+),')
_VMACRO = re.compile(r'\b(V[A-Z0-9_]+|SV_\w+|FP_SET\w*)\(')
_KNOWN = re.compile(r'VS\d+|VSF\d+|VREG|VQ|VW|SV_FOP_[SD]|FP_SET[SD]')
_HELPER = re.compile(r'\b(?:sl|sv|fp)_\w+\(c, ([^;]*)\)')  # they take register numbers: any argument may be one
_NUM = re.compile(r'(?<![\w.])(\d+)(?![\w.])')
_FP = re.compile(r'\bSV_FOP_|\b(?:sv|fp|op|vop|cmp|vcmp|toint|fromint|frint|vfrint|vtoint|vfromint|pair|simd|v?r\w+e)_\w*\(c\b')
_FIELD = re.compile(r'c->([a-z]\w*)')
_FIELDS = {'x', 'v', 'sp', 'pc', 'nzcv', 'tpidr', 'tpidrro', 'excl_addr', 'excl_val', 'excl_val2'}
_LABEL = re.compile(r'(L_[0-9a-f]+):;$')
_TAIL = re.compile(r'__attribute__\(\(musttail\)\) return (\w+)\(c\);')
_CALL = re.compile(r'(?<![\w.])(f_[0-9a-f]+|rt_\w+)\(c([,)][^;]*);')
_RT = re.compile(r'\brt_(?!dispatch\b|udf\b|svc\b)')
_ANY = re.compile(r'(?<![\w.>])(f_[0-9a-f]+|rt_\w+)\(')
_DECL = re.compile(r'(?:^|[\s(;{])(?!(?:return|else|do)\b)[A-Za-z_]\w*(?: \**| ?\*+)$')  # (`int rt_x(`, `Cpu *rt_x(`; not `a * rt_x(`)
_TAKES = re.compile(r'\b(\w+)\(c\s*[,)]')
# the helpers that take the registers (cpu.h, simd.h, simd_fp.h: all inline, they work on the local copy)
_INLINE = re.compile(r'(?:COND|FLAG)_\w+|(?:ld|st)xp?\d+|(?:adds|subs|logic|adcs?|sbcs?)\d+|(?:sl|sv|fp|op|cmp|vcmp|simd|pair)_\w+|'
                     r'v?(?:toint|fromint|frint|rsqrte|recpe)_\w')
_BARE = re.compile(r'(?<!\w\()\bc\b(?!->)|\bc->[xv]\b(?!\[)')
# a register written in a way _XW doesn't see: `++c->x[0]`, `(c->x[0]) = 1`, `c->x[i] = 1`
_UNSEEN = re.compile(r'(?:\+\+|--)[\s(]*c->|\(\s*c->(?:sp|[xv]\[\d+\])\s*\)\s*(?:(?:[-+*/%&|^]|<<|>>)?=(?!=)|\+\+|--)|c->[xv]\[(?!\d+\])')
# a copy to or from a register's address. Longer than the register it takes the next ones along, which no pattern counts
_COPY = re.compile(r'mem(?:cpy|move|set)\(')
_RET = re.compile(r'\breturn;')
_END = '    __attribute__((musttail)) return rt_dispatch(c);'


def _close(s, i):
    """The index of the parenthesis that closes the one before s[i]."""
    depth = 1
    while depth:
        depth += {'(': 1, ')': -1}.get(s[i], 0)
        i += 1
    return i - 1


def _runtime(s):
    """A line that calls the runtime (tools/patches.py, za_patches.py: any C, a call may stand in an expression). One
    without the registers as an argument may read them too (kernel_current_cpu)."""
    out, i = '', 0
    while m := _ANY.search(s, i):
        name, end = m.group(1), _close(s, m.end())
        before, args = out + s[i:m.start()], s[m.end():end]
        i = end + 1
        if _DECL.search(before):
            out = before + m.group() + args + ')'
            continue
        regs = re.match(r'c\s*(?:,|$)', args)
        call = f'{name}({"g" + _runtime(args[1:]) if regs else _runtime(args)})'
        guest = re.fullmatch(r'f_[0-9a-f]+|rt_dispatch', name)
        sync, back = ('OUT_CALL', 'IN_CALL') if guest else ('OUT_JUMP', 'IN_ALL' if regs else '')
        b = before.rstrip()
        stmt = s.startswith(';', i) and (not b or b[-1] in ';{}' or re.search(r'\belse$', b))
        if s.startswith(';', i) and b.endswith(')'):  # `if (...) rt_x(c);`, or a cast
            j, depth = len(b) - 1, 1
            while depth and j:
                j -= 1
                depth += {')': 1, '(': -1}.get(b[j], 0)
            stmt = re.search(r'\b(?:if|while|for)\s*$', b[:j])
        if stmt:
            out, i = before + f'{{ {sync} {call}; {back} }}', i + 1
        elif back:
            out = before + f'({{ {sync} __auto_type r_ = {call}; {back} r_; }})'
        else:
            out = before + f'({{ {sync} {call}; }})'
    return out + s[i:]


def _long_copy(s):
    """Whether a memcpy, memmove or memset on a register's address may reach past that register."""
    for m in _COPY.finditer(s):
        args = s[m.end():_close(s, m.end())]
        if '&c->' in args:
            size = args.rpartition(',')[2].strip()
            if not size.isdecimal() or int(size) > (16 if '&c->x' not in args and '&c->sp' not in args else 8) or \
                    re.search(r'&c->(?:sp|[xv]\[\d+\])(?!\s*,)', args):
                return True
    return False


_GOTO = re.compile(r'\bgoto (\w+);')
_LINE_LABEL = re.compile(r'(\w+):;')
_SPW = re.compile(rf'\bc->sp{_ASSIGN}|&c->sp\b')
_OUT = re.compile(r'\bOUT_(?:CALL|JUMP|RET)\b')
_WHOLE = re.compile(r'\s*(?:OUT_RET)?')  # (a line that ends in none of ; { and } and is one all the same)
_NOTE = re.compile(r'(?:\s*/\*(?:(?!\*/).)*\*/)+\s*$')
_MAYBE = re.compile(r'\b(?:if|else|while|for|do|switch|case|goto)\b|[?]|&&|\|\|')
_LEAVES = re.compile(r'\s*(?:goto \w+;|return;|\{ OUT_JUMP __attribute__\(\(musttail\)\) return [^;]*; \})$')
_LOOP = re.compile(r'\b(?:for|while|do|goto)\b')
# a register's address, but for one lane of a vector (`((sa32 *)&c->v[24])[0]`) and an argument of a call: it may be kept
_KEPT = re.compile(r'(?:&|[=(,{;?:]\s*&\s+)c->(?!v\[\d+\]\)\[)')
_ARG = re.compile(r'\w\((?:[^()]*,)?\s*&c->(?:sp|[xv]\[\d+\])\s*[,)]')
_SP = 1 << 64
_ALL = (1 << 65) - 1


def _writes(ln, vec):
    """The registers a line may write, as bits (x0.. from 0, v0.. from 32, sp 64). A vector register counts whenever the
    line names it."""
    w = 0
    if 'c->x[' in ln:
        for a, b in _XW.findall(ln):
            w |= 1 << int(a or b)
    if 'c->sp' in ln and _SPW.search(ln):
        w |= _SP
    if vec and ('V' in ln or 'v[' in ln or '(c, ' in ln or 'FP_' in ln):
        for m in _V.findall(ln):
            for n in m:
                if n:
                    w |= 1 << 32 + int(n)
        if '(c, ' in ln:
            for args in _HELPER.findall(ln):
                for n in _NUM.findall(args):
                    if int(n) < 32:
                        for k in range(4):
                            w |= 1 << 32 + (int(n) + k & 31)
    return w


def _stores(out, defs, vec, shared):
    """Replaces the OUT_ macros in the lines of `out` by the writes that are needed there. shared: the registers (bits)
    IN_CALL reads back. One of them that no path has written since the function's entry or the last call has the same value
    in the struct, so its write is left out. Everything unclear counts as written: a line's own writes stand for before and
    after its call, a call that may not run clears nothing, and inside a block of several lines every write is made. The
    generator writes whole statements, one or more a line: with anything else, or a register's address kept in a variable,
    every write stays."""
    # runs of lines entered at the top only: [written since the start or the last call, a call passed, next run or None,
    # labels it may go to]
    runs, label, sites = [[0, False, None, ()]], {}, []
    run, depth, open_ = runs[0], 0, False
    for i, ln in enumerate(out):
        code = _NOTE.sub('', ln) if ln.endswith('*/') else ln
        if (code[-1:] not in ';{}' and not _WHOLE.fullmatch(code)) or ln.count('(') != ln.count(')') or \
                '&' in ln and 'c->' in ln and len(_KEPT.findall(ln)) > len(_ARG.findall(ln)):
            return out
        if not open_ and i or ':;' in ln and (m := _LINE_LABEL.match(ln)):
            if open_ or not i:
                run[2] = len(runs)
            run = [0, False, None, ()]
            runs.append(run)
            if ':;' in ln and (m := _LINE_LABEL.match(ln)):
                label[m.group(1)] = len(runs) - 1
        open_ = True
        inside = depth > 0
        if '{' in ln or '}' in ln:
            depth += ln.count('{') - ln.count('}')
            inside = inside or depth > 0
        w = _writes(ln, vec)
        if 'OUT_' in ln:
            # (a runtime call that isn't handed the registers: it may write the struct all the same, and isn't read back)
            blind = ln.count('OUT_JUMP') > ln.count('IN_ALL') + ln.count('musttail')
            if not inside and not (blind and (ln.count('OUT_') > 1 or _LOOP.search(ln))):
                sites.append((i, len(runs) - 1, run[1], run[0] | w))
            if blind or 'OUT_JUMP' in ln and 'IN_ALL' not in ln:
                w = _ALL
        if 'IN_' in ln and ('IN_CALL' in ln or 'IN_ALL' in ln) and not inside and not _MAYBE.search(ln):
            run[0], run[1] = w, True
        else:
            run[0] |= w
        if 'goto' in ln or 'return' in ln:
            run[3] = _GOTO.findall(ln)
            if ln.count('goto') != len(run[3]):
                return out
            if inside or not _LEAVES.match(ln):
                run[2] = len(runs)
            open_ = False
    if depth or any(t not in label for r in runs for t in r[3]):
        return out
    dirty, work = [None] * (len(runs) + 1), [0]
    dirty[0] = 0
    while work:
        r = work.pop()
        if r == len(runs):
            continue
        w, called, after, to = runs[r]
        d = w if called else dirty[r] | w
        for j in [label[t] for t in to] + ([after] if after is not None else []):
            if dirty[j] is None or d & ~dirty[j]:
                dirty[j] = d | (dirty[j] or 0)
                work.append(j)
    puts = {}
    for k in ('OUT_CALL', 'OUT_JUMP', 'OUT_RET'):
        if k in defs:
            puts[k] = [(_SP if m.group(3) else 1 << int(m.group(2)) + (32 if m.group(1) == 'v' else 0), t)
                       if (m := _PUT.fullmatch(t)) else (0, t) for t in _STMT.findall(defs[k])]
    for i, r, called, w in sites:
        if dirty[r] is None:
            continue
        d = w if called else dirty[r] | w

        def need(m):
            keep = [t for b, t in puts[m.group(0)] if not b & shared or b & d]
            return m.group(0) if len(keep) == len(puts[m.group(0)]) else ' '.join(keep)
        out[i] = _OUT.sub(need, out[i])
    return out


_STMT = re.compile(r'[^; ][^;]*;')
_PUT = re.compile(r'g->(?:(x|v)\[(\d+)\] = c->\1\[\2\]|(sp) = c->sp);')


def promote(lines, name):
    """lines: a generated function, its first two lines `void f(Cpu *c) {` and FN_ENTER, its last `}`. Returns the
    function on a local register copy (with its _any twin before it when it has a dispatch switch), or None when it
    holds something this doesn't know."""
    body = '\n'.join(lines[2:-1]).split('\n')
    text = '\n'.join(body)
    if not set(_FIELD.findall(text)) <= _FIELDS or '__asm__' in text or 'setjmp' in text:
        return None
    if any(not _INLINE.fullmatch(n) and not n.startswith(('f_', 'rt_', 'hle_')) for n in set(_TAKES.findall(text))):
        return None
    # (the struct reached some other way than by its fields or as a call's first argument: a patch's memset, a copy of c)
    if _BARE.search(text) or _UNSEEN.search(text) or '&c->' in text and _long_copy(text):
        return None
    vec = any(k in text for k in ('c->v[', 'V', 'FP_', 'fp_', 'sl_', 'sv_'))  # (most functions: none, nothing to look for)
    if vec and any(not _KNOWN.fullmatch(m) for m in _VMACRO.findall(text)):
        return None
    twin = 'L_dispatch:' in body
    main = body[:body.index('L_dispatch:')] if twin else body
    text = '\n'.join(main)
    if not twin and len(main) < 4 and not _CALL.search(text):
        return None  # (a stub: nothing to gain)
    x = sorted({int(n) for n in _X.findall(text)})
    xw = sorted({int(a or b) for a, b in _XW.findall(text)})
    v = {int(n) for m in _V.findall(text) for n in m if n} if vec else set()
    for args in _HELPER.findall(text) if vec else ():
        for n in _NUM.findall(args):
            if int(n) < 32:
                v |= {(int(n) + k) & 31 for k in range(4)}  # (up to four consecutive registers: LD4, TBL)
    v = sorted(v)
    sp = 'c->sp' in text
    flags = 'nzcv' in text or 'COND_' in text or re.search(r'\b(COND_\w+|FLAG_\w)\(c\)|\b(adds|subs|logic|adc|sbc)\w*\(c\b', text)
    fp = vec and _FP.search(text)
    excl = ('dx' in text or 'tx' in text or 'c->excl' in text) and re.search(r'\b(ld|st)xp?\d+\(c\b|c->excl', text)
    tls = [f for f in ('tpidr', 'tpidrro') if re.search(rf'c->{f}\b', text)]
    tlsw = [f for f in tls if re.search(rf'c->{f}\s*=(?!=)', text)]
    call_x = [n for n in x if n <= 8 or n >= 29]
    call_v = [n for n in v if n <= 7]

    def get(xs, vs):
        s = [f'c->x[{n}] = g->x[{n}];' for n in xs] + [f'c->v[{n}] = g->v[{n}];' for n in vs]
        s += [f'c->{f} = g->{f};' for f in tls]
        if sp:
            s.append('c->sp = g->sp;')
        if flags:
            s.append('c->nzcv = g->nzcv;')
        if excl:
            s.append('c->excl_addr = g->excl_addr; c->excl_val = g->excl_val; c->excl_val2 = g->excl_val2;')
        s.append('c->fpcr = simd_fpcr_local(g->fpcr);' if fp else 'c->fpcr = g->fpcr;')
        return ' '.join(s)

    def put(xs, vs, jump=False):
        s = [f'g->x[{n}] = c->x[{n}];' for n in xs] + [f'g->v[{n}] = c->v[{n}];' for n in vs]
        s += [f'g->{f} = c->{f};' for f in tlsw]  # (a thread's start sets its own)
        if sp:
            s.append('g->sp = c->sp;')
        if jump and flags:
            s.append('g->nzcv = c->nzcv;')
        if jump and excl:
            s.append('g->excl_addr = c->excl_addr; g->excl_val = c->excl_val; g->excl_val2 = c->excl_val2;')
        return ' '.join(s)

    used = set(re.findall(r'goto (L_[0-9a-f]+);', text))
    out, rets = [], 0
    for ln in main:  # (the plain string tests first: most lines hold none of it, and there are 20 million)
        if ln.startswith('L_') and (m := _LABEL.match(ln)):
            if m.group(1) in used:
                out.append(ln)
            continue
        if 'c->pc' in ln or 'L_dispatch' in ln:
            ln = ln.replace('c->pc = ', 'g->pc = ').replace('goto L_dispatch;', 'goto L_any;')
            if 'c->pc' in ln:
                return None
        if 'return' in ln:
            ln, n = _RET.subn('goto L_ret;', ln)
            rets += n
            if '(c);' in ln:
                ln = _TAIL.sub(r'{ OUT_JUMP __attribute__((musttail)) return \1(g); }', ln)
            if 'return' in ln.replace('((musttail)) return', ''):
                return None
        if 'rt_' in ln and _RT.search(ln):
            ln = _runtime(ln)
        elif '(c' in ln and ('f_' in ln or 'rt_' in ln) and (m := _CALL.search(ln)):
            rt = not re.fullmatch(r'f_[0-9a-f]+|rt_dispatch', m.group(1))  # (runtime code may look at any)
            ln = _CALL.sub(r'{ OUT_JUMP \1(g\2; IN_ALL }' if rt else r'{ OUT_CALL \1(g\2; IN_CALL }', ln)
        if '(c' in ln and any(not _INLINE.fullmatch(n) for n in _TAKES.findall(ln)):
            return None
        out.append(ln)
    defs = {'IN_ALL': get(x, v), 'IN_CALL': get(call_x, call_v), 'OUT_CALL': put([n for n in xw if n in call_x], call_v),
            'OUT_RET': put([n for n in xw if n <= 8 or n >= 19], [n for n in v if n <= 15]), 'OUT_JUMP': put(xw, v, True)}
    if rets:
        out += ['L_ret:;', '    OUT_RET', '    return;']
    if twin:
        out += ['L_any:;', f'    OUT_JUMP __attribute__((musttail)) return {name}_any(g);']
    shared = sum(1 << n for n in call_x) | sum(1 << 32 + n for n in call_v) | (_SP if sp else 0)
    out = _stores(out, defs, vec, shared)
    out = [lines[0], lines[1], '    Cpu l_, *const g = c;', '    { Cpu *const c = &l_;', '    IN_ALL'] + out + ['    }', '}']
    defs = {k: d for k, d in defs.items() if any(k in ln for ln in out)}
    out = [f'#define {k} {d}' for k, d in defs.items()] + out + [f'#undef {k}' for k in defs]
    if twin:
        out = [f'static __attribute__((noinline, cold)) void {name}_any(Cpu *c) {{', '    goto L_dispatch;'] + body + ['}'] + out
    return out
