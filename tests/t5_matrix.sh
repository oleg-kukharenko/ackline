#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# T5: throughput of a journal drain over a matrix of ATT MTU, connection
# interval and PHY. Runs on the peripheral host and drives the central over ssh.
#
#   CENTRAL=user@central tests/t5_matrix.sh
#
# Variables (defaults in brackets):
#   CENTRAL     ssh destination of the central (required)
#   REMOTE_DIR  repository on the central [ackline]
#   RECORDS     journal size [20000]
#   MTUS        ATT MTU values set on the central via ExchangeMTU [517 247 185]
#   INTERVALS   connection intervals, 1.25 ms units [6 12 24] (7.5, 15, 30 ms)
#   PHYS        1 = LE 1M, 2 = LE 2M [1 2]
#   WINDOW      peripheral send window [512]
#   WORK        local output directory [/tmp/ackline-t5]
#
# The central's /etc/bluetooth/main.conf gets an ExchangeMTU line under
# [GATT] per MTU value; the original file is restored at the end.
# Actual MTU, interval, PHY and data length are taken from the central's btmon
# capture, not from the requested values. Output: $WORK/t5.csv and t5.md.

set -euo pipefail
: "${CENTRAL:?set CENTRAL=user@host of the central machine}"
REMOTE_DIR=${REMOTE_DIR:-ackline}
RECORDS=${RECORDS:-20000}
MTUS=${MTUS:-"517 247 185"}
INTERVALS=${INTERVALS:-"6 12 24"}
PHYS=${PHYS:-"1 2"}
WINDOW=${WINDOW:-512}
WORK=${WORK:-/tmp/ackline-t5}
REPO=$(cd "$(dirname "$0")/.." && pwd)
PERIPHERAL="$REPO/build/ackline-peripheral"
REMOTE_RUN=/tmp/ackline-t5-run
PERIPHERAL_PID=

log() { printf '%s %s\n' "$(date +%H:%M:%S)" "$*"; }
remote() { ssh -o BatchMode=yes "$CENTRAL" "$@"; }

set_central_mtu() {  # $1 = MTU, or "restore"
    if [[ "$1" == restore ]]; then
        remote "sudo -n cp -p /etc/bluetooth/main.conf.t5-orig /etc/bluetooth/main.conf && sudo -n rm -f /etc/bluetooth/main.conf.t5-orig"
    else
        remote "[ -f /etc/bluetooth/main.conf.t5-orig ] || sudo -n cp -p /etc/bluetooth/main.conf /etc/bluetooth/main.conf.t5-orig
                sudo -n sed -i '/^ExchangeMTU *=/d; s/^\[GATT\]\$/[GATT]\nExchangeMTU = $1/' /etc/bluetooth/main.conf"
    fi
    remote "sudo -n systemctl restart bluetooth"
    sleep 4
}

cleanup() {
    if [[ -n "$PERIPHERAL_PID" ]] && kill -0 "$PERIPHERAL_PID" 2>/dev/null; then
        kill -TERM "$PERIPHERAL_PID"; wait "$PERIPHERAL_PID" 2>/dev/null || true
    fi
    remote "pkill -x ackline-client; sudo -n pkill -x btmon" >/dev/null 2>&1 || true
    if remote "[ -f /etc/bluetooth/main.conf.t5-orig ]"; then
        set_central_mtu restore
        log "central main.conf restored"
    fi
}
trap cleanup EXIT

# actual_params SNOOP_TEXT -> "mtu interval_ms phy data_len"
actual_params() {
    awk '
        /(Client|Server) RX MTU:/ { v = $NF + 0; if (mtu == "" || v < mtu) mtu = v }
        /Connection interval:/    { iv = $3 }
        /TX PHY: LE/              { phy = $4 }
        /Max TX octets:/          { dl = $NF }
        END { printf "%s %s %s %s\n", mtu ? mtu : "?", iv ? iv : "?", phy ? phy : "1M", dl ? dl : "27" }
    ' "$1"
}

rm -rf "$WORK"; mkdir -p "$WORK"
JOURNAL="$WORK/journal.bin"
"$PERIPHERAL" -j "$JOURNAL" --prefill "$RECORDS" >/dev/null 2>&1
"$PERIPHERAL" -j "$JOURNAL" -r 0 -w "$WINDOW" > "$WORK/peripheral.log" 2>&1 &
PERIPHERAL_PID=$!
sleep 2
log "peripheral: $RECORDS records, W=$WINDOW"

CSV="$WORK/t5.csv"
echo "req_mtu,req_interval_ms,req_phy,mtu,interval_ms,phy,data_len,window,records,seconds,kB_s,records_s,gaps,duplicates,identical" > "$CSV"

for mtu in $MTUS; do
    set_central_mtu "$mtu"
    log "central ExchangeMTU = $mtu"
    for phy in $PHYS; do
        for iv in $INTERVALS; do
            req_ms=$(awk -v u="$iv" 'BEGIN { printf "%g", u * 1.25 }')
            log "run: MTU $mtu, interval $req_ms ms, PHY ${phy}M"
            remote "PERIPHERAL_ADDR=$(hcitool dev | awk 'NR == 2 {print $2}') $REMOTE_DIR/tests/central_session.sh $iv $phy $REMOTE_RUN" \
                > "$WORK/session.out" 2>&1 || true
            tag="mtu${mtu}_iv${iv}_phy${phy}"
            mkdir -p "$WORK/$tag"
            for f in rx.bin client.log central.btsnoop; do
                scp -q "$CENTRAL:$REMOTE_RUN/$f" "$WORK/$tag/" || true
            done
            btmon -r "$WORK/$tag/central.btsnoop" > "$WORK/$tag/central.txt" 2>/dev/null || true
            read -r a_mtu a_iv a_phy a_dl < <(actual_params "$WORK/$tag/central.txt")
            res=$(grep -h "^RESULT" "$WORK/$tag/client.log" || true)
            get() { sed -n "s/.* $1=\([^ ]*\).*/\1/p" <<<"$res"; }
            identical=no
            cmp -s "$JOURNAL" "$WORK/$tag/rx.bin" && identical=yes
            echo "$mtu,$req_ms,${phy}M,$a_mtu,$a_iv,$a_phy,$a_dl,$WINDOW,$(get records),$(get seconds),$(get kB_s),$(get records_s),$(get gaps),$(get duplicates),$identical" >> "$CSV"
            log "  actual MTU $a_mtu, interval $a_iv ms, PHY $a_phy, DL $a_dl -> $(get kB_s) kB/s, identical=$identical"
        done
    done
done

{
    echo "| MTU req | Interval req, ms | PHY req | MTU | Interval, ms | PHY | Data length | W | kB/s | records/s | Time, s | Gaps | Dups | File = journal |"
    echo "| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |"
    tail -n +2 "$CSV" | awk -F, '{ printf "| %s | %s | %s | %s | %s | %s | %s | %s | %s | %s | %s | %s | %s | %s |\n", $1, $2, $3, $4, $5, $6, $7, $8, $11, $12, $10, $13, $14, $15 }'
} > "$WORK/t5.md"
cat "$WORK/t5.md"
