"""Pokémon Legends: Z-A's game patches (tools/gen.py: exefs/main builds in ZA_BUILDS), apart from tools/patches.py:
that one builds Link's Awakening's tables from its address table on import (tools/game_addresses.py), which has no
Z-A version."""
import struct

# Frame mode: the game's frame clock (f_70019e3730) reads its configured "vsyncs per frame - 1" byte (1 on the
# Switch: 30 fps) from [[x19, #0x40], #0x20]; it sets the present interval from it and hands every subsystem
# max(that, the vsyncs that really passed) as the frame's step. Through rt_za_frame_cfg the 60 fps option makes it 0:
# a present every vsync and a 1/60 s step - the world keeps its speed.
ZA_BUILDS = {'7222e13ecf6adb32': 0x70019e37a8,  # 1.0.0
             '8a1c86c437394b69': 0x7001b29cf8,  # 2.0.0 (Mega Dimension; the same function)
             'b1f12fd919eae86a': 0x7001b296d8}  # 2.0.2


def _za_frame_cfg(gen, a):
    w = struct.unpack_from('<I', gen.nso.image, a - gen.base)[0]
    assert w == 0x39c08134, hex(w)  # ldrsb w20, [x9, #0x20]
    return ('{ extern int32_t rt_za_frame_cfg(int32_t); '
            'c->x[20] = (uint32_t)rt_za_frame_cfg((int8_t)LD8(c->x[9] + 0x20)); }'
            f'  /* {a:#x}: ldrsb w20, [x9, #0x20] (frame mode) */')


# The frame step's duration read (`ldr x8, [x1, #8]` at the function's head, 0x68 before the config read above). Its
# result is the world step, an integer number of 1/60 s vsyncs; runtime/hle/framepace.c rt_za_frame_dt makes it track
# wall-clock time instead of the frame rate (no slow motion below the chosen rate; F1 > Constant game speed).
FRAME_DT = {b: a - 0x68 for b, a in ZA_BUILDS.items()}


def _za_frame_dt(gen, a):
    w = struct.unpack_from('<I', gen.nso.image, a - gen.base)[0]
    if w != 0xf9400428:  # (not this shape: another build's layout - the plain load, no decoupling)
        return 'c->x[8] = LD64(c->x[1] + 8);'
    return ('{ extern uint64_t rt_za_frame_dt(uint64_t); '
            'c->x[8] = rt_za_frame_dt(LD64(c->x[1] + 8)); }'
            f'  /* {a:#x}: ldr x8, [x1, #8] (frame duration -> world step, decoupled from the frame rate) */')


# The frame clock's update loop hands each clock channel the frame's step: `mov w2, w20` (0xa0 after the config read).
# In the game's 60 fps mode w20 is the configured 0 whatever the frame took, so the duration above never reaches it;
# runtime/hle/framepace.c rt_za_frame_step hands on max(w20, the accumulator's step) instead, leaving the frame
# clock's mode logic alone (LARECOMP_FRAME_STEP=0: w20). The channel's index (w22, the loop's counter) goes along:
# channel 0 keeps the game's own step (two ticks there leave the player stuck after a roll). (c->x[22] is current
# here: regpromote.py leaves patched functions' registers in the Cpu struct.) 2.0.2 and 2.0.0: the function is the
# same in both (0x200 bytes compared, only BL / ADRP+ADD targets differ), `mov w2, w20` at the same offset. 1.0.0 at
# that offset too, unchecked (no 1.0.0 files here): the word is checked at build time and anything else keeps the plain
# move, as FRAME_DT does. Without this hook the per-frame mode can't hold channel 0 back, and a roll left the player
# stuck on 1.0.0 (#188, ~45 fps): runtime/hle/framepace.c keeps that mode off where the hook never runs.
FRAME_STEP = {b: a + 0xa0 for b, a in ZA_BUILDS.items()}  # 2.0.2 0x7001b29778, 2.0.0 0x7001b29d98, 1.0.0 0x70019e3848


def _za_frame_step(gen, a):
    w = struct.unpack_from('<I', gen.nso.image, a - gen.base)[0]
    if w != 0x2a1403e2:  # mov w2, w20 (not this shape: another layout - the plain move, no per-channel step)
        return 'c->x[2] = (uint32_t)c->x[20];'
    return ('{ extern uint32_t rt_za_frame_step(uint32_t, uint32_t); '
            'c->x[2] = rt_za_frame_step((uint32_t)c->x[20], (uint32_t)c->x[22]); }'
            f'  /* {a:#x}: mov w2, w20 (the channels\' step -> the decoupled one, any frame mode) */')


# The archive reader's OodleLZ_Decompress call (`bl` in f_7001a9bd38 on 2.0.0 / f_7001a9b718 on 2.0.2, matched by
# 0xa0 bytes with BL / ADRP targets masked: one hit) goes through runtime/services/fs.c rt_za_oodle_call, which decodes
# again when it returns 0 (#173 #206: right bytes, failed decode, only on Windows 11 build 26300). 1.0.0: not located
# (no 1.0.0 files here). The `bl`'s target is checked at build time; anything else keeps the plain call.
OODLE_CALL = {'8a1c86c437394b69': (0x7001a9bddc, 0x7001a9d000), 'b1f12fd919eae86a': (0x7001a9b7bc, 0x7001a9c9e0)}


def _za_oodle_call(gen, a, target):
    w = struct.unpack_from('<I', gen.nso.image, a - gen.base)[0]
    off = (w & 0x3ffffff) - (1 << 26 if w & 0x2000000 else 0)
    if w >> 26 != 0x25 or a + off * 4 != target:  # (not this call: the plain one)
        return f'c->x[30] = {a + 4:#x}ull; f_{target:x}(c);'
    return ('{ extern void rt_za_oodle_call(Cpu *, uint64_t); '
            f'c->x[30] = {a + 4:#x}ull; rt_za_oodle_call(c, {target:#x}ull); }}'
            f'  /* {a:#x}: bl {target:#x} (OodleLZ_Decompress, decoded again if it fails) */')


# The collision code's distance between two convex shapes (f_7000048720 on 2.0.2, called from one place): the runtime
# keeps the answers and hands one back when the same question comes again, every frame while the shapes stand still
# (runtime/hle/hull_memo.c). 2.0.2 only, the `bl` checked as above.
HULL_DISTANCE = {'b1f12fd919eae86a': (0x7000048638, 0x7000048720)}


def _za_hull_distance(gen, a, target):
    w = struct.unpack_from('<I', gen.nso.image, a - gen.base)[0]
    off = (w & 0x3ffffff) - (1 << 26 if w & 0x2000000 else 0)
    if w >> 26 != 0x25 or a + off * 4 != target:  # (not this call: the plain one)
        return f'c->x[30] = {a + 4:#x}ull; f_{target:x}(c);'
    return ('{ extern void rt_za_hull_distance(Cpu *, uint64_t); '
            f'c->x[30] = {a + 4:#x}ull; rt_za_hull_distance(c, {target:#x}ull); }}'
            f'  /* {a:#x}: bl {target:#x} (the distance between two shapes, kept while they stand still) */')


# Smooth distant animation: the per-frame animation update (f_7001dcdf40) reads one byte of each entity's context,
# `ldrb w8, [x8, #0x1f4]` ([x8] is [this+0x48]). Set: the entity is updated every frame. Clear: it goes through the
# reduced path that makes distant characters and Pokemon move in visible steps (about 24 of 70 entities are set in the
# station, chosen by distance and view). rt_za_smooth_anim (runtime/hle/framepace.c; F1 > Smooth distant animation, on
# by default) hands the update a set byte whatever the game chose; the loaded value is what the update tests, and later
# tests again, so the one patch covers both. Found and verified in game in MonZaMac (lucabravi/MonZaMac#150, the same
# game on macOS/Metal). 2.0.2 only: the address and the word are checked there and nowhere else.
SMOOTH_ANIM = {'b1f12fd919eae86a': 0x7001dcdf60}


def _za_smooth_anim(gen, a):
    w = struct.unpack_from('<I', gen.nso.image, a - gen.base)[0]
    assert w == 0x3947d108, hex(w)  # ldrb w8, [x8, #0x1f4]
    return ('{ extern uint8_t rt_za_smooth_anim(uint8_t); '
            'c->x[8] = rt_za_smooth_anim((uint8_t)LD8(c->x[8] + 0x1f4)); }'
            f'  /* {a:#x}: ldrb w8, [x8, #0x1f4] (the entity updates every frame: distant ones too) */')


# The real rate (2.0.2). The game's action clock (f_700013b0c8, channel 0's duration) rounds that duration UP to a class -
# 60 / 30 / 20 / 15 / 12 fps - and keeps the class in two globals. Action states count time with it (+1 or +2 ticks an
# update), movement and UI timelines scale by a table of those five rates, and a few lengths are picked as 15 or 30
# frames. Right at exactly 16.7 and 33.3 ms, wrong between and above: at 40 fps every update of 25 ms counts two ticks
# (33.3 ms), so a 32-tick state (0x70005556a4, a climb's end) lasts 400 ms instead of 533. That is why no shape of channel 0's steps
# suited ladders, rolls and landings at once (#179 #188 #224 #237 #309 #384). Here each of those places takes the ticks
# really owed and the real rate instead (runtime/hle/framepace.c rt_za_action_clock); at 60 and 30 the values are the game's own.
# Tables NOT touched: 0x700330f800 and the first use of 0x700330e4b0 are indexed by a clip's authored rate, not the class.
_B = 0x7000000000
_U, _F = '{ extern uint32_t rt_za_rate_u(uint32_t); ', '{ extern float rt_za_rate_f(uint32_t); float f_; uint32_t u_; '
TICKS, FPS_I, PART, TURN = range(4)                          # rt_za_rate_u
FPS, PER30, PER30_INV, DT, K35, K18, K25, PER60 = range(8)  # rt_za_rate_f


def _setf(reg, expr):  # a scalar float write: the rest of the vector register is zeroed, as the instruction does
    return f'f_ = {expr}; __builtin_memcpy(&u_, &f_, 4); c->v[{reg}] = u_; '


def _getf(reg):
    return f'(__extension__({{ uint32_t r_ = (uint32_t)c->v[{reg}]; float g_; __builtin_memcpy(&g_, &r_, 4); g_; }}))'


def _rate(reg):
    return _F + _setf(reg, f'rt_za_rate_f({FPS})') + '}'


def _event(base, off, at):  # a counter compared with == next: hand it over as equal on the update that reaches or passes it
    return ('{ extern uint32_t rt_za_ticked(uint64_t); ' + f'uint32_t n_ = LD32(c->x[{base}] + {off:#x}); '
            f'c->x[8] = n_ - {at:#x}u < rt_za_ticked(c->x[{base}] + {off:#x}) ? {at:#x}u : n_ == {at:#x}u ? {at + 1:#x}u : n_; }}')


def _ticks(reg, base, off):  # the ticks for the counter at [x<base>, #off]
    return ('{ extern uint32_t rt_za_ticks(uint64_t, uint32_t); '
            f'c->x[{reg}] = rt_za_ticks(c->x[{base}] + {off:#x}, LD32(c->x[{base}] + {off:#x})); }}')


def _turn(expr):  # one more or less an update, in a count of updates: at most sixty of them a second
    return _U + f'uint32_t t_ = rt_za_rate_u({TURN}); {expr}; }}'


def _past(end):  # a counter (w10) compared before this update's ticks are added, `end` or more: over once end + 1 have passed
    return ('{ extern _Bool rt_za_past(uint64_t, uint32_t, uint32_t, _Bool); '
            f'c->x[11] = rt_za_past(c->x[20], (uint32_t)c->x[10], {end}, {_getf(0)} > 0); }}')


def _flags_hi(reg):  # `cmp wN, #9` of a wait of ten updates (a third of a second at 30 fps): over once that time has passed too
    return (_U + f'uint32_t n_ = (uint32_t)c->x[{reg}]; '
            f'c->nzcv = n_ > 9 && 3 * n_ + 1 > rt_za_rate_u({FPS_I}) ? 0x20000000ull : 0x60000000ull; }}')


def _count(end):  # fadd s0, s0, #1.0 toward a number of 30 fps frames kept at [sp, #end]: ends on it exactly
    return ('{ extern uint32_t rt_za_count(uint32_t, uint32_t); '
            f'c->v[0] = rt_za_count((uint32_t)c->v[0], LD32(c->sp + {end:#x})); }}')


def _period(reg, addr, vec=False):  # a duration looked up by class (the clocks' own five-entry table)
    return ('{ extern uint64_t rt_za_period(uint64_t); '
            f'c->{"v" if vec else "x"}[{reg}] = rt_za_period(LD64({addr})); }}')


def _real_rate_sites():
    t = {0x13b1a0: (0xf9400408, '{ extern uint64_t rt_za_action_clock(uint64_t); c->x[8] = rt_za_action_clock(LD64(c->x[0] + 8)); }')}
    # counters: cinc wN, wN, ne / eq (1 or 2 ticks), and where each is kept
    for a, w, base, off in ((0x698d08, 0x1a880508, 20, 0x60), (0x982518, 0x1a880508, 20, 0x80), (0xdb18a0, 0x1a880508, 19, 0x60),
                            (0xdb29d8, 0x1a880508, 19, 0x60), (0xdb2eb8, 0x1a880508, 20, 0x60), (0xdb3ee0, 0x1a880508, 20, 0x60),
                            (0xdb430c, 0x1a880508, 19, 0x60), (0xc1ec64, 0x1a881508, 19, 0x60), (0xdb46e4, 0x1a881508, 19, 0x60)):
        t[a] = (w, _ticks(8, base, off))
    t[0x555824] = (0x1a890529, _U + f'c->x[9] = rt_za_rate_u({TICKS}); }}')
    t[0x555814], t[0x555a18] = (0x1a9fd7eb, _past(12)), (0x1a9fb7eb, _past('(uint32_t)c->x[11]'))  # (a ladder's rungs and ends)
    t[0x2202a8] = (None, _U + f'c->x[9] = (uint32_t)-rt_za_rate_u({TICKS}); }}')  # (a countdown)
    t[0x698e18] = (0xb9406288, _event(20, 0x60, 0x30))
    # counts of updates: objects renewed every 25 to 35; the object manager's wait for a job, which ends in abort() after 600
    # (three a frame: 0.2 s at 1000 fps); an action's wait, given up after 600; a wait of seven; link play's messages sent again
    # every 30, and a wait there
    t[0x126358] = (0x51000508, _turn('c->x[8] = (uint32_t)c->x[8] - t_'))
    t[0x1cdbd60] = t[0x389658] = t[0x95f76c] = t[0xab0e48] = (0x11000508, _turn('c->x[8] = (uint32_t)c->x[8] + t_'))
    t[0x1002490] = (0x11000509, _turn('c->x[9] = (uint32_t)c->x[8] + t_'))
    t[0x960c44] = (0x71000508, _turn('c->x[8] = subs32(c, (uint32_t)c->x[8], t_)'))
    # a turn of a tenth of the angle left an update, and one of 3 degrees
    t[0x1e1da84] = (0x72a7b988, '{ extern uint32_t rt_za_ease(float); c->x[8] = rt_za_ease(.1f); }')
    t[0x1d8dc44] = (0x1e270101, _F + _setf(1, f'.05235988f * rt_za_rate_f({PER60})') + '}')
    t[0xdb2b04] = t[0xdb2b70] = (0xb9406268, _event(19, 0x60, 0x56))
    # table loads: ldr sN, [table, class]
    for a, w, r in ((0x21c580, 0xbc697982, 2), (0xa9943c, 0xbc687921, 1), (0x2ab38a8, 0xbc687920, 0), (0x2ab38d0, 0xbc687920, 0),
                    (0xdb0664, 0xbc687923, 3), (0x1e75c18, 0xbc687920, 0), (0xde1764, 0xbc687920, 0), (0xde2330, 0xbc687920, 0),
                    (0x49db24, 0xbc687922, 2), (0x47d390, 0xbc687921, 1), (0xdefa20, 0xbc687921, 1), (0x9e51b8, 0xbc687aa9, 9)):
        t[a] = (w, _rate(r))
    # switches on the class: always its 30 fps case (which scales by 1), the real scale after it
    t[0x21c518], t[0x640e4c], t[0x2905768] = (0xb940014a, 'c->x[10] = 1;'), (0xb9400108, 'c->x[8] = 1;'), (0xb9400108, 'c->x[8] = 1;')
    t[0x21c654] = (0x1e251884, _F + _setf(3, _getf(3) + f' * rt_za_rate_f({PER30})') + _setf(5, f'rt_za_rate_f({FPS})') +
                   _setf(4, _getf(4) + ' / ' + _getf(5)) + '}')
    t[0x640e94] = (0xbd038264, _F + f'f_ = {_getf(4)} * rt_za_rate_f({PER30}); __builtin_memcpy(&u_, &f_, 4); ST32(c->x[19] + 0x380, u_); }}')
    t[0x640ea0] = (0x1e251861, _F + _setf(1, f'{_getf(3)} / rt_za_rate_f({FPS})') + '}')
    t[0x2905788] = (0xaa1303f6, _F + 'c->x[22] = c->x[19]; ' + _setf(11, f'rt_za_rate_f({FPS})') + _setf(9, f'rt_za_rate_f({K18})') +
                    f'f_ = rt_za_rate_f({K35}); __builtin_memcpy(&u_, &f_, 4); c->x[8] = u_; }}')
    # UI timelines: frames per update by their own channel's duration (their class compares pick s0; the division after it)
    for ld, dv in ((0x1026d20, 0x1026d80), (0x1026dd4, 0x1026e34)):
        t[ld] = (0xf9400408, '{ extern void rt_za_timeline_dur(uint64_t); c->x[8] = LD64(c->x[0] + 8); rt_za_timeline_dur(c->x[8]); }')
        t[dv] = (0x1e201922, '{ extern float rt_za_timeline_fps(void); float f_; uint32_t u_; ' + _setf(0, 'rt_za_timeline_fps()') +
                 _setf(2, _getf(9) + ' / ' + _getf(0)) + '}')
    t[0x102757c] = t[0x1026d20]
    t[0x10275e0] = (0x1e201942, '{ extern float rt_za_timeline_fps(void); float f_; uint32_t u_; ' + _setf(0, 'rt_za_timeline_fps()') +
                    _setf(2, _getf(10) + ' / ' + _getf(0)) + '}')
    # glides to a spot (f_700019ada0: 1/n of the way left an update, n counting down): the length is a byte at +0x98d, 15
    # updates (30 fps) or 30 (60 fps). Always the 60 fps one here, and the count goes by the real time
    for a, w, r in ((0x4f21d4, 0x39263688, 20), (0x542d64, 0x392636a8, 21), (0x5454fc, 0x39263668, 19), (0x862a04, 0x392636e8, 23),
                    (0x87d0c0, 0x39263668, 19), (0x8e75d8, 0x392636a8, 21), (0x9734ac, 0x392636e8, 23), (0xa5fb6c, 0x392636c8, 22),
                    (0xbc2460, 0x39263668, 19), (0xda6c1c, 0x39263668, 19), (0xda7840, 0x39263668, 19)):
        t[a] = (w, f'ST8(c->x[{r}] + 0x98d, 30);')
    t[0x332aa0] = (0x5281e008, 'c->x[8] = 0x1e00;')  # (the length a new one starts with, 15, and the flag before it)
    # (two take the 30 fps length as an argument and double it at 60)
    t[0x1370ec] = t[0x3eea6c] = (0xb9400108, 'c->x[8] = 1;')
    for a, w, r, o in ((0x137100, 0x39263674, 20, 19), (0x3eea80, 0x39263695, 21, 20)):
        t[a] = (w, f'c->x[{r}] = (uint32_t)c->x[{r}] < 128 ? 2 * (uint32_t)c->x[{r}] : 255; ST8(c->x[{o}] + 0x98d, c->x[{r}]);')
    t[0x19af08] = (0x1e230102, '{ extern float rt_za_glide(uint32_t); extern uint32_t rt_za_glide_left(uint32_t); float f_; uint32_t u_; ' +
                   _setf(2, 'rt_za_glide((uint32_t)c->x[8])') + 'c->x[8] = rt_za_glide_left((uint32_t)c->x[8]) + 1; }')  # (1 comes off next)
    t[0x2ab1688] = (0x1ac92100, _U + f'c->x[0] = ((uint32_t)c->x[8] * rt_za_rate_u({FPS_I}) + 15) / 30; }}')
    t[0x25e848] = (0xbc685928, _F + _setf(8, f'rt_za_rate_f({K25})') + '}')  # (a squared distance per update)
    # steps written as 1/30 s an update (camera shakes, the timer after a move, a throw's correction, two gauges): its seconds
    # (0x21a68c: the same timer's last step, -1/30)
    for a, w, r in ((0x9d3d70, 0xbd48d900, 0), (0xc2b1fc, 0xbd498900, 0), (0x6726f8, 0xbd498901, 1), (0x21a91c, 0xbd498901, 1),
                    (0x26c1b54, 0xbd498904, 4), (0x64da74, 0x1e270101, 1), (0x64db08, 0x1e270101, 1)):
        t[a] = (w, _F + _setf(r, f'rt_za_rate_f({DT})') + '}')
    t[0x21a68c] = (0xbd468101, _F + _setf(1, f'-rt_za_rate_f({DT})') + '}')
    # numbers counting up and waits that add one 30 fps frame an update
    t[0xa75710] = (0x1e212800, _count(0x20))
    t[0x2d274c4] = (0x1e212800, _count(0x28))
    t[0x2d273f4] = (0x1e3e1001, _F + _setf(1, f'-rt_za_rate_f({PER30})') + '}')
    t[0x2d38794] = (0x1e2e1001, _F + _setf(1, f'rt_za_rate_f({PER30})') + '}')
    t[0x2d38b1c] = (0x1e2e1002, _F + _setf(2, f'rt_za_rate_f({PER30})') + '}')
    # waits counted in updates: a third of a second in menus, one second, 1/15 s of standing still, an AI move's delay
    t[0xaf868c] = (0x7100253f, _flags_hi(9))
    t[0x2d6ab64] = t[0x2d6ab74] = (0x7100251f, _flags_hi(8))
    t[0x2ba7268] = (0x1a881128, _U + f'c->x[8] = rt_za_rate_u({FPS_I}); }}')
    t[0x25e9a8] = (0x1a880128, _U + f'c->x[8] = (rt_za_rate_u({FPS_I}) + 14) / 15; }}')
    t[0x8b5154] = (0x0b080168, _U + f'c->x[8] = (uint32_t)c->x[11] + ((uint32_t)c->x[8] * rt_za_rate_u({FPS_I}) + 30) / 60; }}')
    # a landing still in the falling pose after 6 ticks is played again; that pose blends out over 100 ms, and carried ticks
    # can count to 6 a little before: 7 then
    t[0xdb2e8c] = (0xb9406288, _U + f'c->x[8] = LD32(c->x[20] + 0x60) - rt_za_rate_u({PART}); }}')
    # durations by class: the clocks' set functions, and the dynamic resolution's frame budget
    t[0x1b2a0ec] = t[0x1b54084] = t[0x29f421c] = (0xf862d902, _period(2, 'c->x[8] + ((uint64_t)(int64_t)(int32_t)c->x[2] << 3)'))
    t[0x113054] = t[0x113408] = (0xfc687921, _period(1, 'c->x[9] + (c->x[8] << 3)', True))
    # (an effect's step halved and its velocity doubled in the 60 fps class only)
    t[0x1e8b714] = (0x1e200821, _F + _setf(1, _getf(1) + f' * rt_za_rate_f({PER30})') + '}')
    t[0x1e8b718] = (0x4e23d463, '{ extern float rt_za_rate_f(uint32_t); float l_[4], k_ = rt_za_rate_f(%d); __builtin_memcpy(l_, &c->v[3], 16); '
                    'for (int i_ = 0; i_ < 4; i_++) l_[i_] *= k_; __builtin_memcpy(&c->v[3], l_, 16); }' % PER30_INV)
    return t


REAL_RATE = {'b1f12fd919eae86a': _real_rate_sites}


def _real_rate(word, code):
    def emit(gen, a):
        w = struct.unpack_from('<I', gen.nso.image, a - gen.base)[0]
        assert word is None or w == word, f'{a:#x}: {w:#x}, expected {word:#x}'
        return f'{code}  /* {a:#x}: the real rate, not its class */'
    return emit


def za_patches(build):
    out = {ZA_BUILDS[build]: _za_frame_cfg}
    if build in FRAME_DT:
        out[FRAME_DT[build]] = _za_frame_dt
    if build in FRAME_STEP:
        out[FRAME_STEP[build]] = _za_frame_step
    if build in OODLE_CALL:
        a, target = OODLE_CALL[build]
        out[a] = lambda gen, a, target=target: _za_oodle_call(gen, a, target)
    if build in HULL_DISTANCE:
        a, target = HULL_DISTANCE[build]
        out[a] = lambda gen, a, target=target: _za_hull_distance(gen, a, target)
    if build in SMOOTH_ANIM:
        out[SMOOTH_ANIM[build]] = _za_smooth_anim
    if build in REAL_RATE:
        for a, (word, code) in REAL_RATE[build]().items():
            assert _B + a not in out, hex(a)
            out[_B + a] = _real_rate(word, code)
    return out
