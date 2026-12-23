#!/usr/bin/env bash
# Runs a remote-testing script on the PS4 (Settings > Tools > Remote testing must be on) through
# GoldHEN's FTP server, waits for it to finish and downloads its screenshots and the log.
#   tools/remote/ps4remote.sh <ps4-ip> <script-file> <out-dir> [timeout seconds, default 1800]
# The command language is in docs/DEVELOPMENT.md ("Remote testing"). Exit status: 0 the script
# finished without errors, 1 it finished with errors / was cancelled / timed out, 2 bad usage.
set -uo pipefail

if [ $# -lt 3 ]; then
    sed -n '2,6p' "$0" | sed 's/^# \{0,1\}//'
    exit 2
fi
IP=$1 SCRIPT=$2 OUT=$3 TIMEOUT=${4:-1800}
DIR=/data/switch-emu/remote
BASE="ftp://$IP:2121$DIR"
CURL=(curl -sS --connect-timeout 5 --max-time 60)

[ -f "$SCRIPT" ] || { echo "no such script: $SCRIPT" >&2; exit 2; }
ID=$(tr -d '\r' < "$SCRIPT" | awk '$1 == "id" { print $2; exit }')
[ -n "$ID" ] || { echo "$SCRIPT has no 'id <name>' line" >&2; exit 2; }
SHOTS=$(tr -d '\r' < "$SCRIPT" | awk 'tolower($1) == "screenshot" { print $2 }')
mkdir -p "$OUT"

# Old pictures under the same names would pass for new ones: delete them first (missing is fine).
for name in $SHOTS; do
    "${CURL[@]}" -o /dev/null -Q "DELE $DIR/shots/$name.png" "$BASE/" 2>/dev/null || true
done

# Upload under another name, then rename: the app never sees half a file. (It also waits for the
# file to stop changing, so a plain upload is the fallback.)
echo "uploading $SCRIPT (id $ID) to $IP"
if ! "${CURL[@]}" --ftp-create-dirs -T "$SCRIPT" "$BASE/cmd.tmp" -Q "-RNFR $DIR/cmd.tmp" -Q "-RNTO $DIR/cmd.txt"; then
    echo "rename failed - uploading cmd.txt directly"
    "${CURL[@]}" --ftp-create-dirs -T "$SCRIPT" "$BASE/cmd.txt" || { echo "upload failed (is the FTP server on?)" >&2; exit 1; }
fi

# Poll status.txt until this id is done (the app restarts in between for launch/quit/restart: the
# FTP server keeps answering, status.txt may just stand still for a while).
start=$(date +%s)
last=""
state=""
while :; do
    status=$("${CURL[@]}" "$BASE/status.txt" 2>/dev/null | tr -d '\r')
    if [ -n "$status" ]; then
        sid=$(awk '$1 == "id" { print $2 }' <<<"$status")
        state=$(awk '$1 == "state" { print $2 }' <<<"$status")
        line=$(awk '$1 == "line" { $1 = ""; print substr($0, 2) }' <<<"$status")
        cmd=$(awk '$1 == "command" { $1 = ""; print substr($0, 2) }' <<<"$status")
        now="$sid $state $line $cmd"
        if [ "$sid" = "$ID" ] && [ "$now" != "$last" ]; then
            printf '%s  %-9s line %-10s %s\n' "$(date +%T)" "$state" "$line" "$cmd"
            last=$now
        fi
        if [ "$sid" = "$ID" ] && { [ "$state" = done ] || [ "$state" = error ] || [ "$state" = cancelled ]; }; then
            break
        fi
    fi
    if [ $(( $(date +%s) - start )) -ge "$TIMEOUT" ]; then
        echo "timed out after $TIMEOUT s (last status below)" >&2
        state=timeout
        break
    fi
    sleep 2
done

"${CURL[@]}" -o "$OUT/status.txt" "$BASE/status.txt" || true
"${CURL[@]}" -o "$OUT/log.txt" "$BASE/log.txt" || true
for name in $SHOTS; do
    if "${CURL[@]}" -o "$OUT/$name.png" "$BASE/shots/$name.png" 2>/dev/null; then
        echo "screenshot: $OUT/$name.png"
    else
        rm -f "$OUT/$name.png"
        echo "screenshot $name: not on the PS4 (see status/log)"
    fi
done
echo "--- status.txt"
cat "$OUT/status.txt" 2>/dev/null
[ "$state" = done ] && grep -q '^errors 0$' "$OUT/status.txt" 2>/dev/null
