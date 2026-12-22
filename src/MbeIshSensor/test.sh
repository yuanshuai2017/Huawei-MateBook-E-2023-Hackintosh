#!/bin/bash
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
OUT="/tmp/mbeish-test"
mkdir -p "$OUT"
xcrun clang++ -std=c++17 -O1 -g -Wall -Wextra -Werror \
  -fsanitize=address,undefined \
  "$HERE/tests/test_ish_proto.cpp" -o "$OUT/test_ish_proto"
"$OUT/test_ish_proto"
