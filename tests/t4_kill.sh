#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# T4: the peripheral process is killed with SIGKILL in the middle of a
# 100 000-record transfer and started again after RESTART_S seconds with the
# same journal. Expected: journal and numbering recover, the client resumes
# by itself and the received file is byte-identical to the journal.
#
#   CENTRAL=user@host tests/t4_kill.sh
#
# Variables: see tests/lib.sh; RESTART_S (default 5).

source "$(dirname "$0")/lib.sh"
WORK=${WORK:-/tmp/ackline-t4}
RESTART_S=${RESTART_S:-5}
trap cleanup EXIT

prepare_journal
start_peripheral "$WORK/peripheral.log"
start_client

trigger=$((RECORDS * TRIGGER_PCT / 100))
wait_acked "$trigger" 900
log "acked $(acked) >= $trigger: kill -9 peripheral (pid $PERIPHERAL_PID)"
kill -9 "$PERIPHERAL_PID"
wait "$PERIPHERAL_PID" 2>/dev/null || true
echo "=== kill -9 at $(date +%H:%M:%S.%3N)" >>"$WORK/peripheral.log"
sleep "$RESTART_S"
start_peripheral "$WORK/peripheral.log"
log "peripheral restarted (pid $PERIPHERAL_PID)"

wait_client_exit 1200
cleanup
echo "--- peripheral log (without progress lines)"
grep -v "streaming:" "$WORK/peripheral.log"
collect_and_verify
