#!/usr/bin/env python3
"""Barriers only where they are needed (runtime/nvn/vulkan/record.c "barriers", barrier_rules.h). No game files, no GPU.

test_lean_barriers.c runs that section of record.c, taken from the file, on random commands, and exec.c's own copies and
updates of guest memory. Read here from the sources, for what another branch may bring: every rec_Cmd* says what it touches,
every vkCmd* of a caller's own is known, and exec.c tells ia_cpu_wrote of its writes to guest memory.
"""
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

root = Path(__file__).resolve().parent.parent
vk = root / 'runtime/nvn/vulkan'
read = lambda p: p.read_text(encoding='utf-8')
record, execc = read(vk / 'record.c'), read(vk / 'exec.c')


def cut(text, start, end):
    a = text.index(start)
    return text[a:text.index(end, a)]


# ---- the sources: what a merge can break without a word from the compiler, and then only flickers now and then
bad = []

# 1. Every rec_Cmd* says what it reads and writes, before its packet
HOOK = re.compile(r'\b(?:BAR_COPY|bar_pass_begin|bar_pass_end|bar_draw_in|bar_all_in)\(')
PACKET = re.compile(r'\b(?:CMD_QUEUE|push|xfer|barrier2|vkCmd\w+|\w+_run)\(')
NOTHING = {  # (and every Set*, Bind*: state)
    'PushConstants': 'state', 'BeginLabel': 'names for a debugger', 'EndLabel': 'names for a debugger',
    'ResetQueryPool': 'queries only', 'WriteTimestamp2': 'queries only', 'ClearAttachments': "its pass's own images, which the pass has said",
}
bodies = {m[1]: m[0] for m in re.finditer(r'^void rec_Cmd(\w+)\([^;{]*\) \{(?:[^\n]*\}\n|.*?\n\}\n)', record, re.S | re.M)}
names = set(bodies) | set(re.findall(r'\brec_Cmd(\w+)\(', read(vk / 'record.h')))  # (some are made by a macro: state)
assert len(bodies) > 25 and {'CopyImage', 'Dispatch', 'Draw'} <= set(bodies)
for n in sorted(names):
    if n in NOTHING or n.startswith(('Set', 'Bind')): continue
    hook, packet = HOOK.search(bodies.get(n, '')), PACKET.search(bodies.get(n, ''))
    if not hook or (packet and packet.start() < hook.start()):
        bad.append(f'rec_Cmd{n} (record.c) does not say what it reads and writes, so a barrier it needs can be left out: call bar_all_in(cb) '
                   'first in it, or a closer one of those under "barriers" there; if it touches no memory, add it to NOTHING here')
for n in ('BeginRendering', 'EndRendering'): assert 'if (bar_on && cb == bar_cb) bar_pass_' in bodies[n]  # (nothing of it when it is off)

# 2. The record doesn't see a vkCmd* past the recorder: those there are, by function, and why each is right
KNOWN = {
    ('compat.c', 'vkc_CmdPipelineBarrier2'): 'PipelineBarrier PipelineBarrier2',  # the recorder's own calls on older drivers
    ('compat.c', 'vkc_CmdWriteTimestamp2'): 'WriteTimestamp WriteTimestamp2',
    ('compat_rp.c', 'vkc_CmdBeginRendering'): 'BeginRenderPass BeginRendering',
    ('compat_rp.c', 'vkc_CmdEndRendering'): 'EndRenderPass EndRendering',
    ('device.c', 'create_device'): 'FillBuffer',            # a command buffer of its own, at the start
    ('exec.c', 'whole_import_probe_oom'): 'FillBuffer',     # the same
    ('exec.c', 'vk_gpuprof_mark_direct'): 'WriteTimestamp2',  # queries only
    ('exec.c', 'draw_'): 'CopyImageToBuffer',               # a test's look at a picture, right after a vk_full_barrier
    ('exec.c', 'fc_grid'): 'CopyImageToBuffer',             # the same
    ('xess.c', 'to_layout'): 'PipelineBarrier',             # in the upscaler's secondary command buffer (rec_CmdExecuteCommands: everything)
}
FUNCTION = re.compile(r'(?!(?:typedef|return|else)\b)[A-Za-z_][\w\s*]*?\b(\w+)\((?![^{]*;\s*$)')


def by_function(text):  # (line number, function, line without its comment)
    name = ''
    for i, line in enumerate(text.splitlines()):
        if m := FUNCTION.match(line): name = m[1]
        yield i, name, line.split('//')[0]


for f in sorted(p for p in vk.rglob('*') if p.suffix in ('.c', '.h', '.cpp')):
    for i, name, line in by_function(read(f)):
        for cmd in re.findall(r'\b(?:vkp_)?vkCmd(\w+)\(', line):
            if cmd.startswith(('Set', 'Bind', 'Push')) or cmd in KNOWN.get((f.name, name), '').split(): continue
            if f.name == 'record.c' and (name.startswith('rec_Cmd') or name.endswith('_run') or name == 'barrier2'): continue
            bad.append(f'vkCmd{cmd} in {name} ({f.name}:{i + 1}) goes past the record of what was written: use rec_Cmd{cmd}, or see that it is in a '
                       'command buffer of its own, after a rec_drain or right after a vk_full_barrier, and add it to KNOWN here')

# 3. The render thread's own writes to guest memory (memcpy, memmove, memset to an address, or through a pointer to plain numbers)
NOT_THE_GAMES = {  # nothing the indirect draws' records can be made of
    'rs_copy_make', 'snap_storage', 'draw_storage_copy', 'cbuf_info', 'mr_bind',  # copies into the renderer's ring
    'guest_heap_dmabuf', 'za_driver_make',                   # the memory's clearing at the start
}
lines, found = execc.splitlines(), 0
for i, name, line in by_function(execc):
    direct = re.search(r'\bmem(?:cpy|move|set)\(\(\w+ \*\)\(uintptr_t\)', line)
    pointer = re.search(r'\bu?int\d+_t \*\w+ = \((?:volatile )?u?int\d+_t \*\)\(uintptr_t\)', line)
    if not (direct or pointer) or name in NOT_THE_GAMES: continue
    found += 1
    if not any('ia_cpu_wrote(' in l for l in lines[i + 1:i + (2 if direct else 16)]):
        bad.append(f'{name} (exec.c:{i + 1}) writes guest memory and the indirect draws\' records are not told: call ia_cpu_wrote(address, size) '
                   f'on the next line, or add it to NOT_THE_GAMES here: {line.strip()}')
assert found >= 4

# 4. What exec.c tells the record about its draws and blocks: a line lost here costs a barrier and nothing says so
STORES = "that is how the record knows of a draw that writes more than its pass's images; one it isn't told of counts as reading only"
for name, line, why in (
    ('draw_', r'const bool stores = (?=[^;]*\bset_stores\b)', f'`stores` needs set_stores (a binding the shader may write): {STORES}'),
    ('draw_', r'const bool stores = (?=[^;]*\bxfb_on\b)', f'`stores` needs xfb_on (transform feedback): {STORES}'),
    ('draw_', r'const bool stores = (?=[^;]*\bvi->uses_gmem_store\b)(?=[^;]*\bfi->uses_gmem_store\b)',
     f'`stores` needs both uses_gmem_store (guest memory): {STORES}'),
    ('draw_', r'\brec_draw_reads\(nreads, set_views\);', 'rec_draw_reads(nreads, set_views) says what the draw samples and whether it writes'),
    ('stage_set', r'\bset_stores \|= b->type != ', f'set_stores has to be set for every kind of binding that may be written: {STORES}'),
    ('stage_set', r'\bset_views\[nset_views\+\+\] = ii\[n\]\.imageView;',
     'every sampled view goes into set_views: a pass keeps the barrier before it only if one of them was written since the last'),
    ('ia_claim', r'if \(pa < ia_first\) ia_first = pa;', 'ia_first goes down to each new block: ia_cpu_wrote looks only from there to ia_end'),
    ('ia_claim', r'if \(pa \+ 20 > ia_end\) ia_end = pa \+ 20;', 'ia_end goes up to the end of each new block: ia_cpu_wrote looks only from '
     'ia_first to there, and a write behind it would leave old records to the indirect draws'),
):
    body = re.search(r'^static [^\n;]*\b' + name + r'\([^;{]*\) \{\n.*?\n\}\n', execc, re.S | re.M)
    if not body or not re.search(line, re.sub(r'//[^\n]*', '', body[0])): bad.append(f'{name} (exec.c): {why}')

if bad: sys.exit('\n'.join(bad))

with tempfile.TemporaryDirectory() as directory:
    d = Path(directory)
    (d / 'record_part.h').write_text(cut(record, '// ================================================================== barriers',
                                         '// ================================================================== commands'), encoding='utf-8')
    (d / 'fresh_part.h').write_text(cut(execc, 'static bool ia_new_caps;', '// Fill every known slot from the heap now'), encoding='utf-8')
    (d / 'cases_part.h').write_text(cut(execc, '        case CMD_UPDATE_UNIFORM_BUFFER:', '        case CMD_FENCE_SYNC:')
                                    + cut(execc, '        case CMD_COPY_BUFFER_TO_BUFFER:', '        default: break;'), encoding='utf-8')
    exe = str(d / ('barriers.exe' if os.name == 'nt' else 'barriers'))
    subprocess.run([os.environ.get('CC', 'cc'), '-std=gnu11', '-O1', '-pthread', '-Iruntime', f'-I{d}', 'tools/test_lean_barriers.c', '-o', exe], cwd=root, check=True)
    env = {k: v for k, v in os.environ.items() if k != 'LARECOMP_LEAN_BARRIERS'}
    for driver, said, want in (('nvidia', None, 'on'), ('other', None, 'off'), ('nvidia', '0', 'off'), ('other', '1', 'on')):
        subprocess.run([exe, driver, want], check=True, env=env if said is None else dict(env, LARECOMP_LEAN_BARRIERS=said))
