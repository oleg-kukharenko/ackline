# Protocol

How the in-cab device (BLE peripheral) hands its journal and its live state to
the driver's phone (BLE central). All multi-byte fields are little-endian.
Code: `proto/journal_proto.{h,cpp}` (C++) and `app/lib/protocol.dart` (an
independent Dart implementation of this document).

## Requirements it is built for

- Every journal record reaches the phone exactly once, in order, whatever
  breaks: radio, peripheral process, phone app, power.
- The phone tells "engine off", "bus not visible" and "link lost" apart within
  5 s, also while a long download is running.
- The peripheral cannot choose the link parameters; the protocol works with
  whatever MTU, connection interval and PHY the phone negotiates.

## GATT service

| Item | UUID | Properties |
| --- | --- | --- |
| Service | `7c480000-4605-4808-8f71-c12dd631d5e8` | primary |
| Journal Data | `7c480001-4605-4808-8f71-c12dd631d5e8` | notify (via `AcquireNotify`) |
| Control | `7c480002-4605-4808-8f71-c12dd631d5e8` | write with response |
| Status | `7c480003-4605-4808-8f71-c12dd631d5e8` | read, notify (heartbeat) |
| Live Data | `7c480004-4605-4808-8f71-c12dd631d5e8` | notify |

The advertising packet carries the flags and the 128-bit service UUID
(21 bytes). The local name `ACKLINE` does not fit and goes in the scan
response, so centrals should scan by service UUID, not by name. An advertising
interval of 100 ms is recommended: with the 1.28 s default a phone took 5–27 s
to rediscover the peripheral after a disconnect, with 100 ms 0.7–2.2 s.

Journal Data exports the `NotifyAcquired` property; its presence makes
bluetoothd call `AcquireNotify` instead of `StartNotify`. The peripheral
answers with one end of an `AF_UNIX`/`SOCK_SEQPACKET` socket pair, and every
packet written to it becomes one notification.

## Journal record — 24 bytes

| Offset | Size | Field |
| --- | --- | --- |
| 0 | 4 | `seq`: starts at 1, strictly increasing over all record types, survives restarts; 0 marks a Live Data copy |
| 4 | 6 | bits 47–44: DLC (frames, 0–8; other types 0); bits 43–0: creation time, ms since the Unix epoch |
| 10 | 4 | bits 31–29: record type; bits 28–0: 29-bit CAN identifier (frames) or event code |
| 14 | 8 | frame payload (bytes beyond the DLC are 0xFF) or event data |
| 22 | 2 | CRC-16/CCITT-FALSE over bytes 0–21 (polynomial 0x1021, init 0xFFFF, no reflection, no final XOR; `"123456789"` → 0x29B1) |

| Type | Record | `data` |
| --- | --- | --- |
| 0 | CAN frame; the identifier keeps priority, PGN and source address | frame payload |
| 1 | device event, code in `id` bits 28–0 | per event |
| 2 | time anchor, written on the client's TIME_ANCHOR command | client time, ms since the epoch (6 bytes), 2 reserved |
| 3–7 | reserved | — |

| Event code | Event | `data` |
| --- | --- | --- |
| 1 | process start | start counter (4) |
| 2 | bus went silent | age of the last frame, ms (4); cause (1): 1 after engine stop, 2 abrupt, 0 unknown |
| 3 | bus resumed | silence duration, ms (4) |
| 4 | journal recovered after a crash | bytes of torn tail dropped (4) |
| 5 | engine stopped | last non-zero raw engine speed, SPN 190 (2) |
| 6 | engine started | stop duration, ms (4) |
| 7 | request window open (source `unix:`) | requested PGN (4); destination address (1) |
| 8 | request window closed | frames the device sent in the window (4); result (1): 2 ok, 3 NACK, 4 no response, 5 broken, 6 aborted, 7 sequence error |
| 9 | messages lost in the source queue | count (4) |
| 10 | incomplete multi-packet (BAM) session | PGN (4); source address (1) |
| 11 | records lost (placeholder) | first lost seq (4); count (4) |

The DLC matters for frames shorter than 8 bytes: a 3-byte Request (PGN 59904)
is otherwise indistinguishable from an 8-byte frame ending in FF FF FF. 44 bits
of milliseconds last until the year 2527.

One notification carries as many whole records as fit into ATT MTU − 3 bytes;
a record is never split. MTU 185 → 7, 247 → 10, 517 → 21 records.

## Control — write with response

| Opcode | Command | Parameter | Length |
| --- | --- | --- | --- |
| 0x01 | START | first record wanted (4) | 5 |
| 0x02 | ACK | last record received in order, cumulative (4) | 5 |
| 0x03 | STOP | 0 (4) | 5 |
| 0x04 | TIME_ANCHOR | client time, ms since the epoch (6); the peripheral journals a type-2 record | 7 |

| Rejected write | D-Bus error on the peripheral | ATT error on air |
| --- | --- | --- |
| wrong length for the opcode | `org.bluez.Error.InvalidValueLength` | 0x0D Invalid Attribute Value Length |
| unknown opcode, invalid seq | `org.bluez.Error.Failed` | 0x80 (application error) |

## Download and resume

1. The client subscribes to Journal Data (`AcquireNotify`), Status and Live
   Data, sends TIME_ANCHOR, then START with the record after the last one it
   holds (`1` for an empty store).
2. The peripheral streams records from that number, never more than the send
   window W past the last ACK (default W = 256).
3. The client acknowledges every N records or every T ms, whichever comes
   first, with at most one ACK in flight (defaults N = 128, capped at W/2;
   T = 200 ms).
4. A gap or a CRC error makes the client send START from the expected record;
   data ahead of it is discarded until the restart arrives.
5. After any disconnect the client reconnects and sends START from its next
   record. **The client's START is the source of truth for resume**; the
   peripheral's stored acknowledgement (`PATH.ack`) is informational.

The window bounds latency, not memory: notifications and write responses share
one queue, so an ACK, a Status notification and any fresh record wait behind
up to W queued records. W = 256 keeps the heartbeat gap near its 0.5 s period
on the measured links; W = 4096 stretched it to 7.5–8.2 s.

## Durability on the peripheral

- The journal is an append-only file of 24-byte records; record N sits at
  offset (N − 1) × 24. On start-up the whole file is scanned; everything from
  the first record with a bad CRC, an out-of-order seq or an incomplete tail is
  cut with `ftruncate`, and numbering continues after the last valid record.
- With `--sync-ms 100` (default) the peripheral calls `fdatasync` every 100 ms
  and **streams only synced records**. A power cut can lose up to 100 ms of
  records, but never a record the phone already holds, so numbers are never
  issued twice.
- Safety net: if an acknowledged number is beyond the journal end at start-up,
  the gap is filled with event-11 placeholders and numbering continues after
  them.
- The acknowledged number lives in `PATH.ack`, replaced atomically (temp file,
  `fsync`, `rename`, `fsync` of the directory), at most once a second, on
  disconnect and on SIGTERM.

## Status — 31 bytes (read, notify)

| Offset | Size | Field |
| --- | --- | --- |
| 0 | 4 | first record in the journal (always 1, no rotation) |
| 4 | 4 | last record available to the client (with `--sync-ms`: last synced) |
| 8 | 4 | last acknowledged record |
| 12 | 2 | send window W, records |
| 14 | 2 | ATT MTU of the current connection (0 if unknown) |
| 16 | 4 | records retransmitted since start-up |
| 20 | 1 | flags: 0x01 MTU too small, 0x02 a client holds the data socket |
| 21 | 4 | `frame_age_ms`: time since the last frame; 0xFFFFFFFF if none since start-up |
| 25 | 1 | `bus_state`: 0 no frames since start-up, 1 active, 2 silent |
| 26 | 1 | `engine_state` from the last EEC1 (PGN 61444): 0 unknown (no EEC1 yet, or speed raw ≥ 0xFE00), 1 running, 2 stopped |
| 27 | 4 | `uptime_s`: seconds since the peripheral process started |

**Heartbeat:** while a client is subscribed, Status is notified every 500 ms
and at once when `bus_state` or `engine_state` changes. A 31-byte notification
needs ATT MTU ≥ 34, so 34 is the minimum MTU for streaming; below it flag 0x01
is set and no records are sent.

## Live Data

Copies of fresh frames with `seq` = 0: at most 8 identifiers, at most one
record per identifier per second (`-i`). They are not acknowledged and never
resent. Without them the freshest frame a phone holds during a 4-minute
download is 4 minutes old, because new records queue behind the backlog.

- **Peripheral:** identifiers from `-L`, otherwise learned automatically: only
  broadcast (PDU2) messages seen 3 times in a row at most 2 s apart. Answers to
  requests and transport-protocol frames are never taken.
- **Client:** identifiers from `-L`, otherwise learned in the first 3 s. If
  `uptime_s` in Status goes down (the peripheral restarted), the list is
  learned again; on an ordinary reconnect it is kept, so a signal lost during
  the outage is still noticed.

## Client states

The client (C++ `src/client/heartbeat.*`, Dart `app/lib/heartbeat.dart`)
re-evaluates one state every 20 ms and logs every change as
`state: A -> B (reason)`:

| State | Condition |
| --- | --- |
| `waiting` | before the first Status |
| `link lost` | no notification of any kind (data, Status, Live Data) for 2 s, or disconnected |
| `engine off, bus active` / `engine off, bus silent N s ago` | from `engine_state` and the frame age; last known value |
| `bus not visible` | frame age ≥ 3.5 s |
| `signal missing` | a live identifier older than 3.5 s, or the engine state unknown |
| `data fresh` | everything else |

Frame age = Status `frame_age_ms` + time since that Status arrived.

**Link liveness comes from the heartbeat, not from the stack:** Android keeps
the link open when the peripheral process dies. "Link lost" is shown after 2 s
of silence; the link is dropped and re-established only after 6 s, longer than
the phone's 5 s supervision timeout. The client gives up after 300 s without a
new record (`--give-up`).

## Bench generator control — FIFO `PATH.ctl`

With the built-in generator (`--source gen`) the peripheral creates a named
pipe next to the journal and reads one command per line
(`echo "engine off" > journal.bin.ctl`). Every command, and every rejected one,
is logged with a timestamp.

| Command | Generator behaviour |
| --- | --- |
| `engine off [DELAY_MS]` | engine speed in EEC1 falls to 0 over 1 s; frames continue for DELAY_MS more (default 3000; 0 = silence right after speed 0; -1 = never), then stop |
| `engine on` | frames resume, speed rises |
| `bus cut` / `bus restore` | all frames stop at once / resume in the engine mode from before the cut |
| `drop ID` / `undrop ID` | stop / resume one 29-bit identifier (hex) |

## Phone to server (HTTPS)

`server/` (`ackline-server`) stores each device's journal in the same 24-byte
record format. Every request carries `Authorization: Bearer <token>`.

| Method | Path | Body / answer |
| --- | --- | --- |
| POST | `/v1/devices/{id}/records` | body: consecutive records (at most 4,096); 200 `{"last_seq", "stored", "duplicates"}` only after `fsync`; 409 `{"error":"gap","next"}` if the batch would leave a gap; 409 `conflict` if a stored number holds different bytes; 400 for a bad CRC or length |
| GET | `/v1/devices/{id}/status` | `{"last_seq", "updated"}` |
| POST | `/v1/admin/fault?seconds=N` | admin token; the record endpoint answers 503 for N seconds (tests) |
| GET | `/healthz`, `/` | liveness; status page |

Records the server already holds are accepted again without being stored twice,
so the phone may resend a batch whose answer it never saw. The phone keeps
"confirmed by the server" in a file and advances it only on 200; it retries
after 1, 2, 4 … 30 s. The device id is derived from a hash of the peripheral's
address and of the journal's first record, so the Bluetooth address does not
reach the server and a new journal gets a new name.

## Bus-reading process to agent (SK-TDA4VM bench)

`can-host` sends the agent 24-byte messages over `SOCK_SEQPACKET`
(`/run/ackline/can.sock`):

| Field | Bytes | Content |
| --- | --- | --- |
| `t_real_ns` | 8 | receive time, CLOCK_REALTIME (kernel timestamp) |
| `can_id` | 4 | 29-bit identifier |
| `dlc` | 1 | data length |
| `kind` | 1 | 0 frame; 1 bus event; 2 request window open; 3 window closed; 4 queue loss; 5 incomplete multi-packet session |
| reserved | 2 | zero |
| `data` | 8 | frame data or event parameters (event codes 7–10) |

The queue holds 1024 messages; on overflow the oldest is dropped and a kind-4
message carries the count. The agent reconnects every second if `can-host`
restarts.
