#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Block V of the SK-TDA4VM bench (docs/test-bench.md): the whole chain bus -> board -> BLE -> phone.
# Configuration: Raspberry Pi Zero 2 W (bus), SK-TDA4VM (device), Pixel (app).
#
#   tests/ti_block_v.sh v1          # state changes
#
# Bus: Pi hat0 = bus-gen (commands), Pi modb = ecu-sim (ACK node; its periodic
# messages are switched off for v1 so that "bus cut" really silences the bus).
# Board: can-host (listen-only, auto bitrate, default filter) + ackline-peripheral
# --source unix:. Command times come from marker frames timestamped by the
# board itself; the app's times are
# corrected by its time anchor to the board clock.
set -euo pipefail
REPO=$(cd "$(dirname "$0")/.." && pwd)
: "${BOARD:?set BOARD=user@host of the SK-TDA4VM board}"
: "${SIM_HOST:?set SIM_HOST=user@host of the Raspberry Pi bus simulator}"
BOARD_SSH_OPTS=${BOARD_SSH_OPTS:-}
IF=${IF:-mcu_mcan0}
OUT=${OUT:-$REPO/build/ti-stand/$(date +%F)}
REPEAT=${REPEAT:-10}
PKG=io.github.olegkukharenko.ackline
export PATH="${ANDROID_HOME:-$HOME/android-sdk}/platform-tools:$PATH"
T() { ssh -o BatchMode=yes $BOARD_SSH_OPTS "$BOARD" "$@"; }
P() { ssh -o BatchMode=yes "$SIM_HOST" "$@"; }
log() { printf '%s %s\n' "$(date +%H:%M:%S.%3N)" "$*"; }
ecu() { P "echo '$*' > ackline-sim/ecu-sim.ctl"; }
# gen CMD: sends a generator command. bus-gen puts a marker frame 18FF01F0 on
# the bus for each one; the board timestamps it (v1), so no clocks are compared.
gen() { P "echo '$*' > ackline-sim/bus-gen.ctl"; }
verdict() { if eval "$2"; then R=PASS; else R=FAIL; fi; log "$1 RESULT [phone] $3 $R"; echo "$1 [phone] $3 $R" >> "$OUT/summary.txt"; }
offset() {  # clock of a host minus this host, ms: offset T|P
    local s r e; s=$(date +%s%3N); r=$("$1" 'date +%s%3N'); e=$(date +%s%3N); echo $((r - (s + e) / 2))
}

stack_start() {
    T "pkill -x can-host; pkill -x ackline-peripheral; [ -n \"${KEEP:-}\" ] || rm -rf /tmp/ackline-ti; mkdir -p /tmp/ackline-ti /run/ackline; cd /tmp/ackline-ti;
       (nohup /opt/ackline/bin/can-host --if $IF $* > host.log 2>&1 < /dev/null &); sleep 0.5;
       (nohup /opt/ackline/bin/ackline-peripheral -j /tmp/ackline-ti/j.bin --source unix:/run/ackline/can.sock > periph.log 2>&1 < /dev/null &)"
}
# Journal file -> "ts_ms type id dlc data" lines (24-byte records).
journal_dump() {
    od -An -v -tx1 -w24 "$1" | awk '
        function hex(s,    i, v) { v = 0; s = toupper(s); for (i = 1; i <= length(s); i++) v = v * 16 + index("0123456789ABCDEF", substr(s, i, 1)) - 1; return v }
        NF == 24 { ts = hex($10 $9 $8 $7 $6 $5); dlc = int(ts / 17592186044416); ts -= dlc * 17592186044416
                   id = hex($14 $13 $12 $11); type = int(id / 536870912); id -= type * 536870912
                   printf "%d %d %08X %d %s\n", ts, type, id, dlc, toupper($15 $16 $17 $18 $19 $20 $21 $22) }'
}
stack_stop() { T "pkill -x ackline-peripheral; sleep 1; pkill -x can-host; sleep 0.5; true"; }

app_start() {
    adb shell input keyevent KEYCODE_WAKEUP > /dev/null; sleep 1; adb shell wm dismiss-keyguard > /dev/null
    adb shell am force-stop "$PKG"; adb logcat -c
    # logcat keeps only minutes of history: record it from the start
    if [[ -n "${LOGCAT:-}" ]]; then adb logcat -v epoch -s flutter:I > "$LOGCAT" 2> /dev/null & LCPID=$!; fi
    # shellcheck disable=SC2086
    adb shell am start -n "$PKG/.MainActivity" --ez reset "${APP_RESET:-true}" --ez autostart true ${APP_EXTRAS:-} > /dev/null
}
app_stop() { adb shell am force-stop "$PKG" || true; [[ -n "${LCPID:-}" ]] && kill "$LCPID" 2> /dev/null || true; }
# App log as "<epoch ms on the board clock> <text>".
app_log() {
    local raw off
    if [[ -n "${LOGCAT:-}" ]]; then raw=$(grep "ackline:" "$LOGCAT" || true); else raw=$(adb logcat -d -v epoch -s flutter:I | grep "ackline:" || true); fi
    off=$(sed -nE 's/.*time anchor seq [0-9]+: peripheral \+?(-?[0-9]+) ms.*/\1/p' <<< "$raw" | tail -1)
    awk -v off="${off:-0}" '{ split($1, t, "."); sub(/^.*ackline: /, ""); printf "%d %s\n", t[1] * 1000 + t[2] + off, $0 }' <<< "$raw"
}
wait_for() {
    local deadline=$((SECONDS + $2))
    until app_log | grep -qE -- "$1"; do
        ((SECONDS < deadline)) || { log "timeout waiting for /$1/"; return 1; }
        sleep 2
    done
}

# V1: state changes. Ten rounds of: engine off -> "engine off, bus active";
# engine on -> "data fresh"; bus cut -> "bus not visible"; bus restore ->
# fresh; drop EEC1 -> "signal missing"; undrop -> fresh. 20 s between commands.
v1() {
    local D=$OUT/v1; rm -rf "$D"; mkdir -p "$D"
    ecu "std off"; ecu "dm1 off"
    gen "bus restore"; gen "undrop 0CF00400"; gen "engine on"
    LOGCAT=$D/logcat.txt
    echo "clock offsets to this host, ms: board $(offset T), pi $(offset P)" > "$D/clocks.txt"
    stack_start --bitrate auto
    sleep 3
    app_start
    wait_for "-> data fresh" 90
    sleep 8
    : > "$D/commands.txt"
    T "(nohup candump -L $IF,18FF01F0:1FFFFFFF > /tmp/ackline-ti/marks.log 2>&1 < /dev/null &)"
    sleep 1
    for i in $(seq "$REPEAT"); do
        for c in "engine off -1|engine off, bus active" "engine on|data fresh" "bus cut|bus not visible" "bus restore|data fresh" \
            "drop 0CF00400|signal missing" "undrop 0CF00400|data fresh"; do
            gen "${c%%|*}"
            echo "$c" >> "$D/commands.txt"
            sleep 20
        done
        log "round $i/$REPEAT done"
    done
    app_log > "$D/app.log"
    app_stop
    T 'pkill -x candump; cat /tmp/ackline-ti/marks.log' > "$D/marks.log"
    # command times on the board clock: the n-th marker belongs to the n-th command
    paste -d"|" <(tr -d "()" < "$D/marks.log" | awk '{ printf "%d\n", $1 * 1000 }') "$D/commands.txt" > "$D/commands_timed.txt"
    T 'cat /tmp/ackline-ti/periph.log' > "$D/periph.log"; T 'cat /tmp/ackline-ti/host.log' > "$D/host.log"
    stack_stop
    ecu "std on"; ecu "dm1 on"
    # latency per command: first matching state line within 20 s after the command
    awk -F'|' 'FNR == NR { n++; ct[n] = $1; cmd[n] = $2; want[n] = $3; next }
        { sp = index($0, " "); lt[++m] = substr($0, 1, sp - 1) + 0; ltxt[m] = substr($0, sp + 1) }
        END {
            for (i = 1; i <= n; i++) {
                r = "none"
                for (j = 1; j <= m; j++) if (lt[j] >= ct[i] - 50 && lt[j] < ct[i] + 20000 && index(ltxt[j], "state: ") && index(ltxt[j], "-> " want[i])) { r = lt[j] - ct[i]; break }
                printf "%s|%s|%s\n", cmd[i], want[i], r
            }
        }' "$D/commands_timed.txt" "$D/app.log" > "$D/latency.txt"
    local st; st=$(awk -F'|' '{ k = $1; if (!(k in n)) order[++c] = k; n[k]++; if ($3 == "none") miss[k]++; else { v[k, n[k] - miss[k]] = $3; if ($3 > mx[k]) mx[k] = $3 } }
        END { for (o = 1; o <= c; o++) { k = order[o]; g = n[k] - miss[k]; for (i = 1; i <= g; i++) for (j = i + 1; j <= g; j++) if (v[k, j] < v[k, i]) { t = v[k, i]; v[k, i] = v[k, j]; v[k, j] = t }
              printf "%s: %d/%d median %d max %d ms; ", k, g, n[k], v[k, int((g + 1) / 2)], mx[k] } }' "$D/latency.txt")
    local worst missing
    worst=$(awk -F'|' '$3 != "none" && $3 > m { m = $3 } END { print m + 0 }' "$D/latency.txt")
    missing=$(grep -c "|none$" "$D/latency.txt" || true)
    (cd "$D" && sha256sum -- * > SHA256SUMS)
    local nm nc; nm=$(grep -c "" "$D/marks.log"); nc=$(grep -c "" "$D/commands.txt")
    verdict V1 "[[ $nm == $nc && $missing == 0 && $worst -le 5000 ]]" "$st missing=$missing worst_ms=$worst markers=$nm/$nc"
}

# V2: delay of live values, from the frame's reception on the board (the
# record's timestamp) to its arrival in the app (phone clock corrected by the
# time anchor): 10 min without a drain, then during a drain of 100 000 records.
v2() {
    local D=$OUT/v2; rm -rf "$D"; mkdir -p "$D"
    ecu "std on"; ecu "dm1 on"; gen "bus restore"; gen "undrop 0CF00400"; gen "engine on"
    lat() {  # app log -> "n median p95 max" of (arrival - record time), up to an optional end time
        awk -v end="${2:-0}" '$2 == "live" && (!end || $1 <= end) { sub(/ts=/, "", $4); v[++n] = $1 - $4 }
            END { for (i = 2; i <= n; i++) { x = v[i]; for (j = i - 1; j >= 1 && v[j] > x; j--) v[j + 1] = v[j]; v[j + 1] = x }
                  if (!n) { print "0 none none none"; exit } printf "%d %d %d %d\n", n, v[int((n + 1) / 2)], v[int(n * 0.95 + 0.5)], v[n] }' "$1"
    }
    # ---- phase 1: live stream only ----
    LOGCAT=$D/logcat_idle.txt
    stack_start --bitrate auto
    sleep 3
    app_start
    wait_for "-> data fresh" 90
    sleep "${V2_SECONDS:-600}"
    app_log > "$D/app_idle.log"
    app_stop
    stack_stop
    # ---- phase 2: during a drain of 100 000 stored records ----
    LOGCAT=$D/logcat_drain.txt
    T "rm -rf /tmp/ackline-ti; mkdir -p /tmp/ackline-ti /run/ackline; /opt/ackline/bin/ackline-peripheral -j /tmp/ackline-ti/j.bin --prefill 100000 -r 50 > /dev/null 2>&1"
    KEEP=1 stack_start --bitrate auto
    sleep 3
    app_start
    wait_for "journal drained" 1200
    app_log > "$D/app_drain.log"
    app_stop
    T 'cat /tmp/ackline-ti/periph.log' > "$D/periph_drain.log"
    stack_stop
    local tend drain l1 l2
    tend=$(awk '/journal drained/ { print $1; exit }' "$D/app_drain.log")
    drain=$(grep -m1 "journal drained" "$D/app_drain.log" | sed -E 's/^[0-9]+ //')
    l1=$(lat "$D/app_idle.log"); l2=$(lat "$D/app_drain.log" "$tend")
    local left; left=$(awk -v e="$tend" '$1 <= e && /state: / && seen && !/-> data fresh/ { n++ } /-> data fresh/ { seen = 1 } END { print n + 0 }' "$D/app_drain.log")
    (cd "$D" && sha256sum -- * > SHA256SUMS)
    verdict V2 "[[ $(awk '{ print $4 }' <<< "$l1") -le 3500 && $(awk '{ print $4 }' <<< "$l2") -le 3500 ]]" \
        "no_drain(n median p95 max ms)=[$l1] during_drain=[$l2] left_fresh_during_drain=$left; $drain"
}

# One drain of 100 000 stored records; prints "kB_s records_s seconds interval_ms mtu".
# $1 = run directory, $2 = app priority.
drain_once() {
    local D=$1
    mkdir -p "$D"
    LOGCAT=$D/logcat.txt
    T "pkill -x btmon; rm -rf /tmp/ackline-ti; mkdir -p /tmp/ackline-ti /run/ackline; /opt/ackline/bin/ackline-peripheral -j /tmp/ackline-ti/j.bin --prefill 100000 -r 50 > /dev/null 2>&1; (nohup btmon > /tmp/ackline-ti/btmon.txt 2>&1 < /dev/null &)"
    KEEP=1 stack_start --bitrate auto
    sleep 3
    APP_EXTRAS="--es priority $2" app_start
    wait_for "journal drained" 1500 || true
    app_log > "$D/app.log"
    app_stop
    T 'pkill -x btmon; grep -E "Connection interval|LE Connection Update Complete|LE PHY Update|TX PHY|Max TX octets|Connection Complete" /tmp/ackline-ti/btmon.txt | tail -40' > "$D/btmon_extract.txt" || true
    T 'cat /tmp/ackline-ti/periph.log' > "$D/periph.log"
    stack_stop
    local line n s mtu iv
    line=$(grep -m1 "journal drained" "$D/app.log" || true)
    n=$(sed -nE 's/.*drained: ([0-9]+) records in ([0-9.]+) s.*/\1/p' <<< "$line"); s=$(sed -nE 's/.*drained: ([0-9]+) records in ([0-9.]+) s.*/\2/p' <<< "$line")
    mtu=$(sed -nE 's/.*START [0-9]+ \(journal .*, MTU ([0-9]+)\).*/\1/p' "$D/app.log" | tail -1)
    iv=$(sed -nE 's/.*Connection interval: ([0-9.]+) msec.*/\1/p' "$D/btmon_extract.txt" | tail -1)
    if [[ -z "$n" ]]; then echo "none none none ${iv:-?} ${mtu:-?}"; return; fi
    awk -v n="$n" -v s="$s" -v iv="${iv:-?}" -v mtu="${mtu:-?}" 'BEGIN { printf "%.2f %.0f %.1f %s %s\n", n * 24 / s / 1000, n / s, s, iv, mtu }'
}
board_mtu() {  # 517 (default) or a smaller server MTU through bluetoothd's main.conf
    T "sed -i '/^# Ackline V3/d; /^ExchangeMTU/d; /^\[GATT\]\$/d' /etc/bluetooth/main.conf; [ $1 = 517 ] || printf '[GATT]\n# Ackline V3: server ATT MTU for the throughput matrix\nExchangeMTU=$1\n' >> /etc/bluetooth/main.conf; systemctl restart bluetooth; sleep 3; bluetoothctl show | grep -c 'Powered: yes'" > /dev/null
}

# V3: drain throughput on the board's Bluetooth 4.2 module, W = 256:
# priority balanced / high x MTU 517 / 247, RUNS drains each.
v3() {
    local D=$OUT/v3; rm -rf "$D"; mkdir -p "$D"
    ecu "std on"; ecu "dm1 on"; gen "bus restore"; gen "engine on"
    : > "$D/runs.txt"
    for mtu in 517 247; do
        board_mtu $mtu
        for pr in balanced high; do
            for r in $(seq "${RUNS:-3}"); do
                local res; res=$(drain_once "$D/mtu${mtu}_${pr}_$r" "$pr")
                echo "$mtu $pr $r $res" >> "$D/runs.txt"
                log "mtu $mtu priority $pr run $r: $res (kB/s rec/s s interval mtu)"
            done
        done
    done
    board_mtu 517
    local st; st=$(awk '$4 != "none" { k = $1 "/" $2; if (!(k in n)) o[++c] = k; v[k, ++n[k]] = $4; iv[k] = $7; m[k] = $8 }
        END { for (i = 1; i <= c; i++) { k = o[i]; for (a = 1; a <= n[k]; a++) for (b = a + 1; b <= n[k]; b++) if (v[k, b] < v[k, a]) { t = v[k, a]; v[k, a] = v[k, b]; v[k, b] = t }
              printf "%s: median %.2f kB/s (%s..%s), interval %s ms, MTU %s; ", k, v[k, int((n[k] + 1) / 2)], v[k, 1], v[k, n[k]], iv[k], m[k] } }' "$D/runs.txt")
    local failed; failed=$(grep -c " none " "$D/runs.txt" || true)
    (cd "$D" && sha256sum runs.txt */app.log > SHA256SUMS)
    verdict V3 "[[ $failed == 0 ]]" "$st failed_runs=$failed"
}

# V5: the same drain (priority high, MTU 517) while a large file is copied from
# the board over its Wi-Fi (same radio module).
v5() {
    local D=$OUT/v5; rm -rf "$D"; mkdir -p "$D"
    T 'iw dev wlp1s0 link' > "$D/wifi_link.txt" 2>&1 || true
    local base; base=$(drain_once "$D/quiet" high)
    ( ssh -o BatchMode=yes $BOARD_SSH_OPTS "${BOARD_WIFI:-$BOARD}" 'head -c 2000000000 /dev/zero' 2> "$D/copy.err" | wc -c > "$D/copy_bytes.txt" ) &
    local cp=$!
    sleep 2
    local t0=$SECONDS
    local load; load=$(drain_once "$D/wifi_load" high)
    local secs=$((SECONDS - t0))
    kill $cp 2> /dev/null || true; pkill -f "head -c 2000000000" 2> /dev/null || true
    sleep 1
    local bytes; bytes=$(cat "$D/copy_bytes.txt" 2> /dev/null || echo 0)
    local lost; lost=$(grep -cE "link lost|session failed" "$D/wifi_load/app.log" || true)
    local drop; drop=$(awk -v a="${base%% *}" -v b="${load%% *}" 'BEGIN { if (a == "none" || b == "none") print "n/a"; else printf "%.0f", (1 - b / a) * 100 }')
    (cd "$D" && sha256sum */app.log wifi_link.txt > SHA256SUMS)
    verdict V5 "[[ '${load%% *}' != none && $lost == 0 ]]" \
        "quiet=[$base] with_wifi_copy=[$load] drop_percent=$drop wifi_bytes_copied=$bytes in ~${secs}s ble_disconnects=$lost band=$(grep -oE 'freq: [0-9.]+' "$D/wifi_link.txt" | head -1)"
}

# V4: catch-up after 10 minutes without the phone, three times.
v4() {
    local D=$OUT/v4; rm -rf "$D"; mkdir -p "$D"
    ecu "std on"; ecu "dm1 on"; gen "bus restore"; gen "engine on"
    stack_start --bitrate auto
    sleep 3
    LOGCAT=$D/logcat_0.txt
    app_start
    wait_for "journal drained" 120
    : > "$D/cycles.txt"
    for i in 1 2 3; do
        app_stop
        local s0; s0=$(T 'stat -c %s /tmp/ackline-ti/j.bin')
        sleep "${V4_SECONDS:-600}"
        local s1; s1=$(T 'stat -c %s /tmp/ackline-ti/j.bin')
        LOGCAT=$D/logcat_$i.txt
        APP_RESET=false app_start
        wait_for "journal drained" 300 || true
        sleep 20
        app_log > "$D/app_$i.log"
        local t0 t1 age gaps
        t0=$(awk '/ START [0-9]+ \(journal/ { print $1; exit }' "$D/app_$i.log"); t1=$(awk '/journal drained/ { print $1; exit }' "$D/app_$i.log")
        age=$(awk '$2 == "live" { sub(/ts=/, "", $4); d = $1 - $4; if (d > m) m = d } END { print m + 0 }' "$D/app_$i.log")
        gaps=$(grep -cE "(gap|bad).*: START" "$D/app_$i.log" || true)
        echo "$i stored_while_away=$(((s1 - s0) / 24)) catch_up_ms=$((${t1:-0} - ${t0:-0})) resumed_from=$(sed -nE 's/.* START ([0-9]+) \(journal.*/\1/p' "$D/app_$i.log" | head -1) max_live_age_ms=$age restarts_for_gaps=$gaps $(grep -m1 -oE 'journal drained: [0-9]+ records' "$D/app_$i.log" || echo 'not drained')" >> "$D/cycles.txt"
        log "cycle $i: $(tail -1 "$D/cycles.txt")"
    done
    app_stop
    T 'cat /tmp/ackline-ti/periph.log' > "$D/periph.log"
    stack_stop
    local bad; bad=$(awk '{ for (i = 1; i <= NF; i++) { if ($i ~ /^max_live_age_ms=/) { split($i, a, "="); if (a[2] > 3500) b++ } if ($i ~ /^restarts_for_gaps=/) { split($i, a, "="); if (a[2] > 0) b++ } } if ($0 ~ /not drained/) b++ } END { print b + 0 }' "$D/cycles.txt")
    (cd "$D" && sha256sum cycles.txt app_*.log > SHA256SUMS)
    verdict V4 "[[ $bad == 0 ]]" "$(tr '\n' ';' < "$D/cycles.txt")"
}

# V7: endurance, shortened from 8 h to V7_MINUTES (default 60) by the owner's
# decision. Stream on, phone connected; phone Bluetooth off for 1 min every
# 20 min; an engine-hours request through the window every 10 min; RSS of
# can-host, the agent and bluetoothd every 2 min.
v7() {
    local D=$OUT/v7; rm -rf "$D"; mkdir -p "$D"
    local M=${V7_MINUTES:-60}
    ecu "std on"; ecu "dm1 on"; ecu "unmute"; gen "bus restore"; gen "engine on"
    stack_start --bitrate auto --tx --window-interval 60 --min-interval 60
    sleep 3
    LOGCAT=$D/logcat.txt
    app_start
    wait_for "-> data fresh" 120
    : > "$D/mem.txt"
    local tx0; tx0=$(T "cat /sys/class/net/$IF/statistics/tx_packets")
    for m in $(seq 1 "$M"); do
        if ((m % 2 == 0)); then
            echo "$m $(T 'for p in can-host ackline-peripheral bluetoothd; do awk "/VmRSS/ { printf \"%s \", \$2 }" /proc/$(pgrep -x $p | head -1)/status; done')" >> "$D/mem.txt"
        fi
        ((m % 10 == 5)) && T "/opt/ackline/bin/can-host --send 'req 65253 0'"
        if ((m % 20 == 0 && m < M)); then
            adb shell cmd bluetooth_manager disable > /dev/null; log "minute $m: phone Bluetooth off"
            sleep 60
            adb shell cmd bluetooth_manager enable > /dev/null
            continue
        fi
        sleep 60
    done
    # stop the flow, let the phone take the rest
    T 'pkill -x can-host; true'
    sleep 30
    local tx1; tx1=$(T "cat /sys/class/net/$IF/statistics/tx_packets")
    app_log > "$D/app.log"
    app_stop
    T 'cat /tmp/ackline-ti/periph.log' > "$D/periph.log"; T 'cat /tmp/ackline-ti/host.log' > "$D/host.log"
    stack_stop
    local wins ok qlost last acked gaps sessions m10 mend grow
    wins=$(grep -c "window closed" "$D/host.log" || true); ok=$(grep -c "window closed.*result ok" "$D/host.log" || true)
    qlost=$(grep -c "lost reported" "$D/host.log" || true)
    last=$(grep "streaming:" "$D/periph.log" | tail -1 | sed -nE 's/.*journal last ([0-9]+).*/\1/p'); acked=$(grep "streaming:" "$D/periph.log" | tail -1 | sed -nE 's/.*acked ([0-9]+).*/\1/p')
    gaps=$(grep -cE "gap.*: START" "$D/app.log" || true); sessions=$(grep -cE " START [0-9]+ \(journal" "$D/app.log" || true)
    m10=$(awk '$1 == 10 { print $2, $3, $4 }' "$D/mem.txt"); mend=$(tail -1 "$D/mem.txt" | cut -d' ' -f2-4)
    grow=$(awk -v a="$m10" -v b="$mend" 'BEGIN { split(a, x, " "); split(b, y, " "); w = 0; for (i = 1; i <= 3; i++) { g = (y[i] / x[i] - 1) * 100; if (g > w) w = g } printf "%.1f", w }')
    (cd "$D" && sha256sum mem.txt app.log periph.log host.log > SHA256SUMS)
    verdict V7 "[[ $wins -ge $((M / 10)) && $ok == $wins && $qlost == 0 && -n '$last' && '$acked' == '$last' && $gaps == 0 ]] && awk 'BEGIN { exit !($grow <= 10) }'" \
        "minutes=$M records=$last acked_by_phone=$acked sessions=$sessions restarts_for_gaps=$gaps windows=$ok/$wins board_tx=$((tx1 - tx0)) queue_loss_reports=$qlost rss_kB(can-host agent bluetoothd) at_10min=[$m10] at_end=[$mend] worst_growth_percent=$grow"
}

# V6: kill -9 of can-host and of the agent, 5 times each (hard reboot of the
# board is not tested: the owner's decision, no image of its root file system).
v6() {
    local D=$OUT/v6; rm -rf "$D"; mkdir -p "$D"
    ecu "std on"; ecu "dm1 on"; gen "bus restore"; gen "engine on"
    local HOST="/opt/ackline/bin/can-host --if $IF --bitrate auto"
    local AGENT="/opt/ackline/bin/ackline-peripheral -j /tmp/ackline-ti/j.bin --source unix:/run/ackline/can.sock"
    stack_start --bitrate auto
    sleep 3
    LOGCAT=$D/logcat.txt
    app_start
    wait_for "-> data fresh" 120
    sleep 10
    : > "$D/kills.txt"
    for i in 1 2 3 4 5; do
        local t; t=$(T 'date +%s%3N; pkill -9 -x can-host')
        sleep 10
        T "cd /tmp/ackline-ti; (nohup $HOST >> host.log 2>&1 < /dev/null &)"
        sleep 15
        echo "can-host $t" >> "$D/kills.txt"
    done
    for i in 1 2 3 4 5; do
        local t; t=$(T 'date +%s%3N; pkill -9 -x ackline-peripheral')
        sleep 2
        T "cd /tmp/ackline-ti; (nohup $AGENT >> periph.log 2>&1 < /dev/null &)"
        sleep 30
        echo "agent $t" >> "$D/kills.txt"
    done
    app_log > "$D/app.log"
    app_stop
    T 'cat /tmp/ackline-ti/j.bin' > "$D/journal.bin"; T 'cat /tmp/ackline-ti/periph.log' > "$D/periph.log"; T 'cat /tmp/ackline-ti/host.log' > "$D/host.log"
    stack_stop
    journal_dump "$D/journal.bin" > "$D/journal.txt"
    # per kill: app state after it, time back to "data fresh", the longest gap of EEC1 records around it
    awk 'FNR == NR { k[++n] = $2; who[n] = $1; next }
        FILENAME ~ /app.log/ { a[++m] = $1; at[m] = $0; next }
        $2 == 0 && $3 == "0CF00400" { e[++q] = $1 }
        END {
            for (i = 1; i <= n; i++) {
                nv = "none"; fr = "none"; lst = "none"
                for (j = 1; j <= m; j++) if (a[j] > k[i] && a[j] < k[i] + 25000) {
                    if (nv == "none" && index(at[j], "-> bus not visible")) nv = a[j] - k[i]
                    if (lst == "none" && index(at[j], "-> link lost")) lst = a[j] - k[i]
                    if (index(at[j], "-> data fresh")) { fr = a[j] - k[i] }
                }
                g = 0; for (j = 2; j <= q; j++) if (e[j] > k[i] - 2000 && e[j - 1] < k[i] + 20000 && e[j] - e[j - 1] > g) g = e[j] - e[j - 1]
                printf "%s bus_not_visible_ms=%s link_lost_ms=%s fresh_again_ms=%s eec1_max_gap_ms=%d\n", who[i], nv, lst, fr, g
            }
        }' "$D/kills.txt" "$D/app.log" "$D/journal.txt" > "$D/per_kill.txt"
    local starts recov ev9 dup
    starts=$(awk '$2 == 1 && $3 == "00000001"' "$D/journal.txt" | wc -l)
    recov=$(awk '$2 == 1 && $3 == "00000004"' "$D/journal.txt" | wc -l)
    ev9=$(awk '$2 == 1 && $3 == "00000009"' "$D/journal.txt" | wc -l)
    dup=$(grep -cE "duplicate|bad CRC|gap.*: START" "$D/app.log" || true)
    local hostok; hostok=$(awk '/^can-host/ && $2 != "bus_not_visible_ms=none" && $4 != "fresh_again_ms=none"' "$D/per_kill.txt" | wc -l)
    local agentok; agentok=$(awk '/^agent/ && $4 != "fresh_again_ms=none"' "$D/per_kill.txt" | wc -l)
    (cd "$D" && sha256sum kills.txt per_kill.txt journal.bin app.log > SHA256SUMS)
    verdict V6 "[[ $hostok == 5 && $agentok == 5 && $starts == 6 && $ev9 == 0 && $dup == 0 ]]" \
        "can-host_kills_ok=$hostok/5 agent_kills_ok=$agentok/5 process_start_events=$starts journal_recovered_events=$recov queue_loss_events=$ev9 app_duplicates_or_gaps=$dup; $(tr '\n' ';' < "$D/per_kill.txt")"
}

mkdir -p "$OUT"
P 'pgrep -x ecu-sim >/dev/null && pgrep -x bus-gen >/dev/null' || { log "ecu-sim or bus-gen is not running on the Pi"; exit 1; }
case "${1:-}" in
v1) v1 ;;
v2) v2 ;;
v3) v3 ;;
v4) v4 ;;
v5) v5 ;;
v6) v6 ;;
v7) v7 ;;
*) echo "usage: $0 v1|v2|v3|v4|v5|v6|v7"; exit 2 ;;
esac
