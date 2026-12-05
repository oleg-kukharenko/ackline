#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Peripheral-side bench for the phone client scenarios (P1-P5).
#
#   tests/phone_bench.sh [RECORDS] [WINDOW]
#
# Prefills a journal (default 100 000 records), serves it with ackline-peripheral
# (send window WINDOW, default 512; generator off), records btmon on this host
# and runs the report server, which checks every report's SHA-256 against the
# journal. Stop with Ctrl-C; outputs stay in $WORK (default /tmp/ackline-phone).
#
# Kill the peripheral mid-transfer for P4 with:  kill -9 $(cat $WORK/peripheral.pid)
# and restart it with:                           tests/phone_bench.sh --restart

set -euo pipefail
REPO=$(cd "$(dirname "$0")/.." && pwd)
WORK=${WORK:-/tmp/ackline-phone}
PORT=${PORT:-8765}
PERIPHERAL="$REPO/build/ackline-peripheral"
CLIENT_DIR="$REPO/app"
export PATH="${FLUTTER_ROOT:-$HOME/flutter}/bin:$PATH"

if [[ "${1:-}" == "--restart" ]]; then
    window=$(cat "$WORK/window")
    "$PERIPHERAL" -j "$WORK/journal.bin" -r 0 -w "$window" >>"$WORK/peripheral.log" 2>&1 &
    echo $! > "$WORK/peripheral.pid"
    echo "peripheral restarted (pid $!)"
    exit 0
fi

RECORDS=${1:-100000}
WINDOW=${2:-512}
rm -rf "$WORK"
mkdir -p "$WORK"
echo "$WINDOW" > "$WORK/window"
"$PERIPHERAL" -j "$WORK/journal.bin" --prefill "$RECORDS" >/dev/null 2>&1

pids=()
cleanup() {
    [[ -f "$WORK/peripheral.pid" ]] && kill -TERM "$(cat "$WORK/peripheral.pid")" 2>/dev/null || true
    for p in "${pids[@]}"; do kill -TERM "$p" 2>/dev/null || true; done
    sudo -n pkill -x btmon 2>/dev/null || true
    wait 2>/dev/null || true
    echo "outputs in $WORK"
}
trap cleanup EXIT INT TERM

if sudo -n true 2>/dev/null; then
    sudo -n sh -c "btmon -w '$WORK/peripheral.btsnoop' >/dev/null 2>&1 &"
    echo "btmon -> $WORK/peripheral.btsnoop"
fi

"$PERIPHERAL" -j "$WORK/journal.bin" -r 0 -w "$WINDOW" >"$WORK/peripheral.log" 2>&1 &
echo $! > "$WORK/peripheral.pid"

(cd "$CLIENT_DIR" && exec dart run tool/report_server.dart --port "$PORT" \
    --out "$REPO/measurements/phone_reports.csv" --journal "$WORK/journal.bin") \
    > >(tee -a "$WORK/reports.log") 2>&1 &
pids+=($!)

echo "journal: $RECORDS records, W=$WINDOW; report server on port $PORT. Ctrl-C to stop."
wait "${pids[@]}"
