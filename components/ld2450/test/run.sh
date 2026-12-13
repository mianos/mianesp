#!/usr/bin/env bash
# Host-side tests for the frame decoder: no hardware, no ESP-IDF.
set -e
HERE="$(cd "$(dirname "$0")" && pwd)"
COMP="$(cd "$HERE/.." && pwd)"
OUT="$(mktemp -d)"
g++ -std=c++17 -Wall -Wextra -I"$COMP/include" \
    "$HERE/test_decoder.cpp" "$COMP/src/Ld2450Decoder.cpp" -o "$OUT/test_decoder"
"$OUT/test_decoder"
