#!/usr/bin/env bash
# Puts a new build on the PS4 as its dev build (/data/switch-emu/dev/eboot.bin) through GoldHEN's
# FTP server and waits until the app runs it - no .pkg reinstall, the app never leaves.
#   tools/remote/ps4deploy.sh [--update] <ps4-ip> <eboot.bin> [version] [timeout seconds, default 180]
# <eboot.bin>: the fake-signed SELF from scripts/package-eden.sh (out/eboot.bin; in the build volume
# /build/build/eden-fself/eboot.bin) - not the plain ELF. version: any word, shown in Settings and
# status.txt (default dev-<date>-<time>). With Remote testing on and the launcher showing, the app
# restarts into the new build by itself; --update also sends an "update" script (needed while a game
# runs). Exit status: 0 the app reports the new build, 1 it didn't (timeout, set aside), 2 bad usage.
# See docs/DEVELOPMENT.md ("Dev builds").
set -uo pipefail

SEND_UPDATE=0
if [ "${1:-}" = --update ]; then
    SEND_UPDATE=1
    shift
fi
if [ $# -lt 2 ]; then
    sed -n '2,10p' "$0" | sed 's/^# \{0,1\}//'
    exit 2
fi
IP=$1 EBOOT=$2 VERSION=${3:-dev-$(date +%m%d-%H%M%S)} TIMEOUT=${4:-180}
DIR=/data/switch-emu/dev
BASE="ftp://$IP:2121$DIR"
RBASE="ftp://$IP:2121/data/switch-emu/remote"
CURL=(curl -sS --connect-timeout 5 --max-time 60)

[ -f "$EBOOT" ] || { echo "no such file: $EBOOT" >&2; exit 2; }
[[ "$VERSION" =~ ^[A-Za-z0-9._+-]{1,40}$ ]] || { echo "version: letters, digits, . _ + - (up to 40): $VERSION" >&2; exit 2; }
MAGIC=$(head -c 4 "$EBOOT" | od -An -tx1 | tr -d ' \n')
case "$MAGIC" in
    4f153d1d) ;;
    7f454c46) echo "$EBOOT is a plain ELF: upload the fake-signed eboot.bin (scripts/package-eden.sh makes it)" >&2; exit 2 ;;
    *) echo "$EBOOT is not a SELF (magic $MAGIC)" >&2; exit 2 ;;
esac
SIZE=$(stat -c %s "$EBOOT")
BUILT=$(date -r "$EBOOT" '+%Y-%m-%d %H:%M')

build_line() {
    "${CURL[@]}" "$RBASE/status.txt" 2>/dev/null | tr -d '\r' | awk '$1 == "build" { $1 = ""; print substr($0, 2) }'
}
echo "running now: $(build_line || true)"

# 1. The file under another name (the app never looks at eboot.tmp).
echo "uploading $EBOOT ($SIZE bytes) as $VERSION"
"${CURL[@]}" --max-time 900 --ftp-create-dirs -T "$EBOOT" "$BASE/eboot.tmp" \
    || { echo "upload failed (is GoldHEN's FTP server on?)" >&2; exit 1; }
remote_size=$("${CURL[@]}" -I "$BASE/eboot.tmp" 2>/dev/null | tr -d '\r' | awk 'tolower($1) == "content-length:" { print $2 }')
if [ -n "$remote_size" ] && [ "$remote_size" != "$SIZE" ]; then
    echo "uploaded size $remote_size != $SIZE: not switching" >&2
    exit 1
fi
# 2. info.txt (the app also checks the size in it), then eboot.tmp renamed over eboot.bin.
printf 'version %s\nbuilt %s\nsize %s\n' "$VERSION" "$BUILT" "$SIZE" > "${TMPDIR:-/tmp}/ps4deploy-info.$$"
if ! "${CURL[@]}" -T "${TMPDIR:-/tmp}/ps4deploy-info.$$" "$BASE/info.txt" \
        -Q "-RNFR $DIR/eboot.tmp" -Q "-RNTO $DIR/eboot.bin"; then
    echo "rename over eboot.bin failed - deleting the old one and renaming again"
    "${CURL[@]}" -o /dev/null -Q "DELE $DIR/eboot.bin" "$BASE/" 2>/dev/null || true
    "${CURL[@]}" -o /dev/null -Q "RNFR $DIR/eboot.tmp" -Q "RNTO $DIR/eboot.bin" "$BASE/" \
        || { echo "rename failed: $DIR/eboot.tmp is on the PS4, eboot.bin is not" >&2; rm -f "${TMPDIR:-/tmp}/ps4deploy-info.$$"; exit 1; }
fi
rm -f "${TMPDIR:-/tmp}/ps4deploy-info.$$"
echo "deployed to $DIR/eboot.bin"

# 3. Optionally the "update" command (a game running: the app goes to the launcher, into the build).
if [ "$SEND_UPDATE" = 1 ]; then
    script="${TMPDIR:-/tmp}/ps4deploy-cmd.$$"
    printf 'id update-%s\nupdate\n' "$VERSION" > "$script"
    "${CURL[@]}" --ftp-create-dirs -T "$script" "$RBASE/cmd.tmp" -Q "-RNFR /data/switch-emu/remote/cmd.tmp" \
        -Q "-RNTO /data/switch-emu/remote/cmd.txt" || echo "could not send the update script" >&2
    rm -f "$script"
    echo "sent: update"
fi

# 4. Until status.txt's build line names this version (written by the new process's remote runner).
echo "waiting for the app to report 'build dev $VERSION' (Remote testing must be on)"
start=$(date +%s)
while :; do
    line=$(build_line || true)
    if [ "$line" = "dev $VERSION" ] || [[ "$line" == "dev $VERSION ("* ]]; then
        echo "running: $line ($(( $(date +%s) - start )) s)"
        exit 0
    fi
    if [ $(( $(date +%s) - start )) -ge "$TIMEOUT" ]; then
        echo "timed out after $TIMEOUT s; the app reports: ${line:-nothing}" >&2
        bad=$("${CURL[@]}" "$BASE/bad.txt" 2>/dev/null | tr -d '\r')
        [ -n "$bad" ] && echo "dev/bad.txt: $bad (the build was set aside as eboot.bad)" >&2
        echo "a game running? use --update; see logs/boot-trace.log and boot-trace.prev.log ('dev:' lines)" >&2
        exit 1
    fi
    sleep 2
done
