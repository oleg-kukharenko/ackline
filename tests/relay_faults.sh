#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Phone-to-server relay under faults: one 100,000-record download from the
# peripheral to the Android app while the app relays the journal to
# ackline-server, with server-side faults injected on the way:
#
#   1. the server process stopped for 60 s;
#   2. the server answering 503 for 120 s (test endpoint);
#   3. the app force-stopped while records wait for the server, then relaunched.
#
# Pass: the server's journal equals the peripheral's journal byte for byte.
#
#   SERVER_SSH=user@vps RELAY_URL=https://host ADMIN_TOKEN=... tests/relay_faults.sh
#
# Needs: tests/phone_bench.sh running (fresh journal), the app built with
# RELAY_URL/RELAY_TOKEN, adb to the phone, ssh with sudo to the server host
# (systemctl stop/start ackline-server, read /var/lib/ackline-server).
set -euo pipefail
REPO=$(cd "$(dirname "$0")/.." && pwd)
: "${SERVER_SSH:?set SERVER_SSH=user@host of the server}"
: "${RELAY_URL:?set RELAY_URL=https://host}"
: "${ADMIN_TOKEN:?set ADMIN_TOKEN (ACKLINE_ADMIN_TOKEN of the server)}"
WORK=${WORK:-/tmp/ackline-phone}
PKG=io.github.olegkukharenko.ackline
export PATH="${ANDROID_HOME:-$HOME/android-sdk}/platform-tools:$PATH"
log() { printf '%s %s\n' "$(date +%H:%M:%S)" "$*"; }
LOGCAT=$WORK/relay_logcat.txt
confirmed() { local c; c=$(sed -nE 's/.*ackline: relay: confirmed ([0-9]+) of.*/\1/p' "$LOGCAT" | tail -1); echo "${c:-0}"; }
srv() { ssh -o BatchMode=yes "$SERVER_SSH" "$@"; }
total=$(( $(stat -c %s "$WORK/journal.bin") / 24 ))

log "journal: $total records; starting the download (fresh app storage)"
adb shell am force-stop "$PKG"; adb logcat -c
adb logcat -s flutter:I > "$LOGCAT" 2> /dev/null &   # logcat keeps only minutes: stream it
LCPID=$!
trap 'kill $LCPID 2> /dev/null || true' EXIT
adb shell am start -n "$PKG/.MainActivity" --ez reset true --ez autostart true > /dev/null
until (( $(confirmed) >= 10000 )); do sleep 2; done

log "fault 1: server stopped for 60 s (relay confirmed $(confirmed))"
srv 'sudo systemctl stop ackline-server'; sleep 60; srv 'sudo systemctl start ackline-server'
log "server back"
sleep 20

log "fault 2: server answers 503 for 120 s (relay confirmed $(confirmed))"
curl -fsS -X POST -H "Authorization: Bearer $ADMIN_TOKEN" "$RELAY_URL/v1/admin/fault?seconds=120" > /dev/null
sleep 60
held=$(confirmed)
log "fault 3: app force-stopped while the server answers 503 (relay confirmed $held)"
adb shell am force-stop "$PKG"; sleep 5
log "app relaunched without reset"
adb shell am start -n "$PKG/.MainActivity" --ez autostart true > /dev/null
sleep 70  # the 503 period ends during this wait

# Each phone session adds a time anchor to the peripheral's journal: compare
# against its size now, not at the start.
log "waiting for the relay to confirm the whole journal"
deadline=$((SECONDS + 900))
until total=$(( $(stat -c %s "$WORK/journal.bin") / 24 )); [[ "$(confirmed)" == "$total" ]]; do
    (( SECONDS < deadline )) || { log "TIMEOUT: relay confirmed $(confirmed) of $total"; exit 1; }
    sleep 3
done
log "relay confirmed $total"

dev=$(srv 'sudo ls -t /var/lib/ackline-server | head -1')
remote=$(srv "sudo sha256sum /var/lib/ackline-server/$dev/journal.bin" | cut -d' ' -f1)
local_sha=$(sha256sum "$WORK/journal.bin" | cut -d' ' -f1)
retries=$(grep -c "ackline: relay: .*retry in" "$LOGCAT" || true)
log "server device $dev: $remote"
log "peripheral journal:    $local_sha"
log "relay retries logged: $retries"
if [[ "$remote" == "$local_sha" ]]; then log "PASS: server journal byte-identical"; else log "FAIL: journals differ"; exit 1; fi
