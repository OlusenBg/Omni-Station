#!/bin/sh
# Host tests of Smooth frames:
#  1. the pacing logic (clang and g++, -Wall -Wextra, sanitizers) - agent BF, cadence rule agent BG
#  2. (1.1.0 agent BG) the optical-flow shaders compile for Vulkan 1.1 / SPIR-V 1.3 (glslangValidator
#     + spirv-val), and flow_test.py: numpy reference on synthetic frames, shader constants, C++ port.
# ./run.sh            everything
# ./run.sh pacer ...  only the pacer (extra arguments go to it: <gen ms> <phase known 0/1>)
set -e
cd "$(dirname "$0")"
INC=../../eden/src
OUT=${TMPDIR:-/tmp}/frame-gen-test
mkdir -p "$OUT"
ONLY=""
if [ "$1" = "pacer" ]; then ONLY=pacer; shift; fi
for CXX in clang++ g++; do
    $CXX -std=c++20 -O1 -g -Wall -Wextra -Wshadow -Werror -fsanitize=address,undefined -I"$INC" pacer_test.cpp -o "$OUT/pacer_test_$CXX"
    echo "== $CXX"
    if [ $# -gt 0 ]; then "$OUT/pacer_test_$CXX" "$@"; else
        "$OUT/pacer_test_$CXX" 1.5 1 && "$OUT/pacer_test_$CXX" 3.0 1 && "$OUT/pacer_test_$CXX" 1.5 0; fi
done
[ "$ONLY" = pacer ] && exit 0
echo "== shaders"
SH=../../eden/src/video_core/host_shaders
for f in "$SH"/vulkan_ps4_fg_*.comp "$SH"/vulkan_ps4_fg_*.frag; do
    glslangValidator -V --quiet -DUseUniformBlock=1 --target-env spirv1.3 -o "$OUT/$(basename "$f").spv" "$f"
    spirv-val --target-env vulkan1.1 "$OUT/$(basename "$f").spv"
    echo "  ok $(basename "$f")"
done
echo "== flow"
python3 -I flow_test.py
