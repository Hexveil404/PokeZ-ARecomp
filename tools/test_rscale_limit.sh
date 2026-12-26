#!/bin/sh
# Test of how far a lookup in a partly drawn image goes (tools/test_rscale_limit.c). No game, no GPU.
# usage: tools/test_rscale_limit.sh   (needs clang)
set -e
cd "$(dirname "$0")/.."
OUT=build/test_rscale_limit
mkdir -p "$OUT"
CC=${CC:-clang}
$CC -std=gnu11 -O1 -Wall tools/test_rscale_limit.c runtime/nvn/maxwell/translate.c -o "$OUT/test" -lm
"$OUT/test"
