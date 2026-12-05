#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Repeated T2 drains for the baseline and the window comparison
# (docs/protocol.md).
#
#   CENTRAL=user@host tests/t2_repeat.sh [WINDOW...]    # default: 512 256
#
# RUNS (default 3) drains of RECORDS (default 100 000) per window, default link
# parameters, ACK every 128 records (client default, capped at W/2). Prints
# one line per drain with throughput and the connection interval the
# controller chose (from btmon on the central), then the median per window.

WORK=${WORK:-/tmp/ackline-t2rep}
source "$(dirname "$0")/lib.sh"
trap cleanup EXIT

windows=("$@")
(( ${#windows[@]} )) || windows=(512 256)
RUNS=${RUNS:-3}
OUT_DIR=$WORK
mkdir -p "$OUT_DIR"
summary=()
for w in "${windows[@]}"; do
    speeds=()
    for ((r = 1; r <= RUNS; r++)); do
        WORK=$OUT_DIR/w${w}_r$r
        prepare_journal
        "$PERIPHERAL" -j "$JOURNAL" -r 0 -w "$w" >>"$WORK/peripheral.log" 2>&1 &
        PERIPHERAL_PID=$!
        sleep 2
        if grep -q "Connected=true" "$WORK/peripheral.log"; then
            log "another central connected before the client started; stop it first"
            exit 1
        fi
        start_client
        wait_client_exit 900
        collect_and_verify >"$WORK/verify.log" 2>&1 && verdict=PASS || verdict=FAIL
        kill -TERM "$PERIPHERAL_PID"; wait "$PERIPHERAL_PID" 2>/dev/null || true
        PERIPHERAL_PID=
        result=$(grep -m1 "^RESULT" "$WORK/client.log")
        secs=$(sed -E 's/.* seconds=([0-9.]+).*/\1/' <<<"$result")
        kbs=$(sed -E 's/.* kB_s=([0-9.]+).*/\1/' <<<"$result")
        # No early-exiting reader in a pipeline here: under pipefail the
        # SIGPIPE it causes would end the script silently via set -e.
        btmon -r "$WORK/central.btsnoop" >"$WORK/central.txt" 2>/dev/null || true
        interval=$(awk '/Connection interval:/ {print $3; exit}' "$WORK/central.txt")
        line="W=$w run $r: $kbs kB/s, $secs s, interval ${interval:-?} ms, $verdict"
        log "$line"
        summary+=("$line")
        speeds+=("$kbs")
        sleep 5
    done
    median=$(printf '%s\n' "${speeds[@]}" | sort -n | awk '{a[NR] = $1} END {print (NR % 2) ? a[(NR + 1) / 2] : (a[NR / 2] + a[NR / 2 + 1]) / 2}')
    summary+=("W=$w median: $median kB/s")
done
echo "--- summary"
printf '%s\n' "${summary[@]}"
