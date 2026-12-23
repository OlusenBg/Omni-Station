#!/usr/bin/env bash
# Renders the PS4 launcher (externals/ps4sup/status_screen.cpp) on this computer into PNGs, to check
# its layout without the console: tools/ui-preview/run.sh [out dir]
# UI=new renders the New interface (0.8.2, Settings > Launcher > Interface), otherwise Old.
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
OUT="${1:-$HERE/out}"
mkdir -p "$OUT"
# 0.9.0 (agent Y): the launcher's text engine needs HarfBuzz (built once per output folder).
HB="$HERE/../../eden/externals/harfbuzz/src"
[ -f "$OUT/harfbuzz.o" ] || clang++ -std=c++17 -O1 ${ARCH:-} -DHB_LEAN -DHB_NO_MT -w -c "$HB/harfbuzz.cc" -o "$OUT/harfbuzz.o"
clang++ -std=c++20 ${OPT:--O1} ${ARCH:-} ${DEFS:-} -w -I"$HERE/../../eden/externals/ps4sup" -I"$HERE/../../eden/externals/stb" -I"$HB" \
    -DPS4_TEXT_HOST_DIRS="\"$HERE/../../assets\"" "$HERE/render.cpp" "$OUT/harfbuzz.o" -o "$OUT/render"
cd "$OUT" && ./render "$OUT"
# PPM -> PNG with macOS's sips, or ImageMagick elsewhere.
for f in *.ppm; do
    if command -v sips >/dev/null; then sips -s format png "$f" --out "${f%.ppm}.png" >/dev/null; else magick "$f" "${f%.ppm}.png"; fi
    rm "$f"
done
ls "$OUT"/*.png
