#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Resume stress test: many faults of random kinds at random moments during one
# transfer, with the journal growing all the time. Runs on the peripheral host
# and drives the central (ackline-client) over ssh.
#
#   CENTRAL=user@central tests/resume_stress.sh
#
# Variables (defaults in brackets):
#   CENTRAL     ssh destination of the central (required)
#   REMOTE_DIR  repository on the central [ackline]
#   SEED        random seed; the same seed replays the same fault plan [current time]
#   FAULTS      number of faults [12]
#   PREFILL     records in the journal at the start [30000]
#   RATE        generator rate during the test, records/s [50]
#   GAP_MIN/GAP_MAX  seconds between faults [5 / 40]
#   WORK        local output directory [/tmp/ackline-stress]
#
# Fault kinds:
#   central_off   central adapter powered off for 1-30 s (btmgmt power off/on)
#   periph_kill   kill -9 of the peripheral, restart after 0-5 s
#   periph_term   SIGTERM of the peripheral (clean shutdown), restart after 0-5 s
#   client_kill   kill -9 of the client; restarted at once, resumes from its file
#   short_drop    central adapter off for 1 s
#
# At the end the generator stops, the client drains everything and the test
# passes only if the client's file is byte-identical to the peripheral's journal.

set -euo pipefail
: "${CENTRAL:?set CENTRAL=user@host of the central machine}"
REMOTE_DIR=${REMOTE_DIR:-ackline}
SEED=${SEED:-$(date +%s)}
FAULTS=${FAULTS:-12}
PREFILL=${PREFILL:-30000}
RATE=${RATE:-50}
GAP_MIN=${GAP_MIN:-5}
GAP_MAX=${GAP_MAX:-40}
WORK=${WORK:-/tmp/ackline-stress}
REPO=$(cd "$(dirname "$0")/.." && pwd)
PERIPHERAL="$REPO/build/ackline-peripheral"
REMOTE_RX=/tmp/ackline-stress-rx.bin
REMOTE_LOG=/tmp/ackline-stress-client.log
PERIPHERAL_PID=
RANDOM=$SEED

log() { printf '%s %s\n' "$(date +%H:%M:%S.%3N)" "$*" | tee -a "$WORK/faults.log"; }
remote() { ssh -o BatchMode=yes "$CENTRAL" "$@"; }
# Inclusive random integer into $R. No $(...) here: bash reseeds RANDOM in
# subshells, which would break replaying a run from its SEED.
rand() { R=$(($1 + RANDOM % ($2 - $1 + 1))); }

start_peripheral() {  # $1 = rate
    "$PERIPHERAL" -j "$WORK/journal.bin" -r "$1" >>"$WORK/peripheral.log" 2>&1 &
    PERIPHERAL_PID=$!
}

start_client() {
    remote "cd $REMOTE_DIR || exit 1; nohup ./build/ackline-client -o $REMOTE_RX --give-up 600 >> $REMOTE_LOG 2>&1 < /dev/null &"
}

client_running() { remote "pgrep -x ackline-client >/dev/null"; }

cleanup() {
    [[ -n "$PERIPHERAL_PID" ]] && kill -TERM "$PERIPHERAL_PID" 2>/dev/null || true
    remote "pkill -x ackline-client; sudo -n btmgmt power on >/dev/null 2>&1" >/dev/null 2>&1 || true
}
trap cleanup EXIT

rm -rf "$WORK"
mkdir -p "$WORK"
log "seed $SEED, $FAULTS faults, prefill $PREFILL, generator $RATE records/s"
"$PERIPHERAL" -j "$WORK/journal.bin" --prefill "$PREFILL" -r "$RATE" >/dev/null 2>&1
remote "pkill -x ackline-client; rm -f $REMOTE_RX $REMOTE_RX.* $REMOTE_LOG; sudo -n btmgmt power on >/dev/null" || true
start_peripheral "$RATE"
sleep 2
start_client

kinds=(central_off periph_kill periph_term client_kill short_drop)
for ((i = 1; i <= FAULTS; i++)); do
    rand "$GAP_MIN" "$GAP_MAX"
    sleep "$R"
    kind=${kinds[$((RANDOM % ${#kinds[@]}))]}
    case $kind in
        central_off)
            rand 1 30
            off=$R
            log "fault $i/$FAULTS: central adapter off for $off s"
            remote "sudo -n btmgmt power off" >/dev/null
            sleep "$off"
            remote "sudo -n btmgmt power on" >/dev/null
            ;;
        short_drop)
            log "fault $i/$FAULTS: central adapter off for 1 s"
            remote "sudo -n btmgmt power off" >/dev/null
            sleep 1
            remote "sudo -n btmgmt power on" >/dev/null
            ;;
        periph_kill | periph_term)
            rand 0 5
            pause=$R
            sig=KILL; [[ $kind == periph_term ]] && sig=TERM
            log "fault $i/$FAULTS: SIG$sig peripheral, restart after $pause s"
            echo "=== SIG$sig at $(date +%H:%M:%S.%3N)" >>"$WORK/peripheral.log"
            kill -"$sig" "$PERIPHERAL_PID"
            wait "$PERIPHERAL_PID" 2>/dev/null || true
            sleep "$pause"
            start_peripheral "$RATE"
            ;;
        client_kill)
            log "fault $i/$FAULTS: kill -9 client, restart at once"
            remote "echo '=== kill -9 at '\$(date +%H:%M:%S.%3N) >> $REMOTE_LOG; pkill -9 -x ackline-client" || true
            sleep 0.5
            start_client
            ;;
    esac
    client_running || { log "client is not running after fault $i"; start_client; }
done

# Stop the generator: restart the peripheral without it, then let the client
# catch up and finish.
log "faults done; generator off, draining"
kill -TERM "$PERIPHERAL_PID"; wait "$PERIPHERAL_PID" 2>/dev/null || true
start_peripheral 0
total=$(($(stat -c %s "$WORK/journal.bin") / 24))
log "journal holds $total records"
deadline=$((SECONDS + 900))
until remote "test -f $REMOTE_RX && test \$(stat -c %s $REMOTE_RX) -ge $((total * 24))"; do
    (( SECONDS < deadline )) || { log "client did not catch up within 15 min"; break; }
    sleep 3
done
sleep 2
remote "pkill -INT -x ackline-client" || true
sleep 3

scp -q "$CENTRAL:$REMOTE_RX" "$WORK/received.bin"
scp -q "$CENTRAL:$REMOTE_LOG" "$WORK/client.log"
echo "--- client summaries (one per client process)"
grep -E "^(RESULT|SESSIONS)" "$WORK/client.log" || true
echo "--- client resume events"
grep -cE "resumed at seq" "$WORK/client.log" | sed 's/^/resumes: /'
grep -E "resumed at seq" "$WORK/client.log" | awk '{print $(NF-3)}' | sort -n | tail -1 | sed 's/^/longest outage, s: /'
recv=$(($(stat -c %s "$WORK/received.bin") / 24))
if cmp -s "$WORK/journal.bin" "$WORK/received.bin"; then
    log "PASS: $recv records, received file byte-identical to the journal (seed $SEED)"
else
    log "FAIL: received $recv of $total records or content differs (seed $SEED)"
    cmp "$WORK/journal.bin" "$WORK/received.bin" || true
    exit 1
fi
