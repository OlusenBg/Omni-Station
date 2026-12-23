#!/usr/bin/env bash
# Builds and runs the launcher menu test on this computer (see test.cpp).
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
# 0.9.0 (agent Y): the launcher's text engine needs HarfBuzz (built once).
HB="$HERE/../../eden/externals/harfbuzz/src"
[ -f /tmp/eden-menu-test-harfbuzz.o ] || clang++ -std=c++17 -O1 -DHB_LEAN -DHB_NO_MT -w -c "$HB/harfbuzz.cc" -o /tmp/eden-menu-test-harfbuzz.o
clang++ -std=c++20 -O0 -g -w -DOUT_DIR="\"$HERE/../../out\"" -I"$HERE/../../eden/externals/stb" -I"$HB" "$HERE/test.cpp" \
    /tmp/eden-menu-test-harfbuzz.o -o /tmp/eden-menu-test && /tmp/eden-menu-test
