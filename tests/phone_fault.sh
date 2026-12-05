#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Phone client fault scenarios, driven from the peripheral host over adb.
#
#   tests/phone_fault.sh p2|p3|p4|multi|random
#
# Needs: tests/phone_bench.sh running (default WORK=/tmp/ackline-phone), the app
# installed, the phone reachable with adb (USB or wireless debugging; set
# PHONE_IP to let the script find the debugging port if mDNS is silent).
#   p2  fresh drain, no fault
#   p3  phone Bluetooth off for OFF_S seconds (default 30) at half of the journal
#   p4  kill -9 of the peripheral at half of the journal, restart after RESTART_S (5)
#   multi  four faults in one drain (phone Bluetooth off, kill -9 peripheral, alternating)
#   random FAULTS_PER_RUN (4) faults of random kinds at random points: phone
#          Bluetooth off 5-30 s or 1 s, kill -9 peripheral, kill -9 app, force-stop app
#          (the app resumes from its stored records after a relaunch)
# Exit code: 0 if the app's SHA-256 matched the journal, 1 mismatch, 3 start failed, 4 timeout.
# Optional: PRIORITY=balanced|high|"low power", PHY=1M|2M, MTU=23..517 (app settings, P5);
# the send window is taken from $WORK/window when the peripheral is restarted.
# Waits for the app's automatic report and prints the report server's verdict.

set -euo pipefail
MODE=${1:?usage: phone_fault.sh p2|p3|p4|multi|random}
REPO=$(cd "$(dirname "$0")/.." && pwd)
WORK=${WORK:-/tmp/ackline-phone}
OFF_S=${OFF_S:-30}
RESTART_S=${RESTART_S:-5}
PKG=io.github.olegkukharenko.ackline
export PATH="${ANDROID_HOME:-$HOME/android-sdk}/platform-tools:$PATH"

log() { printf '%s %s\n' "$(date +%H:%M:%S)" "$*"; }

# Reconnect adb over Wi-Fi if the phone is not attached: by mDNS, or, when the
# phone does not announce itself (seen after re-enabling wireless debugging),
# by scanning PHONE_IP for the debugging port (needs nmap).
if ! adb devices | grep -q "device$"; then
    target=$(adb mdns services | awk '/_adb-tls-connect/ {print $3; exit}')
    if [[ -z "$target" && -n "${PHONE_IP:-}" ]]; then
        for port in $(nmap -Pn -p 30000-65535 --open -T4 "$PHONE_IP" 2>/dev/null | awk -F/ '/^[0-9]+\/tcp/ {print $1}'); do
            adb connect "$PHONE_IP:$port" | grep -q "^connected" && break
        done
    elif [[ -n "$target" ]]; then
        adb connect "$target" >/dev/null
    fi
fi
adb get-state >/dev/null

unlock() {  # wake the screen and dismiss a keyguard without PIN
    local i
    for i in 1 2 3; do
        adb shell input keyevent KEYCODE_WAKEUP
        sleep 1
        adb shell wm dismiss-keyguard
        sleep 1
        adb shell dumpsys window | grep -q "isKeyguardShowing=true" || return 0
        adb shell input swipe 540 1900 540 500 200   # swipe up as a fallback
        sleep 1
    done
    log "phone stays locked (lock-screen PIN?); unlock it by hand"
    return 1
}

tap() {  # tap the first element whose text or content-desc is $1 (retries 5 s)
    local b xml i
    for i in 1 2 3 4 5; do
        adb shell uiautomator dump /sdcard/ui.xml >/dev/null 2>&1
        xml=$(adb shell cat /sdcard/ui.xml)
        grep -qE "(text|content-desc)=\"$1\"" <<<"$xml" && break
        sleep 1
    done
    # No pipeline with an early-exiting head here: under pipefail a SIGPIPE or
    # a non-matching grep would abort the script silently via set -e.
    b=$(awk -v RS='>' -v label="$1" '
        index($0, "text=\"" label "\"") || index($0, "content-desc=\"" label "\"") {
            if (match($0, /bounds="\[[0-9]+,[0-9]+\]\[[0-9]+,[0-9]+\]"/)) {
                s = substr($0, RSTART + 9, RLENGTH - 10); gsub(/[\[\]]/, " ", s); gsub(/,/, " ", s); print s; exit
            }
        }' <<<"$xml")
    [[ -n "$b" ]] || { log "'$1' not on screen"; return 1; }
    read -r x1 y1 x2 y2 <<<"$b"
    adb shell input tap $(((x1 + x2) / 2)) $(((y1 + y2) / 2))
}

acked() { cat "$WORK/journal.bin.ack" 2>/dev/null || echo 0; }
records=$(($(stat -c %s "$WORK/journal.bin") / 24))

# Stop the app before touching the peripheral: an app left connected from the
# previous run would reconnect to the restarted peripheral at once and
# acknowledge the whole journal, firing every fault trigger before the drain.
adb shell am force-stop "$PKG"

# The fault trigger reads the peripheral's acknowledged number, which persists
# across runs; restart the peripheral with it cleared so "half" means half of
# this run.
kill -TERM "$(cat "$WORK/peripheral.pid")" 2>/dev/null || true
while kill -0 "$(cat "$WORK/peripheral.pid")" 2>/dev/null; do sleep 0.2; done
rm -f "$WORK/journal.bin.ack"
"$REPO/tests/phone_bench.sh" --restart >/dev/null
sleep 2
verdicts_before=$(grep -cE "MATCH|MISMATCH|cannot verify" "$WORK/reports.log" 2>/dev/null || true)

# Fresh app state: force-stop clears the in-memory position, counters and SHA.
[[ "$(adb shell settings get global bluetooth_on | tr -d '\r')" == 1 ]] || adb shell cmd bluetooth_manager enable >/dev/null
unlock
adb shell am force-stop "$PKG"
adb logcat -c
# Settings and Start go in as launch extras (see MainActivity.kt): no screen taps.
case "${PRIORITY:-balanced}" in
    balanced | high) prio=${PRIORITY:-balanced} ;;
    "low power" | lowpower) prio=lowpower ;;
    *) log "unknown PRIORITY=$PRIORITY"; exit 2 ;;
esac
case "${PHY:-1M}" in
    1M | 2M) phy=${PHY:-1M} ;;
    *) log "unknown PHY=$PHY"; exit 2 ;;
esac
launch_app() {  # $1 = true: clear the app's stored records first
    adb shell am start -n "$PKG/.MainActivity" --es priority "$prio" --es phy "$phy" \
        --ei mtu "${MTU:-517}" --ez reset "$1" --ez autostart true >/dev/null
}
launch_app true
sleep 3
adb logcat -d -s flutter:I | grep -q "ackline: scanning" || { log "app did not start scanning"; exit 3; }
start_ack=$(acked)
log "$MODE: app started; journal $records records, peripheral ack $start_ack"
# A fresh drain starts from nothing acknowledged; anything else means a stale
# central fed the peripheral and the fault points would be meaningless.
(( start_ack == 0 )) || { log "peripheral ack is $start_ack before the drain (stale central?)"; exit 3; }

app_kill() {  # kill -9 of the app process (debuggable app: run-as), relaunch
    local pid
    pid=$(adb shell pidof "$PKG" | tr -d '\r')
    log "acked $(acked): kill -9 app (pid $pid), relaunch after 2 s"
    adb shell run-as "$PKG" kill -9 "$pid" 2>/dev/null || adb shell am force-stop "$PKG"
    sleep 2
    launch_app false
}

app_stop() {  # force-stop (as from the app switcher / settings), relaunch
    log "acked $(acked): force-stop app, relaunch after 2 s"
    adb shell am force-stop "$PKG"
    sleep 2
    launch_app false
}

phone_bt_off() {  # $1 = seconds
    log "acked $(acked): phone Bluetooth off for $1 s"
    adb shell cmd bluetooth_manager disable >/dev/null
    sleep "$1"
    adb shell cmd bluetooth_manager enable >/dev/null
    log "phone Bluetooth on"
}

peripheral_kill() {
    log "acked $(acked): kill -9 peripheral"
    kill -9 "$(cat "$WORK/peripheral.pid")"
    sleep "$RESTART_S"
    "$REPO/tests/phone_bench.sh" --restart
}

if [[ "$MODE" == random ]]; then
    # FAULTS_PER_RUN faults of random kinds at random points between 10 and
    # 90 % of the journal (reproducible with SEED).
    RANDOM=${SEED:-1}
    n=${FAULTS_PER_RUN:-4}
    points=()
    for ((i = 0; i < n; i++)); do points+=($((10 + RANDOM % 81))); done
    mapfile -t points < <(printf '%s\n' "${points[@]}" | sort -n)
    kinds=(bt_off bt_blip periph_kill app_kill app_stop)
    for pct in "${points[@]}"; do
        until (( $(acked) >= records * pct / 100 )); do sleep 0.5; done
        kind=${kinds[$((RANDOM % ${#kinds[@]}))]}
        case $kind in
            bt_off) phone_bt_off $((5 + RANDOM % 26)) ;;
            bt_blip) phone_bt_off 1 ;;
            periph_kill) peripheral_kill ;;
            app_kill) app_kill ;;
            app_stop) app_stop ;;
        esac
    done
elif [[ "$MODE" == multi ]]; then
    # Four faults in one drain: at 20/40/60/80 % of the journal, alternating
    # phone Bluetooth off (5-30 s) and kill -9 of the peripheral.
    RANDOM=${SEED:-1}
    for pct in 20 40 60 80; do
        until (( $(acked) >= records * pct / 100 )); do sleep 0.5; done
        if (( pct % 40 == 20 )); then
            phone_bt_off $((5 + RANDOM % 26))
        else
            peripheral_kill
        fi
    done
elif [[ "$MODE" != p2 ]]; then
    half=$((records / 2))
    until (( $(acked) >= half )); do sleep 0.5; done
    if [[ "$MODE" == p3 ]]; then
        log "acked $(acked): phone Bluetooth off for $OFF_S s"
        adb shell cmd bluetooth_manager disable >/dev/null
        sleep "$OFF_S"
        adb shell cmd bluetooth_manager enable >/dev/null
        log "phone Bluetooth on"
    else
        log "acked $(acked): kill -9 peripheral"
        kill -9 "$(cat "$WORK/peripheral.pid")"
        sleep "$RESTART_S"
        "$REPO/tests/phone_bench.sh" --restart
    fi
fi

deadline=$((SECONDS + ${RUN_TIMEOUT:-900}))
until (( $(grep -cE "MATCH|MISMATCH|cannot verify" "$WORK/reports.log" 2>/dev/null || true) > verdicts_before )); do
    if (( SECONDS > deadline )); then
        log "TIMEOUT: no report within ${RUN_TIMEOUT:-900} s"
        adb logcat -d -s flutter:I | grep "ackline:" | tail -15
        exit 4
    fi
    sleep 2
done
grep -B1 -E "MATCH|MISMATCH|cannot verify" "$WORK/reports.log" | tail -2
adb logcat -d -s flutter:I | grep "ackline:" | tail -12
grep -E "MATCH|MISMATCH|cannot verify" "$WORK/reports.log" | tail -1 | grep -q "^  MATCH"
