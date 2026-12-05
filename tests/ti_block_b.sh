#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Block B of the SK-TDA4VM bench (docs/test-bench.md) on the three-node bus (Pi hat0 = bus-gen, Pi modb =
# ecu-sim and ACK node, SK-TDA4VM J1 = device under test).
#
#   tests/ti_block_b.sh main     # B1 + B3 + B5 in one 32-minute run
#   tests/ti_block_b.sh b2       # bitrate detection, 250 / 500 kbit/s / silent bus
#
# main: can-host (listen-only, auto bitrate, default filter) feeds the agent
# for 30 min. Minutes 0-10: a witness (`candump -L modb` on the Pi) records
# the bus for B3. Minute 20: ten broken DM1 sessions (B5). Minute 30: ecu-sim
# and its controller are switched off for 60 s (B1): with the board
# listen-only nobody acknowledges, so the generator must go error-passive.
# Journal times are whole milliseconds, so a 500 ms / 1 s throttling period may
# read as 499 / 999 ms.
# Files in $OUT/<test>/ with SHA256SUMS; one RESULT line per test.
set -euo pipefail
REPO=$(cd "$(dirname "$0")/.." && pwd)
: "${BOARD:?set BOARD=user@host of the SK-TDA4VM board}"
: "${SIM_HOST:?set SIM_HOST=user@host of the Raspberry Pi bus simulator}"
BOARD_SSH_OPTS=${BOARD_SSH_OPTS:-}
IF=${IF:-mcu_mcan0}
OUT=${OUT:-$REPO/build/ti-stand/$(date +%F)}
MINUTES=${MINUTES:-30}
W=${W:-600}   # witness seconds (B3)
T() { ssh -o BatchMode=yes $BOARD_SSH_OPTS "$BOARD" "$@"; }
P() { ssh -o BatchMode=yes "$SIM_HOST" "$@"; }
log() { printf '%s %s\n' "$(date +%H:%M:%S.%3N)" "$*"; }
ecu() { P "echo '$*' > ackline-sim/ecu-sim.ctl"; }
gen() { P "echo '$*' > ackline-sim/bus-gen.ctl"; }
verdict() { if eval "$2"; then R=PASS; else R=FAIL; fi; log "$1 RESULT $3 $R"; echo "$1 $3 $R" >> "$OUT/summary.txt"; }
tx_count() { T "cat /sys/class/net/$IF/statistics/tx_packets"; }
gen_state() { P 'echo "$(ip -d link show hat0 | grep -oE "state [A-Z-]+" | tail -1) $(ip -d link show hat0 | grep -oE "berr-counter tx [0-9]+ rx [0-9]+")"'; }
pi_rate() {  # bitrate for both Pi controllers
    P "for i in hat0 modb; do sudo -n ip link set \$i down; sudo -n ip link set \$i type can bitrate $1 restart-ms 100; for n in 1 2 3 4 5; do sudo -n ip link set \$i up && break; sleep 1; done; done; true"
}

stack_start() {  # can-host options
    T "pkill -x can-host; pkill -x ackline-peripheral; rm -rf /tmp/ackline-ti; mkdir -p /tmp/ackline-ti /run/ackline; cd /tmp/ackline-ti;
       (nohup /opt/ackline/bin/can-host --if $IF $* > host.log 2>&1 < /dev/null &); sleep 0.5;
       (nohup /opt/ackline/bin/ackline-peripheral -j /tmp/ackline-ti/j.bin --source unix:/run/ackline/can.sock > periph.log 2>&1 < /dev/null &)"
}
stack_stop() { T "pkill -x ackline-peripheral; sleep 1; pkill -x can-host; sleep 0.5; true"; }

# Journal file -> "ts_ms type id dlc data" lines (24-byte records).
journal_dump() {
    od -An -v -tx1 -w24 "$1" | awk '
        function hex(s,    i, v, c) { v = 0; s = toupper(s); for (i = 1; i <= length(s); i++) { c = index("0123456789ABCDEF", substr(s, i, 1)) - 1; v = v * 16 + c } return v }
        NF == 24 {
            ts = hex($10 $9 $8 $7 $6 $5); dlc = int(ts / 17592186044416); ts -= dlc * 17592186044416
            id = hex($14 $13 $12 $11); type = int(id / 536870912); id -= type * 536870912
            printf "%d %d %08X %d %s\n", ts, type, id, dlc, toupper($15 $16 $17 $18 $19 $20 $21 $22)
        }'
}

main() {
    local D3=$OUT/b3 D5=$OUT/b5 D1=$OUT/b1
    rm -rf "$D1" "$D3" "$D5"; mkdir -p "$D1" "$D3" "$D5"
    P 'pgrep -x ecu-sim >/dev/null && pgrep -x bus-gen >/dev/null' || { log "ecu-sim or bus-gen is not running on the Pi"; exit 1; }
    ecu "dm1 long"; ecu "dm1 on"; ecu "std on"; gen "bus restore"; gen "engine on"
    local tx0; tx0=$(tx_count)
    log "== main run, $MINUTES min: start"
    local wpid; wpid=$(P "nohup timeout $((W + 60)) candump -L modb > ackline-sim/witness.log 2>&1 < /dev/null & echo \$!")
    sleep 1
    stack_start --bitrate auto
    sleep "$W"
    P "kill $wpid 2>/dev/null; true"
    log "witness stopped ($W s)"
    sleep $(( (MINUTES - 20) * 60 > 0 ? (MINUTES - 20) * 60 : 1 ))
    log "B5: ten broken DM1 sessions"
    for _ in $(seq 10); do ecu "dm1 break"; sleep 3; done
    sleep $(( MINUTES >= 30 ? (MINUTES - 21) * 60 : 30 ))
    # ---- B1: the acknowledging node goes away for 60 s ----
    local s_before s_during s_after tx_mid
    s_before=$(gen_state)
    log "B1: ecu-sim and modb off for 60 s (generator before: $s_before)"
    P 'pkill -x ecu-sim; sudo -n ip link set modb down'
    sleep 30
    s_during=$(gen_state)
    sleep 30
    tx_mid=$(tx_count)
    P 'sudo -n ip link set modb up || { sleep 1; sudo -n ip link set modb up; }; cd ackline-sim; (nohup ./ecu-sim --if modb --ctl $HOME/ackline-sim/ecu-sim.ctl >> ecu-sim.log 2>&1 < /dev/null &)'
    sleep 15
    s_after=$(gen_state)
    local tx1; tx1=$(tx_count)
    stack_stop
    T 'cat /tmp/ackline-ti/j.bin' > "$D1/journal.bin"
    T 'cat /tmp/ackline-ti/host.log' > "$D1/host.log"
    T 'cat /tmp/ackline-ti/periph.log' > "$D1/periph.log"
    P 'cat ackline-sim/witness.log' > "$D3/witness.log"
    journal_dump "$D1/journal.bin" > "$D1/journal.txt"
    {
        echo "generator before: $s_before"
        echo "generator with the ACK node off (30 s in): $s_during"
        echo "generator 15 s after the ACK node is back: $s_after"
        echo "board TX counter: start $tx0, after the ACK-off minute $tx_mid, end $tx1"
    } > "$D1/b1.txt"
    local f9; f9=$(awk '{ split($3, a, "#"); if (toupper(substr(a[1], 7, 2)) == "F9") n++ } END { print n + 0 }' "$D3/witness.log")
    verdict B1 "[[ $tx1 == $tx0 && $f9 == 0 && '$s_during' == *ERROR-PASSIVE* && '$s_after' == *ERROR-ACTIVE* ]]" \
        "board_tx=$((tx1 - tx0)) witness_frames_from_F9=$f9 generator_ack_off=\"$s_during\" generator_after=\"$s_after\""

    # ---- B3: filter, throttling, fidelity against the witness (first 10 min) ----
    cp "$D1/journal.txt" "$D3/journal.txt"
    local wfirst wlast
    wfirst=$(head -1 "$D3/witness.log" | tr -d '()' | awk '{ printf "%d", $1 * 1000 }')
    wlast=$(tail -1 "$D3/witness.log" | tr -d '()' | awk '{ printf "%d", $1 * 1000 }')
    awk -v a="$wfirst" -v b="$wlast" '
        function absv(x) { return x < 0 ? -x : x }
        FNR == NR {  # witness: "(t) if ID#DATA"
            gsub(/[()]/, "", $1); split($3, p, "#"); id = p[1]; k = ++n[id]; wt[id, k] = $1 * 1000; wd[id, k] = p[2]; next
        }
        $2 == 0 && $1 >= a + 3000 && $1 <= b - 3000 { m++; jt[m] = $1; jid[m] = $3; jd[m] = $5; pgn[$3]++ }
        END {
            # clock offset board - Pi from the 1 s VD frames (unambiguous to +-500 ms)
            id = "18FEE000"; q = 1; c = 0
            for (i = 1; i <= m; i++) if (jid[i] == id) {
                while (q < n[id] && absv(wt[id, q + 1] - jt[i]) <= absv(wt[id, q] - jt[i])) q++
                off[++c] = jt[i] - wt[id, q]
            }
            for (i = 1; i <= c; i++) for (j = i + 1; j <= c; j++) if (off[j] < off[i]) { t = off[i]; off[i] = off[j]; off[j] = t }
            o = c ? off[int((c + 1) / 2)] : 0
            for (i = 1; i <= m; i++) {
                id = jid[i]; if (!(id in ptr)) ptr[id] = 1; q = ptr[id]; t = jt[i] - o
                if (!n[id]) { missing++; continue }
                while (q < n[id] && absv(wt[id, q + 1] - t) <= absv(wt[id, q] - t)) q++
                ptr[id] = q
                d = absv(wt[id, q] - t); if (d > maxdev) maxdev = d; if (d > 2) over2++
                if (wd[id, q] != jd[i]) mismatch++
                if (id in last) { g = jt[i] - last[id]; if (!(id in minper) || g < minper[id]) minper[id] = g }
                last[id] = jt[i]
            }
            printf "frames=%d missing_in_witness=%d data_mismatch=%d clock_offset_ms=%.1f max_time_dev_ms=%.1f over_2ms=%d\n", m, missing + 0, mismatch + 0, o, maxdev, over2 + 0
            for (id in pgn) printf "id %s records %d min_interval_ms %d\n", id, pgn[id], minper[id]
        }' "$D3/witness.log" "$D3/journal.txt" > "$D3/compare.txt"
    local head3; head3=$(head -1 "$D3/compare.txt")
    # whitelist: PGN F004 FEF1 FEC1 FEE0 FEE5 FEEC FECA and BAM frames (EC/EB to FF)
    local foreign; foreign=$(awk '$2 == 0 { p = substr($3, 3, 4); if (p != "F004" && p != "FEF1" && p != "FEC1" && p != "FEE0" && p != "FEE5" && p != "FEEC" && p != "FECA" && p != "ECFF" && p != "EBFF") n++ } END { print n + 0 }' "$D3/journal.txt")
    local eec_min other_min
    eec_min=$(awk '$1 == "id" && $2 == "0CF00400" { print $6 }' "$D3/compare.txt")
    other_min=$(awk '$1 == "id" && ($2 == "18FEF100" || $2 == "18FEE000" || $2 == "18FEC100") { if (m == "" || $6 < m) m = $6 } END { print m }' "$D3/compare.txt")
    verdict B3 "[[ $foreign == 0 && '$head3' == *'missing_in_witness=0 data_mismatch=0'* && ${eec_min:-0} -ge 499 && ${other_min:-0} -ge 999 ]]" \
        "$head3 foreign_pgn=$foreign min_interval_eec1_ms=${eec_min:-none} min_interval_1s_pgns_ms=${other_min:-none}"

    # ---- B5: DM1 assembled from journal records, broken sessions flagged ----
    cp "$D1/journal.txt" "$D5/journal.txt"
    awk '
        $2 == 0 && $3 == "1CECFF00" && substr($5, 1, 2) == "20" && substr($5, 11, 6) == "CAFE00" { if (st) broken++; st = 1; sessions++; next }
        $2 == 0 && $3 == "1CEBFF00" && st == 1 { if ($5 == "0104FF640001016E") st = 2; else { wrong++; st = 0 }; next }
        $2 == 0 && $3 == "1CEBFF00" && st == 2 { if ($5 == "02000001BE000201") good++; else wrong++; st = 0; next }
        $2 == 1 && $3 == "0000000A" { ev10++; if (st) { broken++; st = 0 } }
        END { printf "sessions=%d assembled_ok=%d wrong_bytes=%d incomplete_by_frames=%d event10=%d\n", sessions, good, wrong + 0, broken + 0, ev10 + 0 }' \
        "$D5/journal.txt" > "$D5/dm1.txt"
    local l5; l5=$(cat "$D5/dm1.txt")
    local good ev10 wrong sess
    good=$(sed -nE 's/.*assembled_ok=([0-9]+).*/\1/p' <<<"$l5"); ev10=$(sed -nE 's/.*event10=([0-9]+).*/\1/p' <<<"$l5")
    wrong=$(sed -nE 's/.*wrong_bytes=([0-9]+).*/\1/p' <<<"$l5"); sess=$(sed -nE 's/.*sessions=([0-9]+).*/\1/p' <<<"$l5")
    verdict B5 "[[ $wrong == 0 && $good -ge 600 && $ev10 -ge 10 && $((sess - good)) -le $ev10 && $tx1 == $tx0 ]]" "$l5 board_tx=$((tx1 - tx0))"
    for d in "$D1" "$D3" "$D5"; do (cd "$d" && sha256sum -- * > SHA256SUMS); done
}

b2() {
    local D=$OUT/b2; rm -rf "$D"; mkdir -p "$D"
    : > "$D/runs.txt"
    one() {  # label -> appends "label found_bitrate ms"; time from can-host start to "bitrate found"
        stack_start --bitrate auto
        sleep "${2:-4}"
        T 'cat /tmp/ackline-ti/host.log' > "$D/host_last.log"
        stack_stop
        awk -v l="$1" '/can-host on/ { t0 = $1 } /bitrate found/ { printf "%s %s %d\n", l, $4, $1 - t0; f = 1; exit } END { if (!f) print l, "none", -1 }' "$D/host_last.log" >> "$D/runs.txt"
    }
    local tx0 e0 e1; tx0=$(tx_count)
    for rate in 250000 500000; do
        pi_rate $rate; sleep 2
        e0=$(gen_state)
        for i in $(seq 10); do one "bus$rate"; done
        e1=$(gen_state)
        echo "generator at $rate before: $e0; after: $e1" >> "$D/generator.txt"
    done
    pi_rate 250000; sleep 2
    # silent bus: traffic appears 30 s after the start; time from "bus restore" to found
    for i in $(seq 5); do
        gen "bus cut"; ecu "std off"; ecu "dm1 off"; sleep 1
        stack_start --bitrate auto
        sleep 30
        gen "bus restore"; ecu "std on"; ecu "dm1 on"
        sleep 5
        T 'cat /tmp/ackline-ti/host.log' > "$D/host_last.log"
        stack_stop
        local tr; tr=$(P "grep 'ctl: bus restore' ackline-sim/bus-gen.log | tail -1 | cut -d' ' -f1")
        awk -v l="silent" -v tr="$tr" '/bitrate found/ { printf "%s %s %d\n", l, $4, $1 - tr; f = 1; exit } END { if (!f) print l, "none", -1 }' "$D/host_last.log" >> "$D/runs.txt"
        grep -c "trying" "$D/host_last.log" >> "$D/silent_tries.txt"
    done
    local tx1; tx1=$(tx_count)
    stat() { awk -v l="$1" '$1 == l { n++; if ($2 != want) bad++; v[n] = $3 } END { for (i = 1; i <= n; i++) for (j = i + 1; j <= n; j++) if (v[j] < v[i]) { t = v[i]; v[i] = v[j]; v[j] = t } printf "%d/%d median %d max %d", n - bad, n, v[int((n + 1) / 2)], v[n] }' want="$2" "$D/runs.txt"; }
    local s250 s500 ssil worst
    s250=$(stat bus250000 250000); s500=$(stat bus500000 500000); ssil=$(stat silent 250000)
    worst=$(awk '{ if ($3 > m) m = $3; if ($2 == "none") bad = 1 } END { print bad ? 99999 : m }' "$D/runs.txt")
    local states; states=$(grep -oE "ERROR-[A-Z]+|BUS-OFF" "$D/generator.txt" | sort | uniq -c | tr -s " \n" " " || true)
    (cd "$D" && sha256sum -- * > SHA256SUMS)
    verdict B2 "[[ $worst -le 3000 && $tx1 == $tx0 ]]" \
        "at250: $s250 ms; at500: $s500 ms; silent_bus: $ssil ms; generator_states_before_after=[$states] board_tx=$((tx1 - tx0))"
}

ctl() { T "/opt/ackline/bin/can-host --send '$*'"; }
listen_only() { T "ip -d link show $IF | grep -c LISTEN-ONLY" || true; }

# B6: request windows on the single port. can-host runs unfiltered so that the
# journal holds the generator's test frame 18FF00F0 (10 ms, running counter):
# frames missing from the counter around a window are the read gap.
b6() {
    local D=$OUT/b6; rm -rf "$D"; mkdir -p "$D"
    ecu "dm1 on"; ecu "std on"; ecu "unmute"; ecu "vin slow 100"; gen "bus restore"; gen "seq on"
    local tx0; tx0=$(tx_count)
    stack_start --bitrate 250000 --tx --no-filter --window-interval 4 --min-interval 4
    sleep 5
    for r in "65253 0" "65260 255" "65260 0"; do
        for _ in $(seq 20); do ctl "req $r"; sleep 5; done
    done
    sleep 2
    local tx1; tx1=$(tx_count)
    stack_stop
    T 'cat /tmp/ackline-ti/j.bin' > "$D/journal.bin"; T 'cat /tmp/ackline-ti/host.log' > "$D/host.log"
    journal_dump "$D/journal.bin" > "$D/journal.txt"
    awk '
        function hex(s,    i, v) { v = 0; for (i = 1; i <= length(s); i++) v = v * 16 + index("0123456789ABCDEF", substr(s, i, 1)) - 1; return v }
        $2 == 1 && $3 == "00000007" { w++; t7 = $1; ph = 1; gin = 0; next }
        $2 == 1 && $3 == "00000008" { dur = $1 - t7; fr = hex(substr($5, 3, 2) substr($5, 1, 2)); res = hex(substr($5, 9, 2)); ph = 2; after = 0; gout = 0; next }
        $2 == 0 && $3 == "18FF00F0" {
            s = hex(substr($5, 7, 2) substr($5, 5, 2) substr($5, 3, 2) substr($5, 1, 2))
            g = seen ? s - prev - 1 : 0; prev = s; seen = 1
            if (ph == 1) gin += g
            else if (ph == 2) { gout += g; if (++after >= 50) { printf "%d %d %d %d %d\n", fr, res, dur, gin, gout; ph = 0 } }
            else if (g > 0) stray += g
        }
        END { printf "stray %d windows %d\n", stray + 0, w + 0 }' "$D/journal.txt" > "$D/windows.txt"
    # windows.txt: frames_sent result(2 = ok, REQ_OK) duration_ms frames_lost_entering frames_lost_leaving
    local st; st=$(awk '
        NF == 5 { n++; if ($2 == 2) ok++; sent += $1; d[n] = $3; a[n] = $4; b[n] = $5 }
        function med(x, n,    i, j, t) { for (i = 1; i <= n; i++) for (j = i + 1; j <= n; j++) if (x[j] < x[i]) { t = x[i]; x[i] = x[j]; x[j] = t } return x[int((n + 1) / 2)] " max " x[n] }
        /^stray/ { stray = $2 }
        END { printf "windows=%d ok=%d frames_sent=%d window_ms_median=%s; lost_entering_median=%s; lost_leaving_median=%s; lost_outside_windows=%d", n, ok, sent, med(d, n), med(a, n), med(b, n), stray }' "$D/windows.txt")
    local worst; worst=$(awk 'NF == 5 { if ($4 > m) m = $4; if ($5 > m) m = $5 } END { print m + 0 }' "$D/windows.txt")
    local okc sentc; okc=$(sed -nE 's/.* ok=([0-9]+) .*/\1/p' <<<"$st"); sentc=$(sed -nE 's/.*frames_sent=([0-9]+) .*/\1/p' <<<"$st")
    (cd "$D" && sha256sum -- * > SHA256SUMS)
    verdict B6 "[[ $okc == 60 && $sentc == 100 && $((tx1 - tx0)) == 100 && $((worst * 10)) -lt 500 ]]" \
        "$st board_tx=$((tx1 - tx0)) worst_gap_ms=$((worst * 10)) (frames x 10 ms)"
}

# B7: limits of the window.
b7() {
    local D=$OUT/b7; rm -rf "$D"; mkdir -p "$D"
    ecu "unmute"; ecu "dm1 on"; ecu "std on"
    # (b) default 60 s between windows: the second request is refused, no window
    stack_start --bitrate 250000 --tx
    sleep 4
    ctl "req 65253 0"; sleep 3; ctl "req 65253 0"; sleep 2
    T 'cat /tmp/ackline-ti/host.log' > "$D/host_interval.log"
    stack_stop
    local opened refused
    opened=$(grep -c "window open" "$D/host_interval.log" || true)
    refused=$(grep -c "refused: -3" "$D/host_interval.log" || true)
    # (a) no answer: back to listen-only within 2 s; (c) broken VIN: window closed
    stack_start --bitrate 250000 --tx --window-interval 3 --min-interval 3
    sleep 4
    local tx0; tx0=$(tx_count)
    ecu "mute"; ctl "req 65253 0"; sleep 4
    local lo_a; lo_a=$(listen_only)
    ecu "unmute"; ecu "vin break 1"; ctl "req 65260 0"; sleep 5
    local lo_c tx1; lo_c=$(listen_only); tx1=$(tx_count)
    # proof of listen-only after the windows: ACK node off for 10 s
    local s_off s_on
    P 'pkill -x ecu-sim; sudo -n ip link set modb down'
    sleep 10
    s_off=$(gen_state)
    local tx2; tx2=$(tx_count)
    P 'for n in 1 2 3 4 5; do sudo -n ip link set modb up && break; sleep 1; done; cd ackline-sim; (nohup ./ecu-sim --if modb --ctl $HOME/ackline-sim/ecu-sim.ctl >> ecu-sim.log 2>&1 < /dev/null &)'
    sleep 5
    s_on=$(gen_state)
    T 'cat /tmp/ackline-ti/host.log' > "$D/host_windows.log"; T 'cat /tmp/ackline-ti/j.bin' > "$D/journal.bin"
    stack_stop
    journal_dump "$D/journal.bin" > "$D/journal.txt"
    # window durations from events 7 / 8
    local durs; durs=$(awk '$2 == 1 && $3 == "00000007" { t = $1 } $2 == 1 && $3 == "00000008" { printf "%d ", $1 - t }' "$D/journal.txt")
    local res; res=$(grep "window closed" "$D/host_windows.log" | sed -E 's/.*sent, result //' | tr '\n' ' ')
    local dmax; dmax=$(tr ' ' '\n' <<<"$durs" | sort -n | tail -1)
    (cd "$D" && sha256sum -- * > SHA256SUMS)
    verdict B7 "[[ $opened == 1 && $refused == 1 && '$res' == 'no-response broken ' && ${dmax:-9999} -le 2000 && $lo_a == 1 && $lo_c == 1 && $tx2 == $tx1 && '$s_off' == *ERROR-PASSIVE* && '$s_on' == *ERROR-ACTIVE* ]]" \
        "second_request_within_60s: windows_opened=$opened refused=$refused; results=[$res] window_ms=[$durs] listen_only_after=$lo_a,$lo_c frames_sent_in_windows=$((tx1 - tx0)) tx_with_ack_node_off=$((tx2 - tx1)) generator_ack_off=\"$s_off\" after=\"$s_on\""
}

# B8: portability of the core and of the request logic.
b8() {
    local D=$OUT/b8; rm -rf "$D"; mkdir -p "$D"
    local TC=/opt/ti-sdk/linux-devkit/sysroots/x86_64-arago-linux/usr/bin/aarch64-oe-linux/aarch64-oe-linux-
    "${TC}readelf" -d "$REPO/build-arm64/libcancore.so" | grep NEEDED > "$D/needed.txt"
    "${TC}nm" -D --undefined-only "$REPO/build-arm64/libcancore.so" > "$D/undefined.txt"
    "$REPO/build/test_cancore" > "$D/unit_x86_64.txt" 2>&1 && "$REPO/build/test_j1939req" >> "$D/unit_x86_64.txt" 2>&1 || true
    T 'uname -m; LD_LIBRARY_PATH=/opt/ackline/lib /opt/ackline/bin/test_cancore; /opt/ackline/bin/test_j1939req' > "$D/unit_aarch64.txt" 2>&1 || true
    sha256sum "$REPO/src/j1939req/j1939req.c" "$REPO/src/j1939req/j1939req.h" "$REPO/src/cancore/cancore.c" > "$D/sources.sha256"
    wc -l "$REPO/src/canhost/can_host.c" "$REPO/src/cancore/cancore.c" "$REPO/src/j1939req/j1939req.c" > "$D/lines.txt"
    local needed bad x86 arm
    needed=$(grep -c NEEDED "$D/needed.txt"); bad=$(grep -cE " (socket|open|openat|pthread_[a-z_]+|malloc|calloc|realloc|clock_gettime|read|write)(@|$)" "$D/undefined.txt" || true)
    x86=$(grep -c "tests passed" "$D/unit_x86_64.txt" || true); arm=$(grep -c "tests passed" "$D/unit_aarch64.txt" || true)
    (cd "$D" && sha256sum -- * > SHA256SUMS)
    verdict B8 "[[ $needed == 1 && $bad == 0 && $x86 == 2 && $arm == 2 ]] && grep -q libc.so.6 '$D/needed.txt'" \
        "needed=[$(awk '{ print $NF }' "$D/needed.txt" | tr -d '[]' | tr '\n' ' ')] undefined=[$(awk '$1 == "U" { print $2 }' "$D/undefined.txt" | sed 's/@.*//' | tr '\n' ' ')] forbidden_symbols=$bad unit_tests_x86_64=$x86/2 aarch64=$arm/2 can_host_lines=$(awk 'NR == 1 { print $1 }' "$D/lines.txt")"
}

mkdir -p "$OUT"
case "${1:-main}" in
main) main ;;
b2) b2 ;;
b6) b6 ;;
b7) b7 ;;
b8) b8 ;;
*) echo "usage: $0 main|b2|b6|b7|b8"; exit 2 ;;
esac
