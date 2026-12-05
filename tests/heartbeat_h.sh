#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Heartbeat tests H1-H9 (docs/protocol.md), one scenario per run.
#
#   CENTRAL=user@host tests/heartbeat_h.sh SCENARIO            # client: ackline-client on CENTRAL
#   CLIENT=phone [PHONE_IP=...] tests/heartbeat_h.sh SCENARIO  # client: the Android app (adb)
#
# Scenarios (live stream at 50 records/s unless noted):
#   h1    engine off (ignition off after 3 s), then engine on        H1 + H2
#   h1i   engine off with ignition on (-1): bus keeps running        H1, second part
#   h1b   bus cut, then bus restore                                  H1b + H2
#   h9    one identifier dropped (18FEF117), then back               H9
#   h3    central Bluetooth off                                      H3
#   h3b   kill -9 of the peripheral, no restart                      H3b
#   h3c   raw HCI Reset of the peripheral's controller               H3c
#   h3d   kill -9 of the peripheral during a 100 000-record drain    H3d (W from $WINDOW, default 256)
#   h4    100 000-record drain, Status heartbeat intervals           H4 (W from $WINDOW)
#   h8    drain of 100 000 records while the generator runs          H8 ($LIVE=0: peripheral --no-live)
#
# Times are taken from the client's "state: A -> B" lines. Command times come
# from this host's clock; the X1 is chrony-synchronised, the phone is not, so
# for the phone its clock offset is taken from the time anchor of the run.
# Prints one "H... RESULT ..." line with PASS/FAIL against the TR limits.

set -euo pipefail
SCEN=${1:?usage: heartbeat_h.sh h1|h1i|h1b|h9|h3|h3b|h3c|h3d|h4|h8}
REPO=$(cd "$(dirname "$0")/.." && pwd)
CLIENT=${CLIENT:-x1}
WORK=${WORK:-/tmp/ackline-h/$SCEN-$CLIENT}
WINDOW=${WINDOW:-256}
LIVE=${LIVE:-1}
PKG=io.github.olegkukharenko.ackline
REMOTE_DIR=${REMOTE_DIR:-ackline}
REMOTE_LOG=/tmp/ackline-h-client.log
REMOTE_RX=/tmp/ackline-h-rx.bin
PERIPHERAL="$REPO/build/ackline-peripheral"
# PERIPH_HOST=user@board: the peripheral runs on the SK-TDA4VM board
# (docs/test-bench.md) from /opt/ackline/bin, reached with
# ssh (BOARD_SSH_OPTS for extra options); FIFO commands go over ssh, so command times include
# the ssh delay (tens of ms) and transition times come out slightly long.
PERIPH_HOST=${PERIPH_HOST:-}
[[ -n "$PERIPH_HOST" ]] && PERIPHERAL=/opt/ackline/bin/ackline-peripheral
export PATH="${ANDROID_HOME:-$HOME/android-sdk}/platform-tools:$PATH"
PID=

log() { printf '%s %s\n' "$(date +%H:%M:%S.%3N)" "$*"; }
remote() { ssh -o BatchMode=yes "$CENTRAL" "$@"; }
now_ms() { date +%s%3N; }
# Runs a shell command where the peripheral lives.
on_periph() {
    if [[ -n "$PERIPH_HOST" ]]; then ssh -o BatchMode=yes ${BOARD_SSH_OPTS:-} "$PERIPH_HOST" "$*"; else bash -c "$*"; fi
}
kill_periph() { [[ -n "$PID" ]] && on_periph "kill -9 $PID" 2>/dev/null || true; }

cleanup() {
    kill_periph
    [[ -n "$PERIPH_HOST" && -d "$WORK" ]] && on_periph "cat $JOURNAL.log" > "$WORK/peripheral.log" 2>/dev/null || true
    if [[ "$CLIENT" == x1 ]]; then
        remote "pkill -x ackline-client; sudo -n btmgmt power on >/dev/null 2>&1" >/dev/null 2>&1 || true
    else
        adb shell am force-stop "$PKG" >/dev/null 2>&1 || true
        adb shell cmd bluetooth_manager enable >/dev/null 2>&1 || true
    fi
}
trap cleanup EXIT
[[ "$CLIENT" == x1 ]] && : "${CENTRAL:?set CENTRAL=user@host or CLIENT=phone}"

on_periph "pgrep -x ackline-peripheral" >/dev/null && { log "a ackline-peripheral is already running; stop it first"; exit 1; }
rm -rf "$WORK"
mkdir -p "$WORK"
JOURNAL=$WORK/journal.bin
[[ -n "$PERIPH_HOST" ]] && { JOURNAL=/tmp/ackline-h/$SCEN/journal.bin; on_periph "rm -rf /tmp/ackline-h/$SCEN; mkdir -p /tmp/ackline-h/$SCEN"; }

start_peripheral() {  # extra args
    if [[ -n "$PERIPH_HOST" ]]; then
        PID=$(on_periph "nohup $PERIPHERAL -j $JOURNAL -w $WINDOW $* >> $JOURNAL.log 2>&1 < /dev/null & echo \$!")
        sleep 2
        on_periph "kill -0 $PID" || { log "peripheral failed to start"; exit 1; }
        return
    fi
    "$PERIPHERAL" -j "$JOURNAL" -w "$WINDOW" "$@" >>"$WORK/peripheral.log" 2>&1 &
    PID=$!
    sleep 2
    kill -0 "$PID" || { log "peripheral failed to start"; exit 1; }
}

ctl() {  # sends a FIFO command, prints its time (ms since epoch)
    local t
    t=$(now_ms)
    on_periph "echo '$*' > $JOURNAL.ctl"
    log ">> $*" >&2
    echo "$t"
}

start_client() {  # $1 = client mode: live|drain
    if [[ "$CLIENT" == x1 ]]; then
        # OUT.peer is kept: right after the previous scenario killed the
        # peripheral, bluetoothd's cached device has no UUIDs, and only the
        # remembered path lets a new client find it (see is_peripheral()).
        remote "pkill -x ackline-client; rm -f $REMOTE_RX $REMOTE_LOG; for f in $REMOTE_RX.*; do [ \"\$f\" = $REMOTE_RX.peer ] || rm -f \"\$f\"; done" || true
        local mode="-t 600"
        [[ "$1" == drain ]] && mode="--drain"
        remote "cd $REMOTE_DIR || exit 1; nohup ./build/ackline-client $mode -o $REMOTE_RX > $REMOTE_LOG 2>&1 < /dev/null &"
    else
        adb shell input keyevent KEYCODE_WAKEUP >/dev/null
        sleep 1
        adb shell wm dismiss-keyguard >/dev/null
        [[ "$(adb shell settings get global bluetooth_on | tr -d '\r')" == 1 ]] ||
            adb shell cmd bluetooth_manager enable >/dev/null
        adb shell am force-stop "$PKG"
        adb logcat -c
        adb shell am start -n "$PKG/.MainActivity" --ez reset true --ez autostart true >/dev/null
    fi
}

# Client log as "<ms since epoch on this host's clock> <text>" lines.
client_log() {
    if [[ "$CLIENT" == x1 ]]; then
        remote "cat $REMOTE_LOG" 2>/dev/null | awk -v mid="$(date -d 'today 00:00' +%s)" '
            /^[0-9][0-9]:[0-9][0-9]:[0-9][0-9]\.[0-9][0-9][0-9] / {
                ms = ((substr($1, 1, 2) * 60 + substr($1, 4, 2)) * 60 + substr($1, 7, 2)) * 1000 + substr($1, 10, 3)
                printf "%d %s\n", mid * 1000 + ms, substr($0, 14) }'
    else
        # logcat -v epoch: "<seconds>.<ms> <pid> <tid> I flutter : ackline: ...";
        # phone time + (peripheral - phone) from the run's time anchor.
        local raw off
        raw=$(adb logcat -d -v epoch -s flutter:I | grep "ackline:" || true)
        off=$(sed -nE 's/.*time anchor seq [0-9]+: peripheral \+?(-?[0-9]+) ms.*/\1/p' <<<"$raw" | tail -1)
        awk -v off="${off:-0}" '{ split($1, t, "."); sub(/^.*ackline: /, ""); printf "%d %s\n", t[1] * 1000 + t[2] + off, $0 }' <<<"$raw"
    fi
}

wait_for() {  # regex timeout_s: waits until the client log matches
    local deadline=$((SECONDS + $2))
    until client_log | grep -qE -- "$1"; do
        (( SECONDS < deadline )) || { log "timeout waiting for /$1/"; return 1; }
        sleep 1
    done
}

# first_after T REGEX: seconds from T (ms) to the first log line after T
# matching REGEX, or "none".
first_after() {
    client_log | awk -v t="$1" -v re="$2" '$1 >= t && $0 ~ re { printf "%.2f", ($1 - t) / 1000; found = 1; exit }
                                        END { if (!found) print "none" }'
}

# states_between T1 T2 REGEX: state lines in [T1, T2] whose new state matches.
states_between() {
    client_log | awk -v a="$1" -v b="$2" -v re="$3" '$1 >= a && $1 <= b && /state: / {
        n = split($0, p, " -> "); if (p[n] ~ re) print substr($0, index($0, " ") + 1) }'
}

le() { awk -v x="$1" -v y="$2" 'BEGIN { exit !(x != "none" && x + 0 <= y + 0) }'; }
pf() { if eval "$1"; then echo PASS; else echo FAIL; fi; }  # PASS/FAIL of a condition string

result() { log "$SCEN RESULT [$CLIENT] $*"; }

live_setup() {  # extra peripheral args
    start_peripheral -r 50 "$@"
    start_client live
    wait_for "-> data fresh" 60
    sleep 5
}

case "$SCEN" in
h1)
    live_setup
    t0=$(ctl "engine off 3000")
    sleep 15
    t1=$(ctl "engine on")
    sleep 8
    off=$(first_after "$t0" "-> engine off, bus active")
    silent=$(first_after "$t0" "-> engine off, bus silent")
    back=$(first_after "$t1" "-> data fresh")
    bad=$(states_between "$t0" "$t1" "bus not visible|link lost")
    result "engine_off_s=$off silent_view_s=$silent fresh_after_on_s=$back forbidden=${bad:-none}" \
        "$(pf 'le "$off" 2 && le "$back" 2 && [[ -z "$bad" && "$silent" != none ]]')"
    ;;
h1i)
    live_setup
    t0=$(ctl "engine off -1")
    sleep 12
    t1=$(ctl "engine on")
    sleep 6
    off=$(first_after "$t0" "-> engine off, bus active")
    bad=$(states_between "$t0" "$t1" "bus silent|bus not visible|link lost")
    result "engine_off_s=$off forbidden=${bad:-none}" "$(pf 'le "$off" 2 && [[ -z "$bad" ]]')"
    ;;
h1b)
    live_setup
    t0=$(ctl "bus cut")
    sleep 10
    t1=$(ctl "bus restore")
    sleep 6
    lost=$(first_after "$t0" "-> bus not visible")
    back=$(first_after "$t1" "-> data fresh")
    bad=$(states_between "$t0" "$t1" "engine off|link lost")
    result "bus_not_visible_s=$lost fresh_after_restore_s=$back forbidden=${bad:-none}" \
        "$(pf 'le "$lost" 5 && le "$back" 2 && [[ -z "$bad" ]]')"
    ;;
h9)
    live_setup
    t0=$(ctl "drop 18FEF117")
    sleep 9
    t1=$(ctl "undrop 18FEF117")
    sleep 4
    miss=$(first_after "$t0" "-> signal missing \\(no 18FEF117\\)")
    bad=$(states_between "$t0" "$t1" "bus not visible|engine off|link lost")
    result "signal_missing_s=$miss named=$([[ $miss != none ]] && echo 18FEF117 || echo -) forbidden=${bad:-none}" \
        "$(pf 'le "$miss" 5 && [[ -z "$bad" ]]')"
    ;;
h3)
    live_setup
    t0=$(now_ms)
    if [[ "$CLIENT" == x1 ]]; then remote "sudo -n btmgmt power off" >/dev/null; else adb shell cmd bluetooth_manager disable >/dev/null; fi
    log ">> central Bluetooth off"
    sleep 8
    if [[ "$CLIENT" == x1 ]]; then remote "sudo -n btmgmt power on" >/dev/null; else adb shell cmd bluetooth_manager enable >/dev/null; fi
    t1=$(now_ms)
    lost=$(first_after "$t0" "-> link lost")
    bad=$(states_between "$t0" "$t1" "bus not visible|engine off")
    result "link_lost_s=$lost forbidden=${bad:-none}" "$(pf 'le "$lost" 3 && [[ -z "$bad" ]]')"
    ;;
h3b | h3c)
    live_setup
    t0=$(now_ms)
    if [[ "$SCEN" == h3b ]]; then
        kill_periph
        PID=
        log ">> kill -9 peripheral (not restarted)"
    else
        on_periph "sudo -n hcitool -i hci0 cmd 0x03 0x0003 2>/dev/null || hcitool -i hci0 cmd 0x03 0x0003" >/dev/null
        log ">> raw HCI Reset of the peripheral controller"
    fi
    sleep 10
    t1=$(now_ms)
    lost=$(first_after "$t0" "-> link lost")
    how=$(client_log | awk -v t="$t0" '$1 >= t && /-> link lost/ { sub(/^[^(]*\(/, ""); sub(/\)$/, ""); print; exit }')
    bad=$(states_between "$t0" "$t1" "bus not visible|engine off")
    result "link_lost_s=$lost cause=\"${how:-?}\" forbidden=${bad:-none}" \
        "$(pf 'le "$lost" 3 && [[ -z "$bad" ]]')"
    if [[ "$SCEN" == h3c ]]; then
        # The raw reset bypasses the kernel, which keeps the old state: the
        # controller's LE event mask is back to default, so LE Connection
        # Complete never reaches the host and every later connection hangs
        # (ACL arrives on an unknown handle). A power cycle re-initialises it.
        on_periph "bluetoothctl power off" >/dev/null
        sleep 2
        on_periph "bluetoothctl power on" >/dev/null
        sleep 2
        log ">> peripheral adapter power-cycled after the raw reset"
    fi
    ;;
h3d)
    on_periph "$PERIPHERAL -j $JOURNAL --prefill 100000 -r 50" >/dev/null 2>&1
    start_peripheral -r 0
    start_client drain
    until (( $(on_periph "cat $JOURNAL.ack" 2>/dev/null || echo 0) >= 30000 )); do sleep 0.2; done
    t0=$(now_ms)
    kill_periph
    PID=
    log ">> kill -9 peripheral at ack $(on_periph "cat $JOURNAL.ack") (W=$WINDOW)"
    sleep 12
    lost=$(first_after "$t0" "-> link lost")
    how=$(client_log | awk -v t="$t0" '$1 >= t && /-> link lost/ { sub(/^[^(]*\(/, ""); sub(/\)$/, ""); print; exit }')
    result "W=$WINDOW link_lost_s=$lost cause=\"${how:-?}\"" "$(pf 'le "$lost" 5')"
    ;;
h4 | h8)
    on_periph "$PERIPHERAL -j $JOURNAL --prefill 100000 -r 50" >/dev/null 2>&1
    args=(-r 0)
    [[ "$SCEN" == h8 ]] && args=(-r 50)
    [[ "$LIVE" == 0 ]] && args+=(--no-live)
    start_peripheral "${args[@]}"
    t0=$(now_ms)
    start_client drain
    if [[ "$CLIENT" == x1 ]]; then
        while remote "pgrep -x ackline-client >/dev/null"; do sleep 2; done
        hb=$(remote "grep ^HEARTBEAT $REMOTE_LOG" || true)
        res=$(remote "grep ^RESULT $REMOTE_LOG" || true)
        gap=$(sed -nE 's/.*max_status_gap_ms=([0-9]+).*/\1/p' <<<"$hb")
        secs=$(sed -nE 's/.* seconds_from_start=([0-9.]+).*/\1/p' <<<"$res")
    else
        wait_for "journal drained" 900
        line=$(client_log | grep "journal drained" | tail -1)
        gap=$(sed -nE 's/.*max Status gap ([0-9]+) ms.*/\1/p' <<<"$line")
        secs=$(sed -nE 's/.*records in ([0-9.]+) s.*/\1/p' <<<"$line")
    fi
    t1=$(now_ms)
    lost=$(states_between "$t0" "$t1" "link lost" | grep -v "disconnected" || true)
    notfresh=$(client_log | awk -v a="$t0" -v b="$t1" '$1 >= a && $1 <= b && /state: / && seen && !/-> data fresh/ { print } /-> data fresh/ { seen = 1 }')
    reconn=$(client_log | grep -cE "reconnecting|link lost:" || true)
    if [[ "$SCEN" == h4 ]]; then
        # The 2 s limit applies to the working window; larger ones are measured only.
        ok=$(pf '[[ -z "$lost" && "$reconn" == 0 ]] && { [[ "$WINDOW" != 256 ]] || le "${gap:-none}" 2000; }')
        result "W=$WINDOW drain_s=$secs max_status_gap_ms=$gap link_lost=${lost:-none} reconnects=$reconn" "$ok"
    else
        ok=$(pf '[[ -z "$notfresh" && "$reconn" == 0 ]]')
        [[ "$LIVE" == 0 ]] && ok="(comparison run)"
        result "live=$LIVE drain_s=$secs left_fresh=${notfresh:-never} reconnects=$reconn" "$ok"
    fi
    ;;
*)
    echo "unknown scenario $SCEN" >&2
    exit 2
    ;;
esac
client_log > "$WORK/client.log"
