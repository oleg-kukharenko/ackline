#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# V6, hard part (docs/test-bench.md): immediate reboot of the SK-TDA4VM through
# SysRq (no sync, like a power cut of the CPU) while the chain runs, REBOOTS
# times. can-host and the agent start at boot (ackline-can-host / ackline-agent
# units, journal /var/lib/ackline/j.bin). The reboot is triggered over the UART
# console, which works whatever the radio load; results are fetched over the
# board's Wi-Fi at the end, with BLE quiet.
#
#   tests/ti_v6_hard.sh
#
# Per reboot: time from the trigger to "data fresh" on the phone; the phone's
# next expected record versus the board's journal after recovery (a journal
# that ends before what the phone already holds means record numbers that
# will be issued twice).
set -euo pipefail
REPO=$(cd "$(dirname "$0")/.." && pwd)
: "${BOARD:?set BOARD=user@host of the SK-TDA4VM board}"
: "${SIM_HOST:?set SIM_HOST=user@host of the Raspberry Pi bus simulator}"
BOARD_SSH_OPTS=${BOARD_SSH_OPTS:-}
OUT=${OUT:-$REPO/build/ti-stand/$(date +%F)}
REBOOTS=${REBOOTS:-5}
RUN_S=${RUN_S:-45}
PKG=io.github.olegkukharenko.ackline
# Serial console of the board: a FIFO whose lines are written to the UART (any
# serial logger that reads a FIFO works, e.g. a small pyserial or socat bridge).
CONSOLE_IN=${CONSOLE_IN:?set CONSOLE_IN=path of the FIFO feeding the board UART}
export PATH="${ANDROID_HOME:-$HOME/android-sdk}/platform-tools:$PATH"
TW() { ssh -o BatchMode=yes -o ConnectTimeout=10 $BOARD_SSH_OPTS "$BOARD" "$@"; }
P() { ssh -o BatchMode=yes "$SIM_HOST" "$@"; }
log() { printf '%s %s\n' "$(date +%H:%M:%S.%3N)" "$*"; }
uart() { printf '%s\n' "$1" > "$CONSOLE_IN"; sleep "${2:-2}"; }

D=$OUT/v6_hard
rm -rf "$D"
mkdir -p "$D"
LOGCAT=$D/logcat.txt

# Raw phone time (NTP-synced like this laptop, which sets t0). No correction by
# the time anchor: right after a reboot the board's clock is wrong until NTP,
# so the anchor offset would be off by minutes.
app_log() {  # "<epoch ms on the phone clock> <text>"
    grep "ackline:" "$LOGCAT" | awk '{ split($1, t, "."); sub(/^.*ackline: /, ""); printf "%d %s\n", t[1] * 1000 + t[2], $0 }' || true
}
# The board's Wi-Fi may be down after BLE load (Intel 8265 coexistence):
# restore it through the UART console, then wait for ssh.
board_reachable() {
    local n
    for n in $(seq 12); do
        TW true 2> /dev/null && return 0
        uart "" 1; uart "root" 3
        uart "wpa_cli -i wlp1s0 bssid_ignore clear; wpa_cli -i wlp1s0 enable_network 0; wpa_cli -i wlp1s0 reassociate" 10
    done
    return 1
}
wait_after() {  # wait_after T_MS REGEX TIMEOUT_S -> prints the line time or "none"
    local deadline=$((SECONDS + $3)) t
    while ((SECONDS < deadline)); do
        t=$(app_log | awk -v a="$1" -v re="$2" '$1 > a && $0 ~ re { print $1; exit }')
        [[ -n "$t" ]] && { echo "$t"; return; }
        sleep 2
    done
    echo none
}

P 'for c in "std on" "dm1 on" "unmute"; do echo "$c" > ackline-sim/ecu-sim.ctl; done; for c in "bus restore" "undrop 0CF00400" "engine on"; do echo "$c" > ackline-sim/bus-gen.ctl; done'
TW 'systemctl is-active ackline-can-host ackline-agent' | tr '\n' ' '
AGENT_LOG_FROM=$(( $(TW 'wc -l < /var/lib/ackline/agent.log') + 1 ))  # only this run's lines
echo
adb shell input keyevent KEYCODE_WAKEUP > /dev/null; sleep 1; adb shell wm dismiss-keyguard > /dev/null
adb shell am force-stop "$PKG"; adb logcat -c
adb logcat -v epoch -s flutter:I > "$LOGCAT" 2> /dev/null &
LCPID=$!
trap 'kill $LCPID 2> /dev/null || true' EXIT
adb shell am start -n "$PKG/.MainActivity" --ez reset true --ez autostart true > /dev/null
[[ $(wait_after 0 "-> data fresh" 120) != none ]] || { log "the app never got fresh data"; exit 1; }
uart ""            # wake the console
uart "root" 3      # log in if it shows the login prompt (harmless otherwise)

: > "$D/reboots.txt"
for i in $(seq "$REBOOTS"); do
    sleep "$RUN_S"
    t0=$(date +%s%3N)
    uart "echo b > /proc/sysrq-trigger" 1
    log "reboot $i triggered"
    lost=$(wait_after "$t0" "-> link lost" 30)
    fresh=$(wait_after "$t0" "-> data fresh" 240)
    start_line=$(app_log | awk -v a="$t0" '$1 > a && / START [0-9]+ \(journal/ { print; exit }')
    echo "$i t0=$t0 link_lost_ms=$([[ $lost == none ]] && echo none || echo $((lost - t0))) fresh_ms=$([[ $fresh == none ]] && echo none || echo $((fresh - t0))) $(sed -E 's/^[0-9]+ //' <<< "${start_line:-no START}")" >> "$D/reboots.txt"
    log "$(tail -1 "$D/reboots.txt")"
    uart "" 1; uart "root" 3   # the console is back at the login prompt after a reboot
done
sleep 20
app_log > "$D/app.log"
adb shell am force-stop "$PKG"
kill $LCPID 2> /dev/null || true
sleep 3
board_reachable || { log "the board is not reachable over Wi-Fi"; exit 1; }
TW "tail -n +$AGENT_LOG_FROM /var/lib/ackline/agent.log" > "$D/agent.log"
TW 'cat /var/lib/ackline/can-host.log' > "$D/can-host.log"
TW 'cat /var/lib/ackline/j.bin' > "$D/journal.bin"
TW 'cat /var/lib/ackline/j.bin.ack' > "$D/ack.txt" 2> /dev/null || true

# Agent starts: records found on disk and the acknowledged number restored
grep -aE "valid records|acknowledged seq|lowered|truncat|recover" "$D/agent.log" > "$D/agent_starts.txt" || true
# "records lost" placeholders: the disk lost numbers the phone already held
grep -a "past the journal end" "$D/agent.log" > "$D/records_lost.txt" || echo "none" > "$D/records_lost.txt"
# Phone: did a START ever point past the end of the journal it was sent to?
awk '{ for (i = 1; i <= NF; i++) if ($i == "START") { n = $(i + 1); split($(i + 3), j, "[.][.]"); last = j[2] + 0; if (n - 1 > last) { over++; printf "phone expects %d, journal ends at %d (%d records the phone holds are not on disk)\n", n, last, n - 1 - last } } }
     END { if (!over) print "no START beyond the end of the journal" }' "$D/reboots.txt" > "$D/divergence.txt"
(cd "$D" && sha256sum reboots.txt app.log agent.log journal.bin > SHA256SUMS)
log "V6-hard: $(tr '\n' ';' < "$D/reboots.txt")"
log "V6-hard: $(tr '\n' ';' < "$D/divergence.txt")"
log "V6-hard: records lost: $(tr '\n' ';' < "$D/records_lost.txt")"
