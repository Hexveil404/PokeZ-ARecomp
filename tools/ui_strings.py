#!/usr/bin/env python3
"""Our own screens' text for translations (the start screen and the F1 menu).

Every line is written inline in English and Portuguese, TR("English", "Português") (runtime/ui/launcher.mm) or
UI_TR(...) (runtime/settings.h); English text that reaches the screen some other way (a table, a function that picks
by language) is marked N_("English") (runtime/ui_lang.h, a no-op). Simplified Chinese looks the English up in
runtime/ui/lang_zh.inc ({"English", "中文"} lines), so a line missing there shows in English.

  python3 tools/ui_strings.py                 coverage: how many lines lang_zh.inc has, and the missing ones
  python3 tools/ui_strings.py --missing-json  the missing English lines as a JSON list (to translate)
  python3 tools/ui_strings.py --add F.json    add {"English": "中文"} pairs from F.json to lang_zh.inc
  python3 tools/ui_strings.py --list          every English line, one JSON string per line
"""
import json
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TABLE = os.path.join(ROOT, "runtime", "ui", "lang_zh.inc")
SOURCES = ("runtime",)
EXTS = (".c", ".cpp", ".mm", ".h")
MARKERS = re.compile(r"(?<![A-Za-z0-9_])(UI_TR|TR|N_)\(")


def _strip_comments(src):
    """Comments out (strings kept), same length so offsets stay."""
    out, i, n = [], 0, len(src)
    while i < n:
        c = src[i]
        if c == '"' or c == "'":
            j = i + 1
            while j < n and src[j] != c:
                j += 2 if src[j] == "\\" else 1
            out.append(src[i:j + 1])
            i = j + 1
        elif src.startswith("//", i):
            j = src.find("\n", i)
            j = n if j < 0 else j
            out.append(" " * (j - i))
            i = j
        elif src.startswith("/*", i):
            j = src.find("*/", i + 2)
            j = n if j < 0 else j + 2
            out.append(re.sub(r"[^\n]", " ", src[i:j]))
            i = j
        else:
            out.append(c)
            i += 1
    return "".join(out)


def decode(lit):
    """A C string literal's body (no quotes) -> its bytes."""
    out, i = bytearray(), 0
    b = lit.encode("utf-8")
    while i < len(b):
        c = b[i]
        if c != 0x5C:
            out.append(c)
            i += 1
            continue
        e = chr(b[i + 1])
        i += 2
        if e == "x":
            j = i
            while j < len(b) and chr(b[j]) in "0123456789abcdefABCDEF":
                j += 1
            out.append(int(b[i:j], 16) & 0xFF)
            i = j
        elif e in "01234567":
            j = i - 1
            while j < len(b) and j < i + 2 and chr(b[j]) in "01234567":
                j += 1
            out.append(int(b[i - 1:j], 8) & 0xFF)
            i = j
        else:
            out.append({"n": 10, "t": 9, "r": 13, "0": 0, "\\": 92, '"': 34, "'": 39, "a": 7, "?": 63}[e])
    return bytes(out)


STRING_MACROS = {}  # #define NAME "text" (HDP_DIR...): taken as their text between literals


def _first_arg(src, i):
    """At the char after '(': the first argument as a joined string if it is only string literals (and string
    macros), else None."""
    parts, n = [], len(src)
    while i < n:
        while i < n and src[i] in " \t\r\n":
            i += 1
        m = re.match(r"[A-Za-z_]\w*", src[i:i + 64])
        if m and m.group(0) in STRING_MACROS and parts:
            parts.append(STRING_MACROS[m.group(0)])
            i += m.end()
            continue
        if i < n and src[i] == '"':
            j = i + 1
            while src[j] != '"':
                j += 2 if src[j] == "\\" else 1
            parts.append(decode(src[i + 1:j]))
            i = j + 1
            continue
        break
    if parts and i < n and src[i] in ",)":
        return b"".join(parts).decode("utf-8")
    return None


def extract():
    """{English: [file:line, ...]}, and the calls whose English isn't a literal."""
    found, dynamic = {}, []
    files = []
    for top in SOURCES:
        for d, _, fs in os.walk(os.path.join(ROOT, top)):
            files += [os.path.join(d, f) for f in sorted(fs) if f.endswith(EXTS)]
    for p in files:
        for m in re.finditer(r'^\s*#\s*define\s+([A-Za-z_]\w*)\s+"((?:[^"\\]|\\.)*)"\s*$', open(p, encoding="utf-8", errors="replace").read(), re.M):
            STRING_MACROS[m.group(1)] = decode(m.group(2))
    for top in SOURCES:
        for d, _, files in os.walk(os.path.join(ROOT, top)):
            for f in sorted(files):
                if not f.endswith(EXTS):
                    continue
                p = os.path.join(d, f)
                src = _strip_comments(open(p, encoding="utf-8", errors="replace").read())
                rel = os.path.relpath(p, ROOT).replace(os.sep, "/")
                for m in MARKERS.finditer(src):
                    line = src.count("\n", 0, m.start()) + 1
                    head = src[max(0, m.start() - 8):m.start()]
                    if re.search(r"#\s*define\s*$", head) or re.search(r"define\s+$", src[max(0, m.start() - 20):m.start()]):
                        continue  # (the macros themselves)
                    s = _first_arg(src, m.end())
                    if s is None:
                        dynamic.append("%s:%d" % (rel, line))
                    elif s:
                        found.setdefault(s, []).append("%s:%d" % (rel, line))
    return found, dynamic


ENTRY = re.compile(r'^\s*\{\s*"((?:[^"\\]|\\.)*)"\s*,\s*"((?:[^"\\]|\\.)*)"\s*\}\s*,?\s*$')


def load_table():
    """lang_zh.inc -> [(English, Chinese, line)]."""
    rows = []
    if not os.path.exists(TABLE):
        return rows
    for n, l in enumerate(open(TABLE, encoding="utf-8"), 1):
        m = ENTRY.match(l)
        if m:
            rows.append((decode(m.group(1)).decode("utf-8"), decode(m.group(2)).decode("utf-8"), n))
    return rows


def c_literal(s):
    """A string as one C literal (UTF-8 kept as is: gcc / clang take the source's bytes)."""
    return '"' + s.replace("\\", "\\\\").replace('"', '\\"').replace("\n", "\\n").replace("\t", "\\t") + '"'


# (no space flag, t or %a: "100% is", "100% together", "100% at" are text)
FMT = re.compile(r"%[-+#0]*(?:\*|\d+)?(?:\.(?:\*|\d+))?(?:hh|h|ll|l|z|j|L)?[diouxXeEfFgGcspn%]")


def problems(en, zh):
    """Why a Chinese line can't stand in for its English one ([] when it can)."""
    out = []
    if FMT.findall(en) != FMT.findall(zh):
        out.append("format specifiers differ: %s vs %s" % (FMT.findall(en), FMT.findall(zh)))
    if en.count("\n") != zh.count("\n"):
        out.append("line breaks differ")
    if "##" in en and en[en.index("##"):] != (zh[zh.index("##"):] if "##" in zh else ""):
        out.append("ImGui id (##...) differs")
    if not zh.strip() and en.strip():
        out.append("empty")
    return out


def add(path):
    pairs = json.load(open(path, encoding="utf-8"))
    have = {e for e, _, _ in load_table()}
    new = [(e, z) for e, z in pairs.items() if e not in have and z]
    with open(TABLE, "a", encoding="utf-8", newline="\n") as f:
        for e, z in new:
            f.write("{%s, %s},\n" % (c_literal(e), c_literal(z)))
    print("added %d lines to %s" % (len(new), os.path.relpath(TABLE, ROOT)))


def main():
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(encoding="utf-8")
    if len(sys.argv) > 2 and sys.argv[1] == "--add":
        return add(sys.argv[2])
    found, dynamic = extract()
    table = {e: z for e, z, _ in load_table()}
    missing = [s for s in found if s not in table]
    if "--list" in sys.argv:
        for s in found:
            print(json.dumps(s, ensure_ascii=False))
        return
    if "--missing-json" in sys.argv:
        print(json.dumps(missing, ensure_ascii=False, indent=1))
        return
    print("%d English lines, %d in lang_zh.inc (%.1f%%), %d missing; %d calls with non-literal English"
          % (len(found), len(found) - len(missing), 100.0 * (len(found) - len(missing)) / max(1, len(found)),
             len(missing), len(dynamic)))
    for s in missing:
        print("  missing: %s  (%s)" % (json.dumps(s, ensure_ascii=False), found[s][0]))


if __name__ == "__main__":
    main()
