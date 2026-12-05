#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Block A of the SK-TDA4VM bench (docs/test-bench.md): J1939 requests and multi-packet answers, A2-A8.
#
#   tests/ti_block_a.sh [TEST...]        # default: a2 a3 a4 a5 a6 a7 a8
#
# The SK-TDA4VM requests from ecu-sim (Raspberry Pi, ackline-sim, address
# 0x00) through j1939-req on $IF. The port is switched to normal mode only for
# the duration of each test and back to listen-only afterwards. Witness:
# `candump -L hat0` on the Pi (same bus). "Frames sent by the board" is
# checked twice: frames with source 0xF9 in the witness log and the port's TX
# counter. Files per test in $OUT/<test>/ with SHA256SUMS.
set -euo pipefail
REPO=$(cd "$(dirname "$0")/.." && pwd)
: "${BOARD:?set BOARD=user@host of the SK-TDA4VM board}"
: "${SIM_HOST:?set SIM_HOST=user@host of the Raspberry Pi bus simulator}"
BOARD_SSH_OPTS=${BOARD_SSH_OPTS:-}
IF=${IF:-mcu_mcan0}
BITRATE=${BITRATE:-250000}
OUT=${OUT:-$REPO/build/ti-stand/$(date +%F)}
T() { ssh -o BatchMode=yes $BOARD_SSH_OPTS "$BOARD" "$@"; }
P() { ssh -o BatchMode=yes "$SIM_HOST" "$@"; }
log() { printf '%s %s\n' "$(date +%H:%M:%S.%3N)" "$*"; }
REQ=/opt/ackline/bin/j1939-req

port() {  # normal | listen
    local lo=off
    [[ $1 == listen ]] && lo=on
    T "ip link set $IF down; ip link set $IF type can bitrate $BITRATE listen-only $lo restart-ms 100; ip link set $IF up"
}
ecu() { P "echo '$*' > ackline-sim/ecu-sim.ctl"; log "ecu-sim: $*"; }
tx_count() { T "cat /sys/class/net/$IF/statistics/tx_packets"; }

DIR= WPID= TX0= ECU0=
begin() {  # test name
    DIR=$OUT/$1
    rm -rf "$DIR"
    mkdir -p "$DIR"
    ECU0=$(P 'wc -l < ackline-sim/ecu-sim.log')
    WPID=$(P "nohup timeout 900 candump -L hat0 > ackline-sim/witness.log 2>&1 < /dev/null & echo \$!")
    port normal
    TX0=$(tx_count)
    log "== $1"
}
end() {
    local tx1
    tx1=$(tx_count)
    port listen
    sleep 0.5
    P "kill $WPID 2>/dev/null; sleep 0.3; cat ackline-sim/witness.log" > "$DIR/witness.log"
    P "tail -n +$((ECU0 + 1)) ackline-sim/ecu-sim.log" > "$DIR/ecu-sim.log"
    TXD=$((tx1 - TX0))
    F9=$(awk '{ split($3, a, "#"); if (toupper(substr(a[1], 7, 2)) == "F9") n++ } END { print n + 0 }' "$DIR/witness.log")
    echo "tx_counter_delta=$TXD witness_frames_from_F9=$F9" > "$DIR/tx.txt"
    (cd "$DIR" && sha256sum -- * > SHA256SUMS)
}
# req ARGS -- feeds stdin (commands with sleeps) to j1939-req, output appended to req.out
req() { T "$REQ --if $IF $*" >> "$DIR/req.out" 2>> "$DIR/req.err"; }
verdict() { if eval "$2"; then R=PASS; else R=FAIL; fi; log "$1 RESULT $3 $R"; echo "$1 $3 $R" >> "$OUT/summary.txt"; }

# Statistics of the ms= field over lines matching REGEX: "median/max"
ms_stats() {
    grep -E "$1" "$DIR/req.out" | sed -nE 's/.* ms=([0-9.]+).*/\1/p' | sort -n |
        awk '{ v[NR] = $1 } END { if (NR == 0) { print "none"; exit } printf "%s/%s", v[int((NR + 1) / 2)], v[NR] }'
}
count() { grep -cE "$1" "$DIR/req.out" || true; }

a2() {
    begin a2
    for _ in $(seq 20); do echo "req 65253 0"; sleep 2.1; done | req --tx --min-interval 1.5
    end
    local ok
    ok=$(count 'result=ok frames=1 .* hours=12345.65')
    verdict A2 "[[ $ok == 20 && $TXD == 20 && $F9 == 20 ]]" \
        "ok=$ok/20 ms_median/max=$(ms_stats 'result=ok') tx=$TXD witness_F9=$F9"
}

a3() {
    begin a3
    for _ in $(seq 20); do echo "req 65260 255"; sleep 2.1; done | req --tx --min-interval 1.5
    end
    local ok
    ok=$(count 'result=ok frames=1 .* vin=TESTVIN0123456789$')
    verdict A3 "[[ $ok == 20 && $TXD == 20 && $F9 == 20 ]]" \
        "ok=$ok/20 ms_median/max=$(ms_stats 'result=ok') tx=$TXD witness_F9=$F9"
}

a4() {
    begin a4
    for _ in $(seq 20); do echo "req 65260 0"; sleep 2.1; done | req --tx --min-interval 1.5
    end
    local ok cts eoma
    ok=$(count 'result=ok frames=3 .* vin=TESTVIN0123456789$')
    cts=$(grep -c '1CEC00F9#110301FFFFECFE00' "$DIR/witness.log" || true)
    eoma=$(grep -c '1CEC00F9#13120003FFECFE00' "$DIR/witness.log" || true)
    # one session's frames from the witness, for the record
    awk '/18EA00F9#ECFE00/ { p = 1 } p { print } /1CEC00F9#13/ && p { exit }' "$DIR/witness.log" > "$DIR/one_session.txt"
    verdict A4 "[[ $ok == 20 && $TXD == 60 && $F9 == 60 && $cts == 20 && $eoma == 20 ]]" \
        "ok=$ok/20 ms_median/max=$(ms_stats 'result=ok') tx=$TXD witness_F9=$F9 cts_bytes_ok=$cts eoma_bytes_ok=$eoma"
}

a5() {
    begin a5
    echo "req 65259 0" | req --tx --allow 65259
    ecu mute
    echo "req 65253 0" | req --tx
    ecu unmute
    echo "req 65253 0" | req --tx
    end
    local nack_ms nr_ms after
    nack_ms=$(sed -nE 's/.*pgn=65259 .*result=nack .* ms=([0-9.]+).*/\1/p' "$DIR/req.out")
    nr_ms=$(sed -nE 's/.*result=no-response .* ms=([0-9.]+).*/\1/p' "$DIR/req.out")
    after=$(count 'pgn=65253 .*result=ok .*hours=12345.65')
    verdict A5 "[[ -n '$nack_ms' && -n '$nr_ms' ]] && awk 'BEGIN { exit !($nack_ms <= 1250 && $nr_ms >= 1150 && $nr_ms <= 1350) }' && [[ $after == 1 ]]" \
        "nack_ms=${nack_ms:-none} no_response_ms=${nr_ms:-none} ok_after_unmute=$after"
}

a6() {
    begin a6
    for _ in $(seq 5); do ecu vin break 1; echo "req 65260 0" | req --tx --min-interval 0; done
    echo "req 65260 0" | req --tx
    for _ in $(seq 5); do ecu vin break 2; echo "req 65260 255" | req --tx --min-interval 0; done
    echo "req 65260 255" | req --tx
    ecu vin slow 900
    for _ in $(seq 5); do echo "req 65260 0" | req --tx --min-interval 0; sleep 4; done  # ecu-sim finishes its slow session
    ecu vin slow 150
    for _ in $(seq 5); do echo "req 65260 0" | req --tx --min-interval 0; done
    ecu vin slow 100
    for _ in $(seq 5); do ecu vin abort; echo "req 65260 0" | req --tx --min-interval 0; done
    echo "req 65260 0" | req --tx
    end
    local -a r
    mapfile -t r < <(sed -nE 's/.*result=([a-z-]+).*/\1/p' "$DIR/req.out")
    # expected order: 5 broken, ok, 5 broken, ok, 5 broken (slow 900), 5 ok (slow 150), 5 aborted, ok
    local want="broken broken broken broken broken ok broken broken broken broken broken ok broken broken broken broken broken ok ok ok ok ok aborted aborted aborted aborted aborted ok"
    local got="${r[*]}" leaked
    leaked=$(grep -E 'result=(broken|aborted)' "$DIR/req.out" | grep -c 'vin=' || true)
    verdict A6 "[[ '$got' == '$want' && $leaked == 0 ]]" \
        "results_match=$([[ "$got" == "$want" ]] && echo yes || echo no) partial_vin_given=$leaked tx=$TXD witness_F9=$F9"
    [[ "$got" == "$want" ]] || echo "got: $got" >> "$DIR/req.err"
}

a7() {
    ecu dm1 long
    ecu dm1 on
    begin a7
    for _ in $(seq 20); do echo "req 65260 0"; sleep 0.95; done | req --tx --min-interval 0.5
    end
    local ok bad overlap
    ok=$(count 'result=ok frames=3 .* vin=TESTVIN0123456789$')
    bad=$(grep 'result=ok' "$DIR/req.out" | grep -vc 'vin=TESTVIN0123456789$' || true)
    # sessions that overlapped a DM1 BAM (DM1 announcement between our RTS and EndOfMsgAck)
    overlap=$(awk '/1CECF900#10/ { inrts = 1 } inrts && /1CECFF00#20..00..FFCAFE00/ { n++; inrts = 0 } /1CEC00F9#13/ { inrts = 0 } END { print n + 0 }' "$DIR/witness.log")
    verdict A7 "[[ $ok == 20 && $bad == 0 ]]" "ok=$ok/20 wrong_vin=$bad sessions_overlapping_dm1=$overlap tx=$TXD"
}

a8() {
    begin a8
    echo "req 65253 0" | req                       # no --tx
    echo "req 61444 0" | req --tx                  # not whitelisted
    { echo "req 65253 0"; sleep 2; echo "req 65253 0"; } | req --tx --min-interval 60   # second: too soon
    { echo "req 65260 0"; echo "req 65253 0"; sleep 2; } | req --tx --min-interval 0    # second: busy
    end
    local dis wl soon busy
    dis=$(count 'result=refused-tx-disabled frames=0')
    wl=$(count 'pgn=61444 .*result=refused-not-whitelisted frames=0')
    soon=$(count 'result=refused-too-soon frames=0')
    busy=$(count 'result=refused-busy frames=0')
    # allowed requests in this test: 1 (65253) + 3 (VIN RTS/CTS) = 4 frames; refusals add none
    verdict A8 "[[ $dis == 1 && $wl == 1 && $soon == 1 && $busy == 1 && $TXD == 4 && $F9 == 4 ]]" \
        "tx_disabled=$dis not_whitelisted=$wl too_soon=$soon busy=$busy tx=$TXD witness_F9=$F9 (4 expected: the two allowed requests)"
}

mkdir -p "$OUT"
P 'pgrep -x ecu-sim >/dev/null' || { log "ecu-sim is not running on the Pi"; exit 1; }
trap 'port listen || true' EXIT
for t in "${@:-a2 a3 a4 a5 a6 a7 a8}"; do
    for x in $t; do "$x"; done
done
log "summary: $OUT/summary.txt"
