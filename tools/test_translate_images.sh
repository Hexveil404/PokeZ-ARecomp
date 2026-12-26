#!/bin/sh
# Image writes by handle in the shader translator (see tools/test_translate_images.c): small fragment programs translated,
# their GLSL run on the CPU against small images.
# usage: tools/test_translate_images.sh   (needs clang / clang++)
set -e
cd "$(dirname "$0")/.."
OUT=build/test_translate_images
mkdir -p "$OUT"
CC=${CC:-clang}
CXX=${CXX:-clang++}
$CC -O1 -Wall tools/test_translate_images.c runtime/nvn/maxwell/translate.c -o "$OUT/gen" -lm
"$OUT/gen" "$OUT/cases.cpp"
$CXX -std=c++17 -O1 -w "$OUT/cases.cpp" -o "$OUT/cases"
"$OUT/cases"
