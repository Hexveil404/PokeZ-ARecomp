#!/bin/sh
# Test of the shader translator's track_zero (runtime/nvn/maxwell/translate.c, see tools/test_translate_zero.c): the game's
# chains of instructions for 0 / d, with and without changed steps.
# usage: tools/test_translate_zero.sh [programs] [seed]   (needs clang)
set -e
cd "$(dirname "$0")/.."
OUT=build/test_translate_zero
mkdir -p "$OUT"
CC=${CC:-clang}
$CC -O2 -Wall tools/test_translate_zero.c runtime/nvn/maxwell/translate.c -o "$OUT/test" -lm
"$OUT/test" "$@"
