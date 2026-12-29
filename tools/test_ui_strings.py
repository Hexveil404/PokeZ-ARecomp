#!/usr/bin/env python3
"""Simplified Chinese table (runtime/ui/lang_zh.inc, #419) against the program's English lines (tools/ui_strings.py).

Fails when a Chinese line can't stand in for its English one: other format specifiers (%d %s...; a wrong one is a
crash in snprintf), other line breaks, another ImGui ##id, empty. A line the table lacks only shows in English, so
missing lines are reported (coverage) but fail only with --strict: new TR lines can land before their translation.
Old entries whose English is gone are reported too.
"""
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import ui_strings  # noqa: E402

if hasattr(sys.stdout, "reconfigure"):
    sys.stdout.reconfigure(encoding="utf-8")
found, _ = ui_strings.extract()
rows = ui_strings.load_table()
assert rows, "runtime/ui/lang_zh.inc has no lines"
bad, seen = [], {}
for en, zh, line in rows:
    if en in seen:
        bad.append("lang_zh.inc:%d: %r is also on line %d" % (line, en, seen[en]))
    seen[en] = line
    for p in ui_strings.problems(en, zh):
        bad.append("lang_zh.inc:%d: %s: %r" % (line, p, en[:80]))
missing = [s for s in found if s not in seen]
stale = [en for en, _, _ in rows if en not in found]
print("Chinese: %d of %d lines (%.1f%%), %d missing, %d no longer used"
      % (len(found) - len(missing), len(found), 100.0 * (len(found) - len(missing)) / max(1, len(found)),
         len(missing), len(stale)))
for s in missing:
    print("  missing (shows in English): %r  %s" % (s[:80], found[s][0]))
for s in stale:
    print("  no longer used: %r" % s[:80])
for b in bad:
    print("FAIL " + b)
if bad or ("--strict" in sys.argv and missing):
    sys.exit(1)
print("ok")
