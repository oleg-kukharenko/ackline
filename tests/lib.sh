# SPDX-License-Identifier: Apache-2.0
# Shared helpers for the T3/T4 scenario scripts. Sourced, not executed.
#
# Runs on the peripheral host; drives the central over ssh.
#   CENTRAL     ssh destination of the central machine (required)
#   REMOTE_DIR  repository path on the central (default: ackline, relative to home)
#   WORK        local work directory (default: /tmp/ackline-<scenario>)
#   RECORDS     journal size (default 100000)
#   TRIGGER_PCT trigger the fault when this share of the journal is acked (default 50)

set -euo pipefail

: "${CENTRAL:?set CENTRAL=user@host of the central machine}"
REMOTE_DIR=${REMOTE_DIR:-ackline}
RECORDS=${RECORDS:-100000}
TRIGGER_PCT=${TRIGGER_PCT:-50}
REPO=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
PERIPHERAL="$REPO/build/ackline-peripheral"
REMOTE_RX=/tmp/ackline-rx.bin
REMOTE_LOG=/tmp/ackline-client.log
REMOTE_SNOOP=/tmp/ackline-central.btsnoop
PERIPHERAL_PID=

log() { printf '%s %s\n' "$(date +%H:%M:%S.%3N)" "$*"; }

remote() { ssh -o BatchMode=yes "$CENTRAL" "$@"; }

cleanup() {
    if [[ -n "$PERIPHERAL_PID" ]] && kill -0 "$PERIPHERAL_PID" 2>/dev/null; then
        kill -TERM "$PERIPHERAL_PID" 2>/dev/null || true
        wait "$PERIPHERAL_PID" 2>/dev/null || true
    fi
    remote "pkill -x ackline-client; sudo -n pkill -x btmon" >/dev/null 2>&1 || true
}

# prepare_journal: fresh work dir with a prefilled journal.
prepare_journal() {
    rm -rf "$WORK"
    mkdir -p "$WORK"
    JOURNAL="$WORK/journal.bin"
    "$PERIPHERAL" -j "$JOURNAL" --prefill "$RECORDS" -r 50 >/dev/null 2>&1
    log "journal: $RECORDS records in $JOURNAL"
}

# start_peripheral LOGFILE: serve the journal without generating more.
start_peripheral() {
    "$PERIPHERAL" -j "$JOURNAL" -r 0 >>"$1" 2>&1 &
    PERIPHERAL_PID=$!
    sleep 2
    kill -0 "$PERIPHERAL_PID" || { log "peripheral failed to start"; exit 1; }
}

# start_client: btmon and ackline-client --drain on the central, in the background.
start_client() {
    remote "pkill -x ackline-client; sudo -n pkill -x btmon; sudo -n rm -f $REMOTE_RX $REMOTE_RX.* $REMOTE_LOG $REMOTE_SNOOP" || true
    remote "sudo -n sh -c 'nohup btmon -w $REMOTE_SNOOP >/dev/null 2>&1 &'"
    # The whole background job must have its stdio redirected, otherwise the
    # forked shell keeps the ssh channel open until the client exits.
    remote "cd $REMOTE_DIR || exit 1; nohup ./build/ackline-client --drain -o $REMOTE_RX > $REMOTE_LOG 2>&1 < /dev/null &"
    log "client started on $CENTRAL"
}

# acked: last acknowledged record as persisted by the peripheral (<= 1 s old).
acked() { cat "$JOURNAL.ack" 2>/dev/null || echo 0; }

# wait_acked N TIMEOUT_S
wait_acked() {
    local target=$1 deadline=$((SECONDS + $2))
    while (( $(acked) < target )); do
        (( SECONDS < deadline )) || { log "timeout waiting for ack $target (at $(acked))"; return 1; }
        sleep 0.5
    done
}

# wait_client_exit TIMEOUT_S
wait_client_exit() {
    local deadline=$((SECONDS + $1))
    while remote "pgrep -x ackline-client >/dev/null"; do
        (( SECONDS < deadline )) || { log "client still running after $1 s"; return 1; }
        sleep 2
    done
}

# collect_and_verify: fetch results; PASS if the received file is byte-identical
# to the peripheral journal (every record once, in order, with valid CRC).
collect_and_verify() {
    remote "sudo -n pkill -x btmon; sudo -n chmod a+r $REMOTE_SNOOP" || true
    scp -q "$CENTRAL:$REMOTE_RX" "$WORK/received.bin"
    scp -q "$CENTRAL:$REMOTE_LOG" "$WORK/client.log"
    scp -q "$CENTRAL:$REMOTE_SNOOP" "$WORK/central.btsnoop" || true
    echo "--- client log (without progress lines)"
    grep -v "progress:" "$WORK/client.log"
    echo "---"
    if cmp -s "$JOURNAL" "$WORK/received.bin"; then
        local bytes
        bytes=$(stat -c %s "$WORK/received.bin")
        log "PASS: received file is byte-identical to the peripheral journal ($bytes bytes, $((bytes / 24)) records: $RECORDS prefilled + device events)"
        return 0
    fi
    log "FAIL: received file differs from the journal"
    cmp "$JOURNAL" "$WORK/received.bin" || true
    return 1
}
