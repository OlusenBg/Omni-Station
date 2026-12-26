#!/bin/sh
# 1.1.0 staging-split host test (agent BH): the real texture_cache/util.cpp + textures/decoders.cpp
# with a fake guest memory. Byte-identical upload/download through pieces of at most N bytes.
set -e
cd "$(dirname "$0")"
E=../../eden
OUT=${TMPDIR:-/tmp}/staging-split-test
mkdir -p "$OUT"
BOOST=$(ls -d $E/.cache/cpm/boost/*/libs/*/include | sed 's/^/-I/' | tr '\n' ' ')
INC="-I$E/src -I$E/.cache/cpm/fmt/12.1.0/include -I$E/externals -I$E/externals/stb -I$E/externals/bc_decoder $BOOST"
CXX=${CXX:-clang++}
FLAGS="-DFMT_HEADER_ONLY -fno-pie -std=c++20 -O2 -g -fsanitize=address,undefined -fno-sanitize=vptr -w"
for f in src/video_core/texture_cache/util.cpp src/video_core/textures/decoders.cpp src/video_core/textures/astc.cpp src/video_core/textures/bcn.cpp src/video_core/texture_cache/decode_bc.cpp src/video_core/surface.cpp src/common/settings.cpp src/common/settings_common.cpp src/video_core/textures/workers.cpp externals/stb/stb_dxt.cpp externals/bc_decoder/bc_decoder.cpp; do
    $CXX $FLAGS $INC -c $E/$f -o "$OUT/$(basename $f).o"
done
$CXX $FLAGS $INC -c split_test.cpp -o "$OUT/split_test.o"
$CXX $FLAGS $INC -c stubs.cpp -o "$OUT/stubs.o"
$CXX $FLAGS "$OUT"/*.o -o "$OUT/split_test" -no-pie -Wl,--unresolved-symbols=ignore-all -lpthread
"$OUT/split_test" "$@"
