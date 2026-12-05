#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Window stalls and ACK latency of one download, from a btmon capture taken on
the peripheral host (btmon -w FILE).

    tools/hci_window_stats.py CAPTURE W [TARGET_SEQ]

Times are HCI times on the peripheral host:
  sent    a Journal Data notification counts as sent when the controller
          reports its last HCI packet completed (Number of Completed Packets),
          i.e. transmitted and acknowledged on the link layer;
  ACK     when the phone's ACK write arrives over HCI.

For every ACK that found the window full (records handed to the controller
minus records acknowledged >= W):
  ACK wait   ACK arrival - sent time of the last record handed over;
  idle       next notification handed to the controller - sent time of the
             last one, when positive: the transmitter had nothing to send.
A stall is an ACK with idle > 0. Also printed: the connection interval(s),
the ATT MTU, the LL data length and notifications per connection event.
Prints one JSON object.
"""
import json
import struct
import sys
from collections import deque, Counter
from statistics import median

OP_CMD, OP_EVT, OP_ACL_TX, OP_ACL_RX = 2, 3, 4, 5
ATT_CID = 4
REC = 24


def records(path):
    with open(path, 'rb') as f:
        hdr = f.read(16)
        if hdr[:8] != b'btsnoop\0':
            raise SystemExit('not a btsnoop file')
        while True:
            h = f.read(24)
            if len(h) < 24:
                return
            _orig, incl, flags, _drops, ts = struct.unpack('>IIIIq', h)
            data = f.read(incl)
            yield ts / 1e6, flags & 0xFFFF, data


def main():
    path, window = sys.argv[1], int(sys.argv[2])
    target = int(sys.argv[3]) if len(sys.argv) > 3 else None

    tx_frag = {}          # handle -> deque of (index into notes or None)
    reasm = {}            # (dir, handle) -> [time, bytearray, expected]
    notes = []            # [submit_t, first_seq, n, done_t, handle]
    acks = []             # (t, seq)
    start_t = None
    intervals = []        # (t, ms)
    mtus = []
    ll_len = []
    completions = []      # (t, count) for the data connection
    att_notify_handles = Counter()
    pending_last_frag = {}  # handle -> index of the note whose last fragment is queued

    def on_att(direction, t, handle, pdu):
        nonlocal start_t
        op = pdu[0]
        if direction == 'tx' and op == 0x1B and len(pdu) >= 3:
            ah = struct.unpack_from('<H', pdu, 1)[0]
            val = pdu[3:]
            att_notify_handles[ah] += 1
            return ('notify', ah, val)
        if direction == 'rx' and op in (0x12, 0x52) and len(pdu) >= 8:
            val = pdu[3:]
            if val[0] == 0x02 and len(val) == 5:
                acks.append((t, struct.unpack_from('<I', val, 1)[0]))
            elif val[0] == 0x01 and len(val) == 5 and struct.unpack_from('<I', val, 1)[0] == 1:
                start_t = t  # the fresh download (START 1); a leftover session is ignored
        if op in (0x02, 0x03) and len(pdu) >= 3:
            mtus.append(struct.unpack_from('<H', pdu, 1)[0])
        return None

    for t, op, d in records(path):
        if op == OP_EVT and len(d) >= 2:
            code = d[0]
            p = d[2:]
            if code == 0x13:
                nh = p[0]
                for i in range(nh):
                    h, cnt = struct.unpack_from('<HH', p, 1 + 4 * i)
                    q = tx_frag.get(h)
                    completions.append((t, h, cnt))
                    for _ in range(cnt):
                        if q:
                            idx = q.popleft()
                            if idx is not None:
                                notes[idx][3] = t
            elif code == 0x3E:
                sub = p[0]
                if sub == 0x01 and p[1] == 0:
                    intervals.append((t, struct.unpack_from('<H', p, 12)[0] * 1.25))
                elif sub == 0x0A and p[1] == 0:
                    intervals.append((t, struct.unpack_from('<H', p, 24)[0] * 1.25))
                elif sub == 0x03 and p[1] == 0:
                    intervals.append((t, struct.unpack_from('<H', p, 4)[0] * 1.25))
                elif sub == 0x07:
                    ll_len.append(struct.unpack_from('<HHHH', p, 3))
        elif op in (OP_ACL_TX, OP_ACL_RX) and len(d) >= 4:
            hf, dlen = struct.unpack_from('<HH', d, 0)
            h, pb = hf & 0x0FFF, (hf >> 12) & 3
            payload = d[4:4 + dlen]
            direction = 'tx' if op == OP_ACL_TX else 'rx'
            key = (direction, h)
            if direction == 'tx':
                tx_frag.setdefault(h, deque()).append(None)
            if pb in (0, 2):
                if len(payload) < 4:
                    continue
                l2len, _cid = struct.unpack_from('<HH', payload, 0)
                reasm[key] = [t, bytearray(payload), l2len + 4]
            elif key in reasm:
                reasm[key][1] += payload
            else:
                continue
            first_t, buf, need = reasm[key]
            if len(buf) < need:
                continue
            del reasm[key]
            cid = struct.unpack_from('<H', buf, 2)[0]
            if cid != ATT_CID:
                continue
            res = on_att(direction, first_t, h, bytes(buf[4:need]))
            if res and res[0] == 'notify':
                _, ah, val = res
                if len(val) >= REC and len(val) % REC == 0:
                    notes.append([first_t, struct.unpack_from('<I', val, 0)[0], len(val) // REC,
                                  None, h, ah])
                    tx_frag[h][-1] = len(notes) - 1  # completion of the last fragment

    # Journal Data is the notify handle carrying the most 24-byte-multiple values.
    jh = Counter(n[5] for n in notes).most_common(1)[0][0]
    notes = [n for n in notes if n[5] == jh and (start_t is None or n[0] >= start_t)]
    notes.sort(key=lambda n: n[0])
    if target is None:
        target = max(n[1] + n[2] - 1 for n in notes)
    end_t = next((t for t, s in acks if t >= start_t and s >= target), None)
    acks_d = [(t, s) for t, s in acks if start_t <= t <= (end_t or 1e18)]

    # Per ACK: was the window full? Walk notes and acks in time order.
    waits, idles, ackw_all = [], [], []
    acked = 0
    ni = 0
    submitted_last = 0
    last_note = None
    by_last = {}
    for n in notes:
        by_last[n[1] + n[2] - 1] = n
    sorted_lasts = sorted(by_last)
    import bisect
    for t, s in acks_d:
        while ni < len(notes) and notes[ni][0] <= t:
            submitted_last = max(submitted_last, notes[ni][1] + notes[ni][2] - 1)
            last_note = notes[ni]
            ni += 1
        # ACK latency of the acknowledged record: its notification's sent time.
        k = bisect.bisect_left(sorted_lasts, s)
        if k < len(sorted_lasts):
            nn = by_last[sorted_lasts[k]]
            if nn[3] is not None and nn[1] <= s:
                ackw_all.append((t - nn[3]) * 1000)
        if last_note is not None and submitted_last - acked >= window and s > acked:
            done = last_note[3]
            nxt = notes[ni][0] if ni < len(notes) else None
            if done is not None:
                waits.append((t - done) * 1000)
                if nxt is not None:
                    gap = (nxt - done) * 1000
                    if gap > 0:
                        idles.append(gap)
        acked = max(acked, s)

    dur = (end_t - start_t) if (end_t and start_t) else None
    ivals = sorted({round(ms, 2) for _, ms in intervals})
    drain_iv = [ms for tt, ms in intervals if start_t and tt <= (end_t or 1e18)]
    iv = drain_iv[-1] if drain_iv else None
    nd = [n for n in notes if end_t is None or n[0] <= end_t]
    busy = [c for tt, h, c in completions if start_t <= tt <= (end_t or 1e18)]

    def stats(v):
        if not v:
            return None
        return {'n': len(v), 'min': round(min(v), 1), 'median': round(median(v), 1),
                'max': round(max(v), 1), 'sum_s': round(sum(v) / 1000, 3)}

    out = {
        'capture': path, 'window': window, 'target_seq': target,
        'drain_s': round(dur, 3) if dur else None,
        'kBps': round((target * REC) / 1000 / dur, 2) if dur else None,
        'att_mtu_exchanged': mtus,
        'interval_ms_during_drain': iv, 'intervals_seen_ms': ivals,
        'll_data_length': ll_len[-1] if ll_len else None,
        'notifications': len(nd),
        'records_per_notification': round(sum(n[2] for n in nd) / len(nd), 2) if nd else None,
        'notifications_per_event_mean': round(len(nd) / (dur * 1000 / iv), 2) if (dur and iv) else None,
        'completed_per_event_median_max': [median(busy), max(busy)] if busy else None,
        'acks': len(acks_d),
        'window_full_acks': len(waits),
        'ack_wait_ms': stats(waits),
        'stalls_idle_ms': stats(idles),
        'ack_latency_all_ms': stats(ackw_all),
    }
    print(json.dumps(out))


if __name__ == '__main__':
    main()
