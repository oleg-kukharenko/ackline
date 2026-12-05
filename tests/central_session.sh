#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# One T5 measurement, run ON THE CENTRAL (copied there with the repository).
#
#   central_session.sh INTERVAL_UNITS PHY RUN_DIR
#
# INTERVAL_UNITS  connection interval in 1.25 ms units (6 = 7.5 ms), 0 = leave as is
# PHY             1 or 2 (LE 1M / LE 2M)
# RUN_DIR         directory for rx.bin, client.log, central.btsnoop
#
# Starts btmon, runs ackline-client --drain with a settle pause, and during the
# pause asks the controller for the interval (HCI LE Connection Update) and
# PHY (HCI LE Set PHY). What the link actually used is read from btmon later.
# Needs passwordless sudo for btmon and hcitool.

set -euo pipefail
INTERVAL=$1
PHY=$2
RUN=$3
PERIPHERAL_ADDR=${PERIPHERAL_ADDR:-}   # optional; default: first LE connection
SETTLE=${SETTLE:-4}
REPO=$(cd "$(dirname "$0")/.." && pwd)

sudo -n pkill -x btmon || true
sudo -n rm -rf "$RUN"
mkdir -p "$RUN"
sudo -n sh -c "nohup btmon -w '$RUN/central.btsnoop' >/dev/null 2>&1 &"
sleep 1

nohup "$REPO/build/ackline-client" --drain --settle "$SETTLE" -o "$RUN/rx.bin" \
    > "$RUN/client.log" 2>&1 < /dev/null &
client=$!

# Wait for the LE connection handle (decimal in `hcitool con`). While the
# connection is being set up the kernel shows a placeholder handle above the
# HCI maximum 0x0EFF (e.g. 3840 = 0x0F00); only a real one is usable.
handle=
for _ in $(seq 120); do
    handle=$(hcitool con | awk -v a="$PERIPHERAL_ADDR" \
        '/ LE / && (a == "" || index($0, a)) {for (i = 1; i <= NF; i++) if ($i == "handle" && $(i + 1) <= 3839) {print $(i + 1); exit}}')
    [[ -n "$handle" ]] && break
    sleep 0.25
done
if [[ -z "$handle" ]]; then
    echo "no LE connection appeared" >&2
else
    lo=$(printf '%02x' $((handle & 255)))
    hi=$(printf '%02x' $((handle >> 8)))
    sleep 1
    if (( INTERVAL > 0 )); then
        iv=$(printf '%02x %02x' $((INTERVAL & 255)) $((INTERVAL >> 8)))
        # min, max interval; latency 0; supervision timeout 2 s; CE length 0
        sudo -n hcitool cmd 0x08 0x0013 "$lo" "$hi" $iv $iv 00 00 c8 00 00 00 00 00 >/dev/null
    fi
    if [[ "$PHY" == 2 ]]; then
        sudo -n hcitool cmd 0x08 0x0032 "$lo" "$hi" 00 02 02 00 00 >/dev/null
    fi
fi

wait "$client" || true
sleep 1
sudo -n pkill -x btmon || true
sleep 0.5
sudo -n chmod a+r "$RUN/central.btsnoop"
grep -E "^RESULT|^SESSIONS" "$RUN/client.log" || true
