#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# T3: the central's Bluetooth adapter is powered off for OFF_S seconds in the
# middle of a 100 000-record transfer. Expected: the client reconnects by
# itself and the received file is byte-identical to the journal.
#
#   CENTRAL=user@host tests/t3_link_drop.sh
#
# Variables: see tests/lib.sh; OFF_S (default 30).

source "$(dirname "$0")/lib.sh"
WORK=${WORK:-/tmp/ackline-t3}
OFF_S=${OFF_S:-30}
trap cleanup EXIT

prepare_journal
start_peripheral "$WORK/peripheral.log"
start_client

trigger=$((RECORDS * TRIGGER_PCT / 100))
wait_acked "$trigger" 900
log "acked $(acked) >= $trigger: powering the central's adapter off for $OFF_S s"
remote "sudo -n btmgmt power off" >/dev/null
sleep "$OFF_S"
remote "sudo -n btmgmt power on" >/dev/null
log "central adapter powered on"

wait_client_exit 1200
cleanup
echo "--- peripheral log (without progress lines)"
grep -v "streaming:" "$WORK/peripheral.log"
collect_and_verify
