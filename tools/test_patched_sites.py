#!/usr/bin/env python3
"""runtime/hle/patched_sites.h lists every instruction that za_patches.py replaces, per game version. No game files.

A function a code mod changed inside is interpreted from the guest's memory, where za_patches.py's replacements aren't:
the runtime must know which functions hold one and leave them alone.
"""
from pathlib import Path
import re
import sys

root = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(root / 'tools'))
from za_patches import za_patches  # noqa: E402

MAIN = 0x7000000000
BUILDS = {'100': '7222e13ecf6adb32', '200': '8a1c86c437394b69', '202': 'b1f12fd919eae86a'}

text = (root / 'runtime/hle/patched_sites.h').read_text(encoding='utf-8')
bad = []
for version, build in BUILDS.items():
    m = re.search(r'patched_%s\[\] = \{(.*?)\};' % version, text, re.S)
    listed = [int(x, 16) for x in re.findall(r'0x[0-9a-f]+', m[1])] if m else []
    made = {a - MAIN for a in za_patches(build)}
    if listed != sorted(set(listed)):
        bad.append(f'{version}: not sorted, or one twice')
    for a in sorted(made - set(listed)):
        bad.append(f'{version}: {a:#x} is replaced by za_patches.py, missing in patched_sites.h')
    for a in sorted(set(listed) - made):
        bad.append(f'{version}: {a:#x} is in patched_sites.h, not replaced any more')
if bad:
    sys.exit('\n'.join(bad))
print('patched sites: ' + ', '.join(f'{v} {len(za_patches(b))}' for v, b in BUILDS.items()) + ' - ok')
