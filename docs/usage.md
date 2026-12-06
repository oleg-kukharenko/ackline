# Usage

Reference for the programs, the scenario scripts and the phone app. The
protocol is described in [protocol.md](protocol.md), the benches in
[test-bench.md](test-bench.md).

## Run

```sh
./build/ackline-peripheral                          # journal.bin, 50 records/s, ACKLINE on hci0
./build/ackline-peripheral -j /var/tmp/t2.bin --prefill 100000   # build a 2.4 MB journal and exit
./build/ackline-peripheral -j /var/tmp/t2.bin -r 0  # serve it without generating more
./build/ackline-peripheral --help
```

| Option | Default | Meaning |
| --- | --- | --- |
| `-j, --journal PATH` | `journal.bin` | journal file; the acknowledged number is kept in `PATH.ack` |
| `-r, --rate N` | 50 | generator rate, records/s; 0 turns the generator off |
| `-p, --prefill N` | — | append N records (timestamps spaced by 1/rate, ending now) and exit; no Bluetooth |
| `-w, --window N` | 256 | send window W, records (512 before the heartbeat version; see RESULTS.md, "Baseline") |
| `-c, --coalesce-ms MS` | 50 | live mode: a partially filled notification is sent at most once per MS ms; full ones go at once; 0 sends every record immediately |
| `-s, --bus-silence-ms MS` | 2000 | the bus counts as silent (journal event, `bus_state` 2) once the last frame is older than MS |
| `-a, --adapter NAME` | `hci0` | Bluetooth adapter |
| `-n, --name NAME` | `ACKLINE` | advertised local name |

### Client

```sh
./build/ackline-client --drain -o rx.bin       # pull everything the peripheral has, then stop
./build/ackline-client --duration 600 -o rx.bin # live stream for 10 minutes
```

The client finds the peripheral by service UUID (dropping any cached copy of
the device first, so the GATT database is re-read), connects, reads Status,
subscribes with `AcquireNotify`, sends START with the record after the last
one in its output file, and acknowledges every N records or every T ms,
whichever comes first, with at most one ACK in flight (`-N`, `-T`; N is capped
at W/2). A gap or a CRC error triggers START from the expected record; data
ahead of it is discarded until the restart arrives. The output file uses the
journal format, so a drained `rx.bin` is byte-identical to the peripheral's
journal. The summary line `RESULT ...` reports records, kB/s (1 kB = 1000
bytes), duplicates, gaps, restarts; `SESSIONS ...` reports reconnects and
outages; `LATENCY ...` (live data only) reports the delivery delay and its
trend; `--trace` writes per-record receive times.

Heartbeat and state: after `AcquireNotify` the client
subscribes to Status (heartbeat every 500 ms) and Live Data with
`StartNotify`, sends TIME_ANCHOR, then START. It shows one state, re-evaluated
every 20 ms and logged as `state: A -> B (reason)` at each change: `link lost`
(no notification of any kind for 2 s, or disconnected), `engine off, bus
active` / `engine off, bus silent` (last known, with the frame age), `bus not
visible` (frame age ≥ 3.5 s), `signal missing` (a live identifier older than
3.5 s, or engine state unknown), `data fresh`. The frame age is Status
`frame_age_ms` plus the time since that Status arrived. Live identifiers come
from `-L` or are learned in the first 3 s. Device events and time anchors in
the journal are logged as they arrive; `HEARTBEAT ...` in the summary counts
Status notifications (and the longest gap between them), Live Data records,
events and anchors.

Recovery: when the notification socket closes, or no notification of any kind
(data, Status, Live Data) arrives for `--silence` seconds (default 6; "link
lost" is shown from 2 s on, the link is only dropped at 6 s, longer than the
phone's 5 s supervision timeout), the
client drops the link, waits for the adapter to be powered, scans again and
resumes with START from its next record. It gives up (exit code 4) after
`--give-up` seconds without a new record. Before each scan it removes the
peripheral's cached device object: after a peripheral restart bluetoothd
drops the vanished service from that object's UUIDs and does not restore it
from advertisements, so the client also recognises the peripheral by the
device path it found earlier.

### Fault scenarios

Run on the peripheral host; the central is driven over ssh (key-based login,
passwordless `sudo` for `btmon` and `btmgmt`, this repository built in
`ackline/` under the home directory there; `REMOTE_DIR` overrides it):

```sh
CENTRAL=user@central tests/t3_link_drop.sh   # central adapter off for 30 s mid-transfer
CENTRAL=user@central tests/t4_kill.sh        # kill -9 of the peripheral mid-transfer
```

Each script prefills a 100 000-record journal, starts the peripheral and the
client, injects the fault when half of the journal is acknowledged, waits for
the client to finish and passes only if the received file is byte-identical to
the journal.

### Heartbeat tests (H1–H9)

```sh
CENTRAL=user@central tests/heartbeat_h.sh h1     # ackline-client on the central
CLIENT=phone tests/heartbeat_h.sh h1             # the Android app, over adb
```

One scenario per run: `h1` engine off then on, `h1i` engine off with ignition
on, `h1b` bus cut then restore, `h9` one identifier dropped, `h3` central
Bluetooth off, `h3b` `kill -9` of the peripheral, `h3c` raw HCI Reset of the
peripheral's controller, `h3d` `kill -9` during a 100 000-record drain
(`WINDOW=`), `h4` heartbeat intervals during a drain (`WINDOW=`), `h8` drain
while the generator runs (`LIVE=0` for the run without Live Data). Faults go
through the control FIFO or the OS; transition times are read from the
client's `state:` lines (for the phone, logcat corrected by the run's time
anchor, since the phone's clock is not synchronised). Each run prints one
`RESULT` line with the times and PASS/FAIL against the TR limits.
`tests/t2_repeat.sh` gives the repeated T2 drains for H7.

### Throughput matrix

```sh
CENTRAL=user@central tests/t5_matrix.sh      # MTU x interval x PHY, 20 000 records each
```

For each ATT MTU the script sets `ExchangeMTU` in the central's main.conf
(restored at the end). For each run `tests/central_session.sh` on the central
starts btmon and the client with a settle pause before START, and during the
pause requests the connection interval (HCI LE Connection Update) and the PHY
(HCI LE Set PHY) with `hcitool`; the peripheral cannot request either through
BlueZ's D-Bus API. Results (`t5.csv`, `t5.md`) list the actual MTU, interval,
PHY and data length parsed from the central's btmon capture next to the
requested ones.

Why not main.conf for the interval: the Linux kernel creates connection
parameters for a peer address on the first connection from the defaults of
that moment and keeps them for the lifetime of the adapter; later main.conf
changes, bluetoothd restarts, `RemoveDevice` and adapter power cycles do not
affect them (reloading `btusb` does).


## Android app

`app/` is a one-screen Flutter app that plays the central on an
Android phone (8.0 / API 26 or newer). It measures the same transfer on a real
phone, where Android, not the app, chooses the connection interval and event
length. It implements the record format, CRC and Control encoding again in
Dart from this README, independently of `journal_proto`; its unit tests use the
same reference vectors as `ctest`.

A running session lives in an Android foreground service of type
`connectedDevice` (`SessionService.kt`) with a partial wake lock and an
ongoing notification showing the vehicle state, as a driver app must:
without it Android throttles and then freezes the backgrounded app while its
Bluetooth link stays up, and the peripheral stops getting acknowledgements.
The screen may be off during a session.

BLE plugin: `flutter_blue_plus` 1.36.8, the last BSD-3-licensed release.
Versions from 2.0 are under a different licence and add a build-time
network ping.

Build and install (USB debugging or wireless debugging enabled on the phone):

```sh
cd app
flutter test
flutter build apk --debug --dart-define=REPORT_URL=http://<peripheral-host>:8765/report
adb install -r build/app/outputs/flutter-apk/app-debug.apk
```

On the peripheral host, start the bench (journal, peripheral, btmon, report
server):

```sh
tests/phone_bench.sh 100000 512        # records, window W
```

In the app press Start. It scans by service UUID, connects without pairing,
requests MTU 517 and the selected connection priority and PHY, reads Status,
subscribes, and sends START from its next record; ACK every N records or T ms
(N capped at W/2); a gap or CRC error triggers START from the expected record;
5 s of silence with records pending, or any disconnect, leads to a reconnect;
services are rediscovered on every connection, and the GATT cache is cleared if
the service is missing. When the journal seen at the first START has been
received, the app posts its report line to `REPORT_URL`; "Save report" does the
same at any time and also appends to `report.csv` in the app's external files
directory. The report server appends lines to `measurements/phone_reports.csv`
and prints MATCH / MISMATCH after comparing the phone's SHA-256 with the first
`last_seq` records of the journal.

Accepted records are also appended to `received.bin` in the app's files
directory (journal format, one write per notification). On start the app
validates that file like the peripheral validates its journal (CRC, sequence,
incomplete tail) and resumes from the record after the last valid one, so a
killed or force-stopped app continues where it stopped and its SHA-256 still
covers records 1..N. "Reset" (or the launch extra `reset`) clears it. The
peripheral's address is kept too, so the app can find a known peripheral even
if its advertising lacks the service UUID.

Tests drive the app without screen taps through launch extras:

```sh
adb shell am start -n io.github.olegkukharenko.ackline/.MainActivity \
    --es priority high --es phy 2M --ez reset true --ez autostart true
```

Fault runs and a long random series (needs the bench running):

```sh
tests/phone_fault.sh p2|p3|p4|multi|random
RUNS=10 FAULTS_PER_RUN=4 tests/phone_soak.sh
```

Window stalls and ACK latency of a download. The peripheral logs one
`drain stats` line when the backlog present at START is acknowledged (socket
level). The same at HCI level, from the bench's btmon capture:

```sh
tools/hci_window_stats.py $WORK/peripheral.btsnoop 512 [LAST_SEQ]   # capture, window W
```

It prints one JSON object: duration and kB/s, connection interval, LL data
length, records per notification, notifications per connection event, the
number of ACKs, stalls (ACKs that found the whole window in flight) with the
idle time of the transmitter, and the ACK wait. MTU 247 on the peripheral side:
`ExchangeMTU = 247` under `[GATT]` in `/etc/bluetooth/main.conf`, then restart
bluetoothd (the Pixel ignores `requestMtu` below 517).

`random` injects faults of random kinds at random points of one drain: phone
Bluetooth off for 5–30 s or 1 s, `kill -9` of the peripheral, `kill -9` of the
app process, force-stop of the app (relaunched after 2 s, resuming from its
stored records).

Scenarios: P2 — press Start and wait for the drain; P3 — switch Bluetooth off on
the phone for 30 s mid-drain; P4 — `kill -9 $(cat /tmp/ackline-phone/peripheral.pid)`
mid-drain, then `tests/phone_bench.sh --restart`; P5 — repeat P2 for each
priority/PHY setting and for W = 512 and 128 (restart the bench with the other
window, press Reset in the app). Actual interval, PHY and data length come from
`/tmp/ackline-phone/peripheral.btsnoop`.


### `can-host`

```sh
can-host --if mcu_mcan0 [--bitrate auto|N] [--tx] [--no-filter] [--min-interval S]
         [--window-interval S] [--allow PGN]... [--pgn PGN[:MS]]... [--sock PATH] [--ctl PATH]
can-host --send "req 65253 0"       # one command to the running can-host
```

`--tx` enables requests; `--allow` adds a PGN to the request whitelist (e.g.
65248, 65217 for distance); `--pgn` adds a PGN to the receive filter with its
output period (e.g. fuel 65266:1000, 65257:1000); `--no-filter` passes every
frame unthrottled (test B6).

Messages to the agent, 24 bytes, little-endian:

| Field | Bytes | Content |
| --- | --- | --- |
| `t_real_ns` | 8 | receive time, CLOCK_REALTIME (kernel timestamp) |
| `can_id` | 4 | 29-bit identifier |
| `dlc` | 1 | data length |
| `kind` | 1 | 0 frame; 1 bus event; 2 request window open; 3 window closed; 4 queue loss; 5 incomplete multi-packet session |
| reserved | 2 | zero |
| `data` | 8 | frame data or event parameters (see event codes 7–10 above) |

Queue of 1024 messages; on overflow the oldest is dropped and a kind-4
message carries the count. The agent reconnects every second if `can-host`
restarts.

### Bus simulator on the Raspberry Pi (`sim/`)

Built on the Pi in `ackline-sim/` (`gcc -std=c11 -O2 ...`) and run as an
ordinary user, or installed with the systemd units in `deploy/`. Details: [sim/README.md](../sim/README.md).

| Program | Port | What |
| --- | --- | --- |
| `bus-gen` | `hat0` | EEC1 (20 ms), CCVS (100 ms), VD (1 s) from 0x00; test frame `18FF00F0` with a running counter every 10 ms; a marker `18FF01F0` before each command. FIFO: `engine off [DELAY_MS\|-1]`, `engine on`, `bus cut`, `bus restore`, `drop ID`, `undrop ID`, `seq on\|off` |
| `ecu-sim` | `modb` | Engine ECU at 0x00 and the bus's ACK node: answers 65253 (12 345.65 h), 65260 (VIN by BAM or RTS/CTS), 65248 / 65217 (distance from the bus), NACK on unknown addressed PGNs; DM1 by BAM every second; LFE, LFC, IO, VDHR from 0x00 and TCO1, TD from 0xEE. FIFO: `mute`, `unmute`, `vin break N`, `vin slow MS`, `vin abort`, `dm1 short\|long\|break\|off\|on`, `hours run\|fixed`, `std on\|off` |

`j1939-req --if IFACE [--tx] [--sa 0xF9] [--min-interval S] [--allow PGN]...`
reads `req PGN DST` lines and prints one result line per request.

## Server and relay

```sh
cd server && go test ./... && CGO_ENABLED=0 go build -o ackline-server .
ACKLINE_TOKENS=<device token> ACKLINE_ADMIN_TOKEN=<admin token> \
    ./ackline-server -listen 127.0.0.1:8795 -data /var/lib/ackline-server
```

Behind nginx with HTTPS: `server/deploy/nginx-site.conf.example`; as a service:
`server/deploy/ackline-server.service` (tokens in `/etc/ackline-server/env`).

The app relays only when built with the server and a token:

```sh
flutter build apk --debug --dart-define=RELAY_URL=https://your.host --dart-define=RELAY_TOKEN=<device token>
```

The screen shows "Server" (state) and "Confirmed by server". Fault test:
`SERVER_SSH=user@host RELAY_URL=https://your.host ADMIN_TOKEN=... tests/relay_faults.sh`
with `tests/phone_bench.sh` running.
