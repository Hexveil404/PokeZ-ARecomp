#!/bin/sh
# Control flow test for runtime/nvn/maxwell/translate.c (see tools/test_translate_flow.c): random programs with branches,
# their translations run on the CPU: as nested blocks and as the state machine.
# usage: tools/test_translate_flow.sh [programs] [seed]   (needs clang / clang++)
set -e
cd "$(dirname "$0")/.."
OUT=build/test_translate_flow
mkdir -p "$OUT"
CC=${CC:-clang}
CXX=${CXX:-clang++}
$CC -O1 -Wall tools/test_translate_flow.c runtime/nvn/maxwell/translate.c -o "$OUT/gen" -lm
for flat in 1 0; do
  echo "LARECOMP_SHADER_FLAT=$flat"
  LARECOMP_SHADER_FLAT=$flat "$OUT/gen" "$OUT/flow$flat.cpp" "${1:-400}" "${2:-1}"
  $CXX -std=c++20 -O1 -w "$OUT/flow$flat.cpp" -o "$OUT/flow$flat"
  "$OUT/flow$flat"
done
