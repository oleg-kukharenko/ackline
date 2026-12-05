#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Memory of bluetoothd on the peripheral host while the send window outruns the
# radio link (main TR, section 3: AcquireNotify gives no back-pressure, so a
# window larger than the link can carry piles up in bluetoothd's ATT queue).
#
#   CENTRAL=user@host tests/bluetoothd_mem.sh [WINDOW...]   # default: 512 65535
#
# For each window: fresh journal of RECORDS (default 100 000), peripheral with
# -w WINDOW, ackline-client --drain on the central (ACK every 128 records), and
# bluetoothd's VmRSS / RssAnon sampled every 0.5 s into $WORK/mem_W<window>.csv.
# Prints baseline, peak and after-drain values; each drain is checked
# byte-for-byte as in T3/T4.

WORK=${WORK:-/tmp/ackline-mem}
source "$(dirname "$0")/lib.sh"
trap cleanup EXIT

windows=("$@")
(( ${#windows[@]} )) || windows=(512 65535)
OUT_DIR=$WORK
mkdir -p "$OUT_DIR"

bt_pid=$(pidof bluetoothd)
mem() {  # prints "VmRSS RssAnon" of bluetoothd in kB
    awk '/^VmRSS:/ {r = $2} /^RssAnon:/ {a = $2} END {print r, a}' "/proc/$bt_pid/status"
}

summary=()
for w in "${windows[@]}"; do
    WORK=$OUT_DIR/w$w
    prepare_journal
    read -r base_rss base_anon <<<"$(mem)"
    "$PERIPHERAL" -j "$JOURNAL" -r 0 -w "$w" >>"$WORK/peripheral.log" 2>&1 &
    PERIPHERAL_PID=$!
    sleep 2
    # A stray central (e.g. the phone app left running) would drain the journal
    # and make the run meaningless.
    if grep -q "Connected=true" "$WORK/peripheral.log"; then
        log "another central connected before the client started; stop it first"
        exit 1
    fi
    csv=$OUT_DIR/mem_W$w.csv
    echo "t_s,vmrss_kb,rssanon_kb,acked" >"$csv"
    start_client
    t0=$(date +%s.%N)
    while remote "pgrep -x ackline-client >/dev/null"; do
        read -r rss anon <<<"$(mem)"
        printf '%.1f,%s,%s,%s\n' "$(echo "$(date +%s.%N) - $t0" | bc)" "$rss" "$anon" "$(acked)" >>"$csv"
        sleep 0.5
    done
    collect_and_verify >"$WORK/verify.log" 2>&1 && verdict=PASS || verdict=FAIL
    kill -TERM "$PERIPHERAL_PID"; wait "$PERIPHERAL_PID" 2>/dev/null || true
    PERIPHERAL_PID=
    sleep 5
    read -r after_rss after_anon <<<"$(mem)"
    peak=$(awk -F, 'NR > 1 && $2 > m {m = $2} END {print m}' "$csv")
    peak_anon=$(awk -F, 'NR > 1 && $3 > m {m = $3} END {print m}' "$csv")
    line="W=$w: VmRSS baseline $base_rss kB, peak $peak kB, 5 s after drain $after_rss kB; RssAnon $base_anon / $peak_anon / $after_anon kB; $(grep -oE 'RESULT.*' "$WORK/client.log" | head -1 | cut -c1-120); $verdict"
    log "$line"
    summary+=("$line")
done
echo "--- summary"
printf '%s\n' "${summary[@]}"
