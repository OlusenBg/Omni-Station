#!/usr/bin/env bash
# Packages the built eden-cli as a PS4 fake-PKG (inside the container):
#   docker/run.sh scripts/package-eden.sh 00.66     a test build, shown as v00.66
#   docker/run.sh scripts/package-eden.sh 0.1.0     a release, shown as v0.1.0
# 0.8.0 (agent F) - the edition, second argument (default tester), and a tester ID for one tester:
#   docker/run.sh scripts/package-eden.sh 0.8.0 tester TOREX   out/OMNI-STATION-v0.8.0-tester-TOREX.pkg
#   docker/run.sh scripts/package-eden.sh 1.0.0 public         out/OMNI-STATION-v1.0.0.pkg
#   docker/run.sh scripts/package-eden.sh 1.2.0 public         out/OMNI-STATION-v1.2.0-CORE7.pkg (the next release)
# The edition is only a file in the package (edition.txt, read by edition.cpp at start), so one build
# gives every tester's .pkg; out/eboot.bin is the same program for all. Without the second argument:
# tester edition, no ID, and the package keeps its old name (<content id>.pkg).
# The PKG itself needs an XX.YY version: a release M.m.p becomes (M+1).(m)(p) - 0.1.0 is 01.10 -
# so releases sort above every 00.xx test build and later releases above earlier ones.
# Output: /work/out/<content id>.pkg (the out/ folder in the project, so it's reachable outside the container),
# and /work/out/eboot.bin, the same program for tools/remote/ps4deploy.sh (EBOOT_ONLY=1: only that).
#
# Identity follows DolphinPS4's Vulkan build: plain homebrew PAID 0x3800000000000035 and plain
# SFO values ("Vulkan (RADV on GNM) runs under the plain homebrew identity (4.5 GiB of direct
# memory)", vendor/DolphinPS4/scripts/package-dolphin.sh).
set -euo pipefail
DPS4=/work/vendor/DolphinPS4
BUILD=/build/build/eden
# ELF=/build/oelf/eden-cli-vXX.YY.elf repackages an earlier build (every packaged version is kept
# there); PKG_OUT=/work/out/<folder> puts the package somewhere other than out/.
ELF="${ELF:-$BUILD/bin/eden-cli}"
VERSION="${1:-00.01}" # what Settings > About shows (without the v)
if [[ "$VERSION" =~ ^([0-9]+)\.([0-9])\.([0-9])$ ]]; then
    APP_VER="$(printf '%02d.%d%d' $((BASH_REMATCH[1] + 1)) "${BASH_REMATCH[2]}" "${BASH_REMATCH[3]}")"
elif [[ "$VERSION" =~ ^[0-9]{2}\.[0-9]{2}$ ]]; then
    APP_VER="$VERSION"
else
    echo "version must be XX.YY (test build) or M.m.p with single-digit m and p (release): $VERSION" >&2
    exit 1
fi
EDITION="${2:-tester}"
TESTER_ID="${3:-}"
case "$EDITION" in
tester) ;;
public) [ -z "$TESTER_ID" ] || { echo "the public edition has no tester ID" >&2; exit 1; } ;;
*) echo "edition must be tester or public: $EDITION" >&2; exit 1 ;;
esac
if [[ -n "$TESTER_ID" && ! "$TESTER_ID" =~ ^[A-Za-z0-9._-]{1,24}$ ]]; then
    echo "tester ID: 1-24 letters, digits, '.', '_' or '-': $TESTER_ID" >&2
    exit 1
fi
if [ "$EDITION" = tester ] && [[ "$VERSION" =~ ^0*[1-9][0-9]*\.[0-9]\.[0-9]$ ]]; then
    # (the app treats 1.0.0 and later as public whatever edition.txt says, edition.cpp)
    echo "the tester edition is for versions below 1.0.0 (use: $VERSION public)" >&2
    exit 1
fi
# 0.6.0: renamed to Omni-Station. New title ID (was SWEM00001, content ID
# IV0000-SWEM00001_00-SWITCHEMU0000000): installs as a new app next to the old one. The data folder
# stays /data/switch-emu/ (keys, games, saves, flags), so both apps share it.
TITLE_ID=OMNI00001
APP_TITLE="Omni-Station"   # param.sfo TITLE (the name on the PS4 home screen)
CONTENT_LABEL=OMNISTATION  # make-pkg.sh pads it to 16: content ID IV0000-OMNI00001_00-OMNISTATION00000
STAGE=/build/build/eden-stage
WORK=/build/build/eden-fself
PAID=0x3800000000000035
AUTH_INFO=000000000000000000000000001C004000FF000000000080000000000000000000000000000000000000008000400040000000000000008000000000000000080040FFFF000000F000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000

[ -f "$ELF" ] || { echo "missing $ELF: build first (scripts/build-eden.sh)" >&2; exit 1; }
rm -rf "$STAGE" "$WORK"
mkdir -p "$STAGE/sce_sys" "$WORK" /work/out

OO_PS4_TOOLCHAIN="$OPENORBIS" "$OPENORBIS/bin/create-fself-git" -in="$ELF" -out="$WORK/eden-cli.oelf" \
    --eboot "$WORK/eboot.bin" --paid "$PAID" --authinfo "$AUTH_INFO" > "$WORK/create-fself.log"
# PacBrew's create-fself sometimes duplicates the data segment; the console then refuses the app.
cmake -DOELF="$WORK/eden-cli.oelf" -P "$DPS4/toolchain/check-oelf.cmake"
cp "$WORK/eboot.bin" "$STAGE/eboot.bin"
echo "$VERSION" > "$STAGE/version.txt" # shown in Settings > About (read from /app0)
# 0.8.0 (agent F): the edition (and tester ID), read from /app0 by edition.cpp.
{ echo "$EDITION"; [ -z "$TESTER_ID" ] || echo "id $TESTER_ID"; } > "$STAGE/edition.txt"
echo "edition: $EDITION${TESTER_ID:+, tester ID $TESTER_ID}"
# 0.9.0 (agent Y): the launcher's languages and fonts, read from /app0/lang and /app0/fonts by
# ps4_text.cpp (tools/lang: extract-keys.py, check-lang.py, build-fonts.py). The fonts are SIL OFL
# 1.1 (Nunito, Noto Sans): their licences go with them.
python3 /work/tools/lang/check-lang.py > "$WORK/check-lang.log" || { cat "$WORK/check-lang.log" >&2; exit 1; }
mkdir -p "$STAGE/lang" "$STAGE/fonts"
cp /work/assets/lang/*.txt "$STAGE/lang/"
cp /work/assets/fonts/*.ttf /work/assets/fonts/OFL-*.txt /work/assets/fonts/CREDITS.txt "$STAGE/fonts/"
# For a dev build over FTP (no reinstall): the same files in one folder, to upload into
# /data/switch-emu/lang/ - used when the installed package has no lang/en.txt (before 0.9.0), or
# always while /data/switch-emu/lang/override exists.
rm -rf /work/out/lang && mkdir -p /work/out/lang && cp "$STAGE"/lang/*.txt "$STAGE"/fonts/* /work/out/lang/
echo "languages: $(ls "$STAGE/lang" | wc -l) files, fonts $(du -sh "$STAGE/fonts" | cut -f1) (dev upload: out/lang/ -> /data/switch-emu/lang/)"
# The same eboot.bin for tools/remote/ps4deploy.sh (a dev build over FTP, no reinstall).
cp "$WORK/eboot.bin" /work/out/eboot.bin
echo "dev build: /work/out/eboot.bin (out/eboot.bin; tools/remote/ps4deploy.sh <ps4-ip> out/eboot.bin)"
# EBOOT_ONLY=1: just that, no .pkg.
if [ "${EBOOT_ONLY:-0}" = 1 ]; then
    # (1.1.0, agent BD) param.sfo is not in an eboot: the installed package decides whether the app
    # may use core 6 (CORE7 below). The boot trace's "thread: core-pin ... core 6 ..." line says which.
    echo "eboot only: param.sfo unchanged (core 6 only if the installed .pkg was built with CORE7=1)"
    mkdir -p /build/oelf && cp "$WORK/eden-cli.oelf" "/build/oelf/eden-cli-v$VERSION.oelf" && { [ "$ELF" -ef "/build/oelf/eden-cli-v$VERSION.elf" ] || cp "$ELF" "/build/oelf/eden-cli-v$VERSION.elf"; }
    ls -la /work/out/eboot.bin
    exit 0
fi

# Icon: the project's logo (assets/icon.svg: square, the PS4 rounds the corners itself), 512x512 PNG.
rsvg-convert -w 512 -h 512 -o "$STAGE/sce_sys/icon0.png" /work/assets/icon.svg

# PRO=1: an experimental package that declares PS4 Pro support (param.sfo ATTRIBUTE 0x00800000,
# "supports PS4 Pro"), into out/experimental. Without it a PS4 Pro runs the app at the base PS4's
# clocks (CPU 1.6 instead of 2.13 GHz) unless Boost Mode is on in the system settings. Untested:
# DolphinPS4's Vulkan build kept the plain identity (memory budget), and Pro mode changes the GPU.
# (Eden4 reports that Pro mode hung the GPU and crashed the console with the RADV port.)
#
# CORE7=1 (0.5.0, agent V): an experimental package that asks for the 7th CPU core (param.sfo
# ATTRIBUTE bit 0x00010000, as in Eden4's optional "seventh CPU core" build: EDEN_SFO_ATTRIBUTE=
# 0x00010000 -> its make-pkg.sh SFO_ATTRIBUTE). The plain package gets cores 0-5 only (affinity
# 0x3f): the dev2 core7-offload test logged "core 6 refused" for every thread. With this package,
# check the boot trace for "cpu mode" (sceKernelGetCpumode, 2 in the plain package) and
# core7-offload's "cores 0x3f -> 0x40 (result 0)". Core 6 is shared with the system software, so
# watch the PS button / Home menu, notifications and suspend/resume. Output: see 1.1.0 below.
# PRO=1 and CORE7=1 combine (ATTRIBUTE 0x00810000, *-PRO-CORE7.pkg).
#
# 1.1.0 (agent BD): CORE7 is ON by default for the 1.2.0 development packages; CORE7=0 builds the
# plain package (ATTRIBUTE 0, as 1.0.0). A CORE7-only package goes where the plain one would (out/
# or PKG_OUT), named with -CORE7; out/experimental/ is only for PRO=1. The app finds out at start
# whether it got core 6 (common/thread.cpp core-pin probe, boot trace "thread: core-pin ... core 6
# allowed|refused") and places threads the old way if not, so both packages run the same eboot.
# Only a full .pkg install changes param.sfo: an eboot-only dev deploy or an in-app (eboot) update
# keeps whatever the installed package has. Decide before the 1.2.0 release which one ships.
MAKE_PKG="$DPS4/scripts/make-pkg.sh"
PKG_OUT="${PKG_OUT:-/work/out}"
mkdir -p "$PKG_OUT"
FINAL_DIR="$PKG_OUT"
SFO_ATTRIBUTE=0
SUFFIX=""
if [ "${PRO:-0}" = 1 ]; then
    SFO_ATTRIBUTE=$((SFO_ATTRIBUTE | 0x00800000))
    SUFFIX="$SUFFIX-PRO"
    FINAL_DIR=/work/out/experimental
fi
if [ "${CORE7:-1}" = 1 ]; then
    SFO_ATTRIBUTE=$((SFO_ATTRIBUTE | 0x00010000))
    SUFFIX="$SUFFIX-CORE7"
fi
if [ "$SFO_ATTRIBUTE" != 0 ]; then
    ATTR_HEX="$(printf '0x%08X' "$SFO_ATTRIBUTE")"
    sed "s/^\(    set_entry ATTRIBUTE Integer 4\) 0\$/\1 $ATTR_HEX/" "$DPS4/scripts/make-pkg.sh" > "$WORK/make-pkg-attr.sh"
    grep -q "ATTRIBUTE Integer 4 $ATTR_HEX" "$WORK/make-pkg-attr.sh" || { echo "could not set ATTRIBUTE $ATTR_HEX" >&2; exit 1; }
    chmod +x "$WORK/make-pkg-attr.sh"
    export DOLPHIN_PS4_MODULES_DIR="${DOLPHIN_PS4_MODULES_DIR:-$DPS4/modules}"
    MAKE_PKG="$WORK/make-pkg-attr.sh"
    PKG_OUT="$WORK/attr-out"
    mkdir -p "$PKG_OUT" "$FINAL_DIR"
    echo "param.sfo ATTRIBUTE $ATTR_HEX (package$SUFFIX; CORE7=0 PRO=0 for the plain package)"
else
    echo "param.sfo ATTRIBUTE 0 (plain package: cores 0-5 only)"
fi
PKG="$(SFO_STYLE=plain NO_RIGHT_SPRX=1 "$MAKE_PKG" "$STAGE" "$TITLE_ID" "$APP_TITLE" "$APP_VER" "$CONTENT_LABEL" "$PKG_OUT" | tail -1)"
if [ -n "$SUFFIX" ]; then
    mv "$PKG" "$FINAL_DIR/$(basename "$PKG" .pkg)$SUFFIX.pkg"
    PKG="$FINAL_DIR/$(basename "$PKG" .pkg)$SUFFIX.pkg"
fi
# 0.8.0 (agent F): with an edition given, a name per edition / tester (one .pkg per tester side by side).
if [ -n "${2:-}" ]; then
    NAMED="$(dirname "$PKG")/OMNI-STATION-v$VERSION$([ "$EDITION" = public ] || echo "-tester${TESTER_ID:+-$TESTER_ID}")$SUFFIX.pkg"
    mv "$PKG" "$NAMED"
    PKG="$NAMED"
fi
mkdir -p /build/oelf && cp "$WORK/eden-cli.oelf" "/build/oelf/eden-cli-v$VERSION.oelf" && { [ "$ELF" -ef "/build/oelf/eden-cli-v$VERSION.elf" ] || cp "$ELF" "/build/oelf/eden-cli-v$VERSION.elf"; } # symbolizing samples.log
ls -la "$PKG"
