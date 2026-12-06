# Results

All results of the Ackline research prototype, the data path of an ELD
(electronic logging device) prototype: bench 1 (laptops and an Android phone,
built-in frame generator) and the SK-TDA4VM bench (automotive TI TDA4VM board on a
real J1939 bus). Failures, script errors and reruns are recorded as they
happened.

All vehicle data are synthetic: frames from the peripheral's built-in
generator on bench 1, from `bus-gen` and `ecu-sim` on the SK-TDA4VM bench. The
VIN `TESTVIN0123456789` and 12,345.65 engine hours are simulator values.

# Part 1. Bench 1: BLE protocol, Linux and Android centrals

Measured on 21–23 November 2026. All numbers come from the client's summary
lines and from btmon captures on the central; payload throughput counts
record bytes only (1 kB = 1000 bytes).

## Setup

| | Peripheral | Central |
| --- | --- | --- |
| Machine | ThinkPad T495s | ThinkPad X1 Carbon Gen 8 |
| Controller | Intel Wireless-AC 9260 (USB 8087:0025), Bluetooth 5.1 | Intel AX201 (USB 8087:0026), Bluetooth 5.2 |
| OS | Ubuntu 24.04.5, kernel 7.0.0-42 | Ubuntu 24.04.5, kernel 7.0.0-38 |
| BlueZ | 5.72 (distribution package) | 5.72 (distribution package) |
| Software | `ackline-peripheral` | `ackline-client` |

Both controllers support LE Data Length Extension, LE 2M and LE Coded PHY and
extended advertising.

Conditions worth knowing when reading the numbers:

- Both laptops were connected to the same Wi-Fi network on 2.4 GHz, through combined Wi-Fi/Bluetooth Intel chips, i.e. sharing the band and
  the radio with BLE.
- Peripheral `main.conf`: advertising interval 100 ms (`[LE]
  MinAdvertisementInterval=MaxAdvertisementInterval=160`).
- Central: Linux default connection parameters (interval 30–50 ms, the
  controller chose 45 ms) for T1–T2; LE supervision timeout 420 ms for T1–T2
  and 2 s for T3–T5.
- Clocks synchronised with chrony over a wired link; offset of the central
  below 0.02 ms before and after T1.
- Peripheral defaults: window W = 512 records, live coalescing 50 ms. Client
  defaults: ACK every 128 records or 200 ms, at most one ACK in flight.

## Summary

| Test | Scenario | Result |
| --- | --- | --- |
| T1 | live stream, 50 records/s, 10 min | 30 319 records, no gaps or duplicates; latency median 63 ms, p99 135 ms, max 308 ms; trend −5.2 µs/s — pass |
| T2 | drain 100 000 records (2.4 MB), default parameters | 8.7 kB/s (362 records/s), 276 s; received file byte-identical — pass. Other drains at the same settings (before the faults in T3/T4 runs): 9.9–10.0 kB/s |
| T3 | central adapter off for 30 s mid-drain | resumed by itself 3.6–4.3 s after power-on, 34.2–34.8 s without data in total (two runs); 84–168 in-flight records resent; file byte-identical — pass |
| T4 | `kill -9` of the peripheral mid-drain, restart after 5 s | journal and numbering recovered; resumed 7.9 s after the last record, 3.6 s after the restart; file byte-identical — pass |
| T5 | MTU × interval × PHY, 18 combinations, twice | all combinations available; 8–59 kB/s, see below; every file byte-identical |
| T6 | Google Pixel 7a, Android 17, nRF Connect | service and characteristics visible, Status readable, subscription through AcquireNotify, MTU 517 — pass |

"Byte-identical" means the client's output file, written in the journal
format, compared equal to the peripheral's journal with `cmp`: every record
once, in order, with its original CRC.

## Resume under repeated faults

`tests/resume_stress.sh` (laptop central): one long transfer while the
journal keeps growing at 50 records/s, with faults of random kind at random
moments (5–40 s apart), then a final drain; pass means the client's file is
byte-identical to the journal. Fault kinds: central adapter off for 1–30 s,
central adapter off for 1 s, `kill -9` of the peripheral, SIGTERM of the
peripheral (restart after 0–5 s), `kill -9` of the client (restarted at once,
resuming from its own file).

| Seed | Faults | Records at the end | Resumes | Longest gap without data | Result |
| --- | --- | --- | --- | --- | --- |
| 1 | 12 | 43 019 | 9 | 12.6 s | byte-identical |
| 2 | 15 | 49 342 | 10 | 10.1 s | byte-identical |
| 3 | 15 | 47 879 | 14 | 10.5 s | byte-identical |
| 4 | 15 | 53 668 | 12 | 32.1 s | byte-identical |
| 5 | 15 | 51 131 | 13 | 28.2 s | byte-identical (peripheral with advertising re-registration, see below) |
| 6 | 40, only 1–8 s apart | 47 330 | 18 | 54.5 s (stacked faults) | byte-identical |
| 7 | 300, 1–30 s apart, 1 h 45 min | 315 312 | 216 | 87.9 s (three adapter power-offs in a row: 21 + 28 + 26 s) | byte-identical |

Seed 7 is the endurance run: 111 adapter power-offs, 71 `kill -9` and 63
SIGTERM of the peripheral, 55 `kill -9` of the client — 300 faults in one
transfer, no gap, no duplicate in the output, no manual intervention.

Seed 6 packs faults 1–8 s apart, so most of them hit the recovery itself —
scanning, connecting, service resolution, START. 112 faults in total: 49
adapter power-offs, 28 SIGTERM and 22 `kill -9` of the peripheral, 13 `kill -9`
of the client.

The first run of seed 1 failed and exposed a client bug the single-fault
scenarios had missed: a client restarted after `kill -9` picked up the still
open link without remembering the peripheral's device path; when the
peripheral then restarted, bluetoothd dropped the service UUID from the cached
device (see below) and the new client process could neither recognise nor
evict it, so it never found the peripheral again. The client now keeps the
path in `OUT.peer` next to its output file; the same seed then passed.

## Controller reset: advertising silently lost

During a phone drain the peripheral's controller (Intel AC 9260) reported a
firmware **Hardware Error** and the kernel reset it; the link dropped. After the
reset the kernel re-enabled the advertising set **without re-sending its
parameters and data**: the controller advertised empty packets, bluetoothd still
reported the advertisement as active, and the phone, which filters scans by
service UUID in the controller, could not find the peripheral for 13 minutes,
although a laptop scan without filter saw it. Trace:
`measurements/controller_reset_2026-11-22.txt.xz`.

The peripheral now re-registers its advertisement (Unregister + Register, so
bluetoothd programs parameters and data again) after every client disconnect
and every 60 s while no client is connected; if that fails, it power-cycles
the adapter over D-Bus and retries. Test: a raw `HCI Reset` sent behind the
kernel's back (no advertising at all afterwards, and re-registration fails
because kernel and controller disagree) was recovered automatically in 65 s —
re-registration failed, adapter power-cycled, advertising back with data and
UUID. The phone app additionally scans for the peripheral's (public) address
once it knows it, so empty advertising no longer hides a known peripheral.

This is the kind of failure a camera will meet in the field: the peripheral
must treat "advertising is configured" as a state to re-assert, not a fact.

## T5: throughput matrix

20 000 records (480 kB) per run, W = 512. The MTU was set on the central with
`ExchangeMTU`; interval and PHY were requested from the central controller
over HCI after connecting. The actual values below are from btmon; in all 36
runs they matched the request, and the LL data length was 251 bytes.

| ATT MTU | Records per notification | Interval, ms | PHY | Pass 1, kB/s | Pass 2, kB/s |
| --- | --- | --- | --- | --- | --- |
| 517 | 21 | 7.5 | 1M | 28.8 | 26.3 |
| 517 | 21 | 15 | 1M | 28.5 | 28.4 |
| 517 | 21 | 30 | 1M | 14.6 | 14.6 |
| 517 | 21 | 7.5 | 2M | 56.2 | 53.2 |
| 517 | 21 | 15 | 2M | 30.4 | 26.3 |
| 517 | 21 | 30 | 2M | 14.8 | 12.3 |
| 247 | 10 | 7.5 | 1M | 48.3 | 39.9 |
| 247 | 10 | 15 | 1M | 51.6 | 42.1 |
| 247 | 10 | 30 | 1M | 46.1 | 46.0 |
| 247 | 10 | 7.5 | 2M | 29.0 | 59.4 |
| 247 | 10 | 15 | 2M | 30.7 | 29.4 |
| 247 | 10 | 30 | 2M | 16.1 | 15.8 |
| 185 | 7 | 7.5 | 1M | 37.2 | 33.7 |
| 185 | 7 | 15 | 1M | 34.1 | 39.0 |
| 185 | 7 | 30 | 1M | 37.5 | 40.6 |
| 185 | 7 | 7.5 | 2M | 56.7 | 47.0 |
| 185 | 7 | 15 | 2M | 19.6 | 17.9 |
| 185 | 7 | 30 | 2M | 9.4 | 8.4 |

MTU 23 is not in the table: a 24-byte record does not fit into its 20-byte
notification payload (the peripheral refuses to stream below MTU 27).
Repeatability between passes is within ~15 % except 247/7.5 ms/2M (29 vs 59
kB/s). Raw data: `measurements/t5_pass1.csv`, `measurements/t5_pass2.csv`
(actual MTU, interval, PHY and data length parsed from the central's btmon
capture of every run; the captures themselves are not published because they
contain device addresses).

## What limits throughput

1. **A notification larger than one LL packet costs a whole connection
   event.** With MTU 517 a notification (504 bytes of records) is split into
   three 251-byte LL packets, and btmon shows almost exactly one such
   notification per event (~30 notifications/s at 30 ms). With MTU 247 a
   notification (240 bytes + 7 bytes of ATT/L2CAP headers) fits one LL packet,
   and 5–6 of them go per event (~200/s). On 1M PHY MTU 247 is therefore
   1.5–3.2× faster than MTU 517, and nearly independent of the interval.
   Bigger MTU is not better on this controller pair.
2. **On 2M PHY only about two LL packets go per event**, so throughput scales
   with 1/interval for every MTU: 47–59 kB/s at 7.5 ms, 8–16 kB/s at 30 ms.
   The best results overall (53–59 kB/s) need 2M and a 7.5 ms interval.
3. **The radio is shared.** Both machines use Intel combo chips with Wi-Fi on
   2.4 GHz; packets per event changed from 3 to 2 in the middle of a run, one
   run with the default 420 ms supervision timeout lost the link
   (`Connection Timeout`), and one matrix cell varied 2×. The Linux central
   also sends a zero connection-event length in its connection requests. Which
   of these causes the per-event limits was not separated.
4. **The default Linux connection is slow**: 45 ms interval, 1M PHY, MTU 517
   gives 8.7–10 kB/s — a 100 000-record journal takes about 4.5 minutes. The
   peripheral cannot change this through BlueZ's D-Bus API; the central (the
   phone, in production) decides.

## Other observations

- **The window sets queueing delay, not throughput — and not bluetoothd's
  memory.** Notifications and write responses share one queue, so the
  response to an ACK waits behind the queued notifications: 1.19 s median at
  W = 512 on the default link. bluetoothd's memory does not grow even with a
  window far beyond the link (`tests/bluetoothd_mem.sh`, 100 000-record drains
  to the X1, VmRSS sampled every 0.5 s):

  | W | bluetoothd VmRSS before / peak / after | RssAnon | Records in flight (sent, not acked) | Drain |
  | --- | --- | --- | --- | --- |
  | 512 | 8344 / 8400 / 8400 kB | 4016 kB flat | ≤ 512 | 269 s, byte-identical |
  | 65 535 | 8400 / 8400 / 8400 kB | 4016 kB flat | 65 535 (1.5 MB) for the first 2 min | 259 s, byte-identical |

  At W = 65 535 the peripheral pushed 1.5 MB within seconds and the
  AcquireNotify socket reported "full" 15 times, so back-pressure does exist,
  but the backlog is not held in bluetoothd's heap (where exactly — socket and
  kernel buffers — was not traced). The cost of a large window is therefore
  latency: an ACK, a Status read and any fresh record wait behind up to 65 535
  records, about 2–3 minutes here. The window should be sized to the
  bandwidth-delay product, and a freshness requirement (seconds) bounds it
  much tighter than memory does.
  Both drains ran at about 9 kB/s: default parameters, the controller chose
  a 45 ms interval (btmon), the same as T2 (8.7 kB/s).
- **Live mode is limited by packets, not bytes.** Sending each new record as
  its own notification made the T1 latency grow to a 4 s median once the link
  dropped from 3 to 2 packets per event. Holding partial notifications for up
  to 50 ms (2.7 records per notification) fixed it: 63 ms median.
- **Resume after a peripheral restart needs care on the central.** After the
  restart bluetoothd on the central removed the vanished service from the
  cached device's UUIDs and did not restore it from advertisements; a client
  that looks for the service UUID alone never finds the peripheral again. The
  client now forgets the cached device before scanning.
- **Advertising interval decides reconnection time.** Rediscovery took
  5.4–26.6 s with the 1.28 s default and 0.7–2.2 s with 100 ms.
- **Linux central connection parameters are sticky.** The kernel creates
  them for a peer address on the first connection and keeps them for the
  lifetime of the adapter; main.conf changes, bluetoothd restarts,
  `RemoveDevice` and adapter power cycles do not apply to that peer until
  `btusb` is reloaded.
- bluetoothd sends the data as ATT Multiple Handle Value Notifications
  (opcode 0x23) because the BlueZ central supports them.

## Android central (phone client)

Google Pixel 7a, Android 17 (SDK 37, security patch 2026-10-05), app
`app/` (Flutter, flutter_blue_plus 1.36.8), connected without
pairing; peripheral unchanged (T495s, W = 512). iOS was not measured (no macOS
build host). Every run below ended with the app's SHA-256 over the accepted
records equal to the SHA-256 of the same records of the journal (checked by the
report server on the peripheral host).

| Test | Scenario | Result |
| --- | --- | --- |
| P1 | discovery and connection | found by service UUID, MTU 517, Status read, subscription through AcquireNotify — pass |
| P2 | drain 100 000 records, priority balanced, 1M | 181.0 s, **13.3 kB/s**, 552 records/s; 0 gaps, 0 restarts, 0 duplicates, 0 CRC errors; 20.5 records per notification — pass |
| P3 | phone Bluetooth off for 30 s mid-drain | app waited for Bluetooth, found the peripheral 0.07 s after scanning started and resumed at the next record (50 689); 100 000 records, SHA-256 equal — pass |
| P4 | `kill -9` of the peripheral mid-drain, restart after 5 s | START for the next record (50 689) reached the peripheral 9.4 s after the kill, 4.4 s after the restart; SHA-256 equal — pass |
| P5 | priority × PHY × window, 8 drains | see below: 8.7–24.7 kB/s; all SHA-256 equal — pass |
| P3+P4 | four faults in one drain (`tests/phone_fault.sh multi`): phone Bluetooth off 5 s at 20 %, `kill -9` peripheral at 40 %, Bluetooth off 25 s at 60 %, `kill -9` at 80 % | 5 sessions, each resuming at the next record; 100 000 records, 0 gaps, 0 duplicates, 0 CRC errors; SHA-256 equal — pass |
| Series | `tests/phone_soak.sh`, seeds 100–109: 10 drains of 100 000 records, 4 random faults each at 10–90 % of the journal — 40 faults: 20 phone Bluetooth off (1 s or 5–30 s), 6 `kill -9` of the peripheral, 8 `kill -9` of the app, 6 force-stops of the app | 10 of 10 SHA-256 equal; 0 gaps, 0 CRC errors. After every app kill or force-stop the relaunched app restored its records from storage (e.g. 87 263) and sent START at the next one — no re-transfer from 1 |

The app keeps accepted records in a file (`received.bin`, validated and cut back
to whole records on open, like the peripheral's journal), so a killed or
force-stopped app resumes instead of starting over. The first attempt of the
series exposed a test-script flaw, not a protocol one: the app left connected
by the previous run reconnected to the restarted peripheral and acknowledged
the whole journal before the next drain began, so every fault trigger fired at
once. `phone_fault.sh` now stops the app before restarting the peripheral and
refuses to start a run whose peripheral already has an acknowledgement.

What the phone negotiated (btmon on the peripheral host): connection at 15 ms,
supervision timeout 5 s, data length 251 in both directions, 1M PHY. Right
after connecting, **the Linux peripheral itself asked for 30 ms** with an L2CAP
Connection Parameter Update Request — the kernel's default 30–50 ms window
applies to the peripheral role too — and the transfer ran at 30 ms. At the same
parameters (30 ms, 1M, MTU 517) the laptop central measured 14.6 kB/s; the
phone 13.3 kB/s. Two very different central chips hitting the same ceiling
points at the peripheral controller as the limit (one fragmented notification
per connection event, see above).

### P5: phone settings and window

Drain of 100 000 records per run, settings passed to the app at launch
(`tests/phone_fault.sh p2` with `PRIORITY`, `PHY`; window via the bench).
Actual values are those of the connection that carried the data, from btmon
on the peripheral host (captures not published: they contain device addresses). Every run: SHA-256
equal, 0 gaps, 0 restarts, 0 duplicates; the peripheral's notification socket
never filled up.

| W | Priority (app) | PHY (app) | Interval | PHY | LL data length | kB/s | Time, s |
| --- | --- | --- | --- | --- | --- | --- | --- |
| 512 | balanced | 1M | 30 ms | 1M | 251 | 12.3 | 195 |
| 512 | balanced | 2M | 30 ms | 2M | 251 | 11.9 | 202 |
| 512 | high | 1M | 15 ms | 1M | 251 | **24.4** | 98 |
| 512 | high | 2M | 15 ms | 2M | 251 | **24.7** | 97 |
| 128 | balanced | 1M | 30 ms | 1M | 251 | 9.0 | 268 |
| 128 | balanced | 2M | 30 ms | 2M | 251 | 8.7 | 276 |
| 128 | high | 1M | 15 ms | 1M | 251 | 17.3 | 138 |
| 128 | high | 2M | 15 ms | 2M | 251 | 17.1 | 140 |

The two W = 128 / high rows were measured again because btmon stopped writing
during the first series (first values 16.5 and 17.8 kB/s, consistent).

- **Connection priority is what matters on Android.** Every connection opened
  at 15 ms; the Linux peripheral immediately asked for 30 ms (L2CAP Connection
  Parameter Update, its kernel default 30–50 ms). With `balanced` Android gave
  in and the drain ran at 30 ms; with `high` Android re-asserted 15 ms and the
  throughput doubled.
- **2M PHY gave nothing** (±3 %), as on the laptop central: the limit is one
  fragmented notification per connection event at the peripheral, not air
  time.
- **The window matters more on the phone.** W = 128 (ACK every 64 records)
  cost 27–29 % against W = 512, while on the laptop the window only changed
  ACK latency: the phone's acknowledgement round trip is long enough that 128
  records in flight do not cover it.
- **Phone vs laptop at the same air parameters:** 30 ms/1M/MTU 517 — 12.3
  vs 14.6 kB/s; 15 ms/1M — 24.4 vs 28.5 kB/s; 15 ms/2M — 24.7 vs 26–30 kB/s.
  The phone reaches about 85 % of the laptop.
- No notification was lost on Android: 17 phone drains in total (P2–P5,
  fault runs included), all complete, 0 gaps, 0 duplicates, 0 CRC errors,
  every SHA-256 equal to the journal's.

Behaviour that differs from the Linux central:

- **Android keeps the link when the peripheral process dies.** After `kill -9`
  the service vanished but the phone did not disconnect. Both fallbacks fired:
  the restarted peripheral dropped the link to its last central (address kept
  in `journal.bin.peer`), and the app's silence watchdog found Status
  unreadable.
- **The phone's address changes between connections** (resolvable private
  addresses): after the Bluetooth toggle it came back with a new address. The
  peripheral's "drop the last central" fallback therefore only works while the
  stale link still uses the old address, which is the case it is meant for.

## Baseline before the heartbeat extension

The source tree on which every number above was taken was archived before the
record format changed (the archive is not part of this repository).

Reference T2 on that tree, for H7 and for the choice of the working window
(`tests/t2_repeat.sh 512 256`, T495s → X1, 100 000 records, default link
parameters, ACK every 128 records, each drain byte-identical):

| W | Drains, kB/s | Median | Connection interval (btmon) |
| --- | --- | --- | --- |
| 512 | 8.85, 8.11, 9.30 | **8.85 kB/s** | 45 ms in all three |
| 256 | 8.64, 8.71, 9.10 | **8.71 kB/s** (98.4 % of W = 512) | 45 ms in all three |

W = 256 costs 1.6 % of throughput — within the run-to-run spread (8.11–9.30)
— and halves the queue in bluetoothd. It becomes the working window and the
default of `-w` from the heartbeat version on; the results above stay valid
for W = 512, at which they were taken. H7 compares the new format against
the W = 512 median.

## Heartbeat extension: record types, Status heartbeat, states, Live Data

Measured 22–23 November 2026, `tests/heartbeat_h.sh`, peripheral T495s with
the generator at 50 records/s and W = 256 unless stated. Clients: `ackline-client`
on the X1 (over Wi-Fi ssh, the direct link was gone) and the phone app on the
Pixel 7a. Times are from the command written to the generator's FIFO (or the
fault) to the client's `state: A -> B` line; phone times are corrected by the
run's time anchor (phone clock offset −65…−215 ms; X1 +42…+46 ms). Every
RESULT line: `measurements/heartbeat_runs_2026-11-23.txt`.

| Test | What happens | X1 | Pixel 7a | Limit |
| --- | --- | --- | --- | --- |
| H1 | `engine off 3000`: rpm to 0, bus silent 3 s later | engine off 1.05–1.57 s (6 runs); "bus silent N s ago" at 7.51–7.56 s, N growing; fresh again 0.21–0.25 s after `engine on` | 1.07–1.20 s; 7.55–7.59 s; 0.24–0.28 s | 2 s / 5 s / 2 s |
| H1i | `engine off -1`: rpm 0, bus keeps running | 1.10 s, "bus active" throughout | 1.25 s | 2 s |
| H1b | `bus cut` at non-zero rpm | bus not visible 3.54 s; fresh 0.17 s after restore | 3.60 s; 0.26 s | 5 s |
| H2 | resume after H1 / H1b | 0.17–0.25 s | 0.24–0.28 s | 2 s |
| H9 | `drop 18FEF117` | signal missing 4.46 s (earlier run 3.67 s), id named | 3.74 s (earlier run 4.08 s), id named | 5 s |
| H3 | client Bluetooth off | link lost 1.00 s | 0.22 s | 3 s |
| H3b | `kill -9` peripheral, no restart | 0.74 s, by disconnect (Service Changed) | 2.07 s, by the 2 s rule (link stays open) | 3 s |
| H3c | raw HCI Reset of the peripheral controller | 0.10 s, 0.17 s, by disconnect | 0.21 s, by disconnect | 3 s |
| H3d | `kill -9` peripheral mid-drain, W = 256, 5 runs | 0.69, 0.90, 0.94, 1.13, 1.45 s (disconnect) | 3.23, 3.25, 3.37, 3.46, 3.52 s (2 s rule) | 5 s each |
| H3d | same at W = 512 | 1.25, 1.28 s | 3.76 s | — |
| H4 | heartbeat during a 100 000-record drain, W = 256 | max Status gap 1.22 s, no link lost, no reconnect (drain 266 s) | 1.12 s, none (222 s) | 2 s |
| H4 | same at W = 4096 | max gap 8.19 s, no false link lost, no reconnect (255 s) | 7.48 s, none (180 s) | none set |
| H8 | drain of 100 000 records with the generator running, Live Data on | never left "data fresh" (259 s) | never left "data fresh" (224 s) | — |
| H8 | same with `--no-live` (comparison) | drain 258 s | drain 206 s with the screen turned off 30 s in (foreground service, see below) | — |
| H5 | `kill -9` + restart (T4 on the new format) | "process start #2" event received during the resume; file byte-identical | — | — |
| H6 | TIME_ANCHOR before START | type-2 record returned and matched in every session | same | — |
| H7 | T2 on the new format, W = 512, 3 drains | 9.10, 9.37, 9.06 kB/s, median **9.10** vs baseline 8.85 (102.8 %), interval 45 ms in all | — | ±5 % |
| — | `resume_stress.sh` seed 11, 12 faults, new format | 10 resumes, 46 437 records byte-identical | — | — |

Observations:

- **The 5-second requirement holds with margin on both clients.** The
  slowest distinctions are those that must wait for a threshold: "bus not
  visible" at T = 3.5 s plus up to one 500 ms heartbeat, "signal missing" at
  T plus up to 1 s between Live Data values (worst 4.46 s).
- **Android never notices a dead peripheral by itself.** In H3b and H3d the
  Pixel kept the link open to a peripheral whose process was gone; only the
  heartbeat rule (no notification for 2 s) declared the link lost, as
  designed. The X1 dropped the link itself after Service Changed.
- **The window bounds heartbeat latency.** At W = 4096 Status notifications
  waited behind up to 4096 queued records (gaps of 7.5–8.2 s), so the frame
  age the client extrapolates was off by as much; data kept arriving, so no
  false "link lost". W = 256 keeps the gap near the 0.5 s period.
- **Live Data keeps signals fresh during a long drain**; without it the
  freshest frame a client holds during a drain is as old as the drain
  (about 4 minutes here), since new records queue behind the backlog.
- **H3c leaves the controller without LE event masks.** The raw reset
  bypasses the kernel: afterwards the controller accepted connections whose
  LE Connection Complete never reached the host (ACL data arrived on an
  unknown handle), so the next phone session hung at MTU exchange. The
  scenario now power-cycles the adapter after the measurement. In the field a
  firmware reset handled by the kernel re-initialises the controller; this
  failure is specific to a reset behind the kernel's back.
- **A test-script flaw cost a series.** The script deleted the client's
  `OUT.peer` before each scenario; right after a peripheral restart the X1's
  cached device has no UUIDs, so the new client could not recognise it and
  kept scanning (which also kept the stale entry alive). Fixed by keeping the
  file, as a real client would. A client installed fresh at that moment has
  the same limit; `--address` avoids it.
- **A backgrounded phone app is frozen by Android with the link up.** One
  phone H8 run started with the screen off: the drain crawled at ~21
  records/s and stopped acknowledging after 12 800 records, while the link
  and the peripheral's Status stayed up for 14 minutes. The app now runs its
  session in a foreground service of type `connectedDevice` with a partial
  wake lock, as a driver app must. Check: phone H8 without Live Data with the
  screen switched off 30 s into the drain (phone in Doze) — 100 373 records
  in 205.9 s, max Status gap 1.16 s, no reconnect.

Not done: H4b (short radio fade with the phone shielded for 3–4 s — manual)
and the "X1 as peripheral, Pixel as central" cross-check.


## Android: window × MTU, repeated (6 December 2026)

Bench 1 (laptop peripheral, Pixel 7a, Android 17), 100,000 records per drain,
relay to the server off. Asked in a comment: was W = 128 measured at MTU 247?
It had not been; these runs answer it.

**The app cannot choose the MTU on this phone.** With `requestMtu(247)` the
negotiated ATT MTU was 517 in every run: the phone negotiates 517 itself and
ignores a smaller request. MTU 247 was therefore set on the peripheral side
(`[GATT] ExchangeMTU=247` in `/etc/bluetooth/main.conf`), as on the SK-TDA4VM;
the reports show 247 negotiated in each of those runs.

| W | Priority | MTU 517, kB/s (two runs) | MTU 247, kB/s | MTU 247 vs 517 |
| --- | --- | --- | --- | --- |
| 128 | balanced | 9.14, 9.22 | **14.30** | ×1.6 |
| 128 | high | 16.70, 16.13 | **21.47** | ×1.3 |
| 512 | balanced | 12.26, 12.32 | **26.58** | ×2.2 |
| 512 | high | 23.15, 23.57 | **34.78** | ×1.5 |

All 12 drains: 0 gaps, 0 duplicates, 0 CRC errors, 0 reconnects, SHA-256
equal to the journal. The MTU 517 values repeat P5 (22 November) within a few
per cent. MTU 247 + W = 512 + `high` (34.78 kB/s, 100,005 records in 69.0 s) is
the fastest phone result of the project, and the same order as the SK-TDA4VM
best (34.26 kB/s): with MTU 247 a notification fits one link-layer packet, and
several go per connection event. The window matters at both MTUs; at
MTU 247 W = 128 costs 38–46 % against W = 512. These were single runs; the
matrix below repeats them 5 times per cell and adds W = 256.

## Android: window × MTU matrix, 5 runs per cell (6 December 2026)

The single runs above raised a question from a reader: is the cost of a small
window mostly ACK latency, and would MTU 247 shrink it? Two hypotheses were
tested:

- **H-A:** the cost of a small window is ACK latency; at MTU 247 it shrinks.
- **H-B:** ACK latency is set by the connection interval and the phone, not by
  the MTU; at MTU 247 a window is sent faster, so the same wait costs a larger
  share and a small window costs more.

**Conditions** (as in P5 and the section above): bench 1 — ThinkPad T495s
(Intel AC 9260) as the peripheral, Pixel 7a (Android 17) as the central; a
journal of 100,000 records (2.4 MB) plus one time anchor per session,
generator off (`tests/phone_bench.sh`, `-r 0`); app priority `high`, PHY 1M,
ACK every N = min(128, W/2) records or 200 ms, at most one ACK in flight
(docs/protocol.md); relay to the server off; app in the foreground, screen on,
charger connected; no fault injection. MTU 247 was set on the peripheral
(`ExchangeMTU = 247` in BlueZ `main.conf`, bluetoothd restarted before every
run), MTU 517 is what the phone negotiates itself. Six cells, W = 128, 256,
512 × MTU 247, 517, 5 runs each, the cell order rotated every round, all 30
runs in one session (10:18–11:21, repeats until 11:39). The negotiated ATT MTU
and the window are in every run's peripheral log; the interval was 15 ms in
every run (btmon).

**Measured at HCI level** on the peripheral host (btmon, parsed by
`tools/hci_window_stats.py`): a notification counts as sent when the
controller reports it completed; the ACK counts when the phone's write
arrives. A *stall* is an ACK that found the whole window in flight; its *idle*
is the time the transmitter had nothing to send (last notification completed →
next one handed to the controller); the *ACK wait* is the last notification
of the window completed → ACK arrived. The peripheral's own `drain stats` line
measures the same at the socket level, where the wait includes bluetoothd's
queue (kept in the raw logs, not used for the conclusions).

| W | MTU | kB/s, median (min–max) | vs W = 512 | Time, s | Stalls | Stall, median / max, ms | Idle, s (share) | ACK wait, median, ms |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| 128 | 247 | 23.10 (22.70–23.25) | −40.6 % | 104.0 | 782 | 56 / 167 | 49.2 (47 %) | 55 |
| 256 | 247 | 31.40 (29.92–32.19) | −19.2 % | 76.5 | 391 | 59 / 596 | 25.9 (34 %) | 58 |
| 512 | 247 | **38.88** (36.89–39.48) | — | 61.8 | 195 | 52 / 1280 | 11.4 (18 %) | 51 |
| 128 | 517 | 16.71 (15.87–16.98) | −28.7 % | 144.0 | 782 | 58 / 712 | 52.6 (36 %) | 57 |
| 256 | 517 | 20.74 (20.08–21.73) | −11.5 % | 115.8 | 391 | 48 / 183 | 22.6 (20 %) | 47 |
| 512 | 517 | 23.43 (22.75–24.04) | — | 102.6 | 195 | 60 / 184 | 12.3 (12 %) | 59 |

Medians over 5 runs per cell; stall and wait columns are medians of the
per-run medians, the maximum is over all runs. Records per notification: 9.85
at MTU 247, 18–20 at MTU 517; notifications per connection event over the
whole download (idle events included): 1.5–2.5 at MTU 247, 0.6–0.7 at MTU 517.
All 30 runs: SHA-256 of the phone's records equal to the journal, 0 gaps,
0 CRC errors.

![Pixel 7a download speed by window and MTU, with the share of idle time](img/ackline_window_mtu.png)

*Window × MTU on the Pixel 7a: median download speed of 5 runs per cell; the
label inside each bar is the share of the download during which the
transmitter stood idle with the whole window in flight, waiting for an ACK.
The wait itself is the same at both MTUs; MTU 247 sends a window faster, so
the same wait costs it a larger share.*

**Why every window stalls.** The number of ACKs equals records / W in every
cell (782, 391, 195), although the app is set to acknowledge every 64 or 128
records. An ACK is a write request, and its write response waits in
bluetoothd's queue behind the notifications of the window that this ACK
released; with at most one ACK in flight the app sends the next ACK only after
that response, i.e. after the whole window has gone out. The effective
acknowledgement step is therefore W, and every window ends in a stall of one
ACK turnaround.

**Answer.** H-B is confirmed, H-A is not. The ACK wait is 47–59 ms (median)
at both MTUs — 3–4 connection events at 15 ms — so a smaller MTU does not
shrink it. A window is sent faster at MTU 247 (128 records in about 65 ms
against about 116 ms at MTU 517, from the transmit time without idle), the same
wait is a larger share of each cycle, and W = 128 costs 40.6 % against W = 512
at MTU 247 versus 28.7 % at MTU 517. **For the Pixel 7a: MTU 247 (set on the
device side), W = 512, priority `high`** — 38.9 kB/s, 100,000 records in 62 s.
The price of the larger window is heartbeat latency: the longest Status gap was
0.82 s median, 1.89 s maximum at W = 512 / MTU 247, against 0.63 / 0.67 s at
W = 128 (limit 2 s).

**The original 27–29 % at MTU 517 (P5) reproduced:** 28.7 % here, with
16.7 against 23.4 kB/s (P5: 17.3 against 24.4).

**Runs not counted, with their repeats.** Runs 9 (W 128 / MTU 517), 18 (256 /
517) and 22 (128 / 247) had a link drop in the middle of the download (at
records 9,857, 81,409 and 61,441). The app reconnected and resumed, and
SHA-256 matched, but the throughput is not comparable; each cell was run
again (runs 32–34). Run 31 did not start (the phone's screen was locked) and
was repeated as run 34. A first attempt of the series (03:28) stopped at its fourth
run when the phone dropped off Wi-Fi and adb was lost (that download finished,
but the app's report never arrived); its runs are in the raw data and agree
with the series (22.83 / 21.41 / 38.28 / 15.93 kB/s for 128/247, 256/517,
512/247, 128/517, peripheral socket level). The six trial runs (one per cell, 02:44–02:56) are also
there.

Raw data: `measurements/2026-12-06_window_mtu/` — `runs.csv` (one line per
run, flagged runs included), `summary.json`, `hci/` (per-run HCI statistics),
`peripheral_logs/`, `phone_reports.csv` (the app's reports of the trial runs,
the first attempt, the series and the repeats). Captures are not published:
they contain device addresses.

# Part 2. SK-TDA4VM bench: real J1939 bus → automotive ARM board → BLE → phone

Measured on 23–26 November 2026. The SK-TDA4VM is TI's starter kit for the
**TDA4VM, an automotive processor** of the Jacinto 7 family (ADAS class, Arm
Cortex-A72 for Linux). Here it plays the in-cab device of the ELD prototype;
a Raspberry Pi Zero 2 W with MCP2515 CAN controllers plays the truck. Setup,
wiring and how to repeat: [test-bench.md](test-bench.md),
[board-sk-tda4vm.md](board-sk-tda4vm.md). Tests on a recording of a real
vehicle bus (A1, B4) are not part of this publication.

## Questions and answers

| Question | Answer | Figures | Tests |
| --- | --- | --- | --- |
| Q2. Does the device get engine hours and VIN on request? | Yes: hours in a single frame, VIN by BAM and by RTS/CTS, correct every time | 20/20 for each of the three kinds. Frames sent per request: 1, 1 and 3. Time to answer (median): 1.3 ms, 304 ms, 211 ms | A2, A3, A4 |
| Q3. What happens when the answer fails? | Every failure gives its own result. A partial VIN is never returned; the next normal request succeeds | NACK in 1.3 ms; "no response" after 1250.0 ms; aborts on T1 and T2 and ECU aborts — 25 of 25 as expected; VIN during DM1 sessions — 20/20 | A5, A6, A7 |
| Q4. Do the transmit limits work? | Yes. All four refusals happen before anything is sent | 0 frames sent for 4 refusals | A8 |
| Q5. Is the device silent in listen-only mode? | Yes: in 21 minutes the board sent no frame and did not acknowledge others' frames | board TX 0; without an ACK node the generator went error-passive, with it back to error-active | B1 |
| Q6. How long does bitrate detection take without transmitting? | At most 2.1 s; probing does not disturb other nodes | 250 kbit/s: 10/10, median 61 ms; 500 kbit/s: 10/10, median 1.06 s, max 2.07 s; silent bus: 5/5, 0.82 s after frames appear; generator error-active throughout, board TX 0 | B2 |
| Q7. Does the journal match the bus? | On the synthetic stream yes: every record found on the bus with the same data, no foreign PGNs. The 2 ms timestamp criterion was not confirmed | 4258 records in 10 min, 0 missing, 0 mismatches; intervals at least 500 ms (EEC1) and 1 s; timestamp difference up to 4.5 ms with different clocks on board and Pi | B3 |
| Q8. Can a multi-packet message be received without transmitting? | Yes | 1275 DM1 sessions rebuilt correctly from the journal, 11 broken ones marked by event 10, board TX 0 | B5 |
| Q9. What does leaving listen-only for a request cost? | At most one frame of the stream; the device is an active node for 0.04–0.44 s | 60 of 60 windows succeeded. Test-stream frames (10 ms) lost: entering the window median 1, max 1; leaving median 0, max 1 — a read gap of at most 10 ms against a 500 ms limit. Window length: hours ~40 ms, VIN BAM ~350 ms, VIN RTS/CTS ~250 ms; no answer — 1.28 s | B6, B7 |
| Q10. Can bus reading and request logic move into someone else's process? | Yes: the core depends only on libc and knows nothing about sockets, files or clocks | `libcancore.so`: NEEDED only `libc.so.6`, external functions `memcpy` and `memset`; unit tests pass on x86-64 and aarch64; the SocketCAN port in `can-host` is 381 lines including the queue and sockets | B8 |
| Q11. Latency from bus to phone; do state changes fit in 5 s? | Yes: all 60 state changes in 0.2–4.4 s; a live value reaches the phone in 0.4–0.5 s (median), max 1.3 s | engine off 1.55 s, bus not visible 3.60 s, signal missing 4.21 s (medians); live-value latency p95 1.03 s without a drain and 1.07 s during a drain | V1, V2 |
| Q12. Download speed over Bluetooth 4.2, catch-up after 10 min | 12.5–34.3 kB/s depending on MTU and connection priority; after 10 min without a link the phone catches up in 8–9 s; the filtered stream (~6 records/s) is under 1 % of the download speed | MTU 247 + high 34.3 kB/s (70 s for 100,000 records), 517 + balanced 12.5 kB/s (192 s); catch-up of 4310 records in 8.0–9.2 s | V3, V4 |
| Q13. How much does Wi-Fi on the same module slow BLE down? | It does not. The other way round: a BLE download nearly stops Wi-Fi on the same module | BLE 24.2 → 24.4 kB/s while copying over Wi-Fi; Wi-Fi 0.8–0.9 MB/s without BLE and 0.04 MB/s during the download | V5 |
| Q14. What is lost when processes crash or the board resets? | Agent death — nothing (the `can-host` queue holds the messages); `can-host` death — the frames while it is gone. Instant reboot: only records not yet on disk, and those were never given to the phone | agent: 0 lost, "link lost" in 2.0 s, recovered in 6.8–8.4 s; `can-host`: "bus not visible" in 3.4–3.6 s; 5 × sysrq reboot: the phone continues exactly after the last record on disk, "data fresh" after 25.6–26.5 s | V6 |
| Q15. Does the chain run long without loss or memory growth? | Yes, for 1 hour (shortened from 8 h) | 26,057 records, all acknowledged by the phone; 6/6 request windows; memory growth 0 % for `can-host`, the agent and `bluetoothd` | V7 |
| Q1. Which PGNs appear on a real vehicle bus by themselves? | Not part of this publication (real-vehicle recording) | — | A1 |

## Block A: requests and multi-packet answers

The board transmits from source address 0xF9 through connector J1 (`mcu_mcan0`)
at 250 kbit/s. Only during each test is the port in normal mode; all other
time it is listen-only. The ECU is `ecu-sim` on the Raspberry Pi (address 0x00).
The witness is `candump -L` on the Pi, on the same bus. A background
powertrain traffic generator supplied about 330 frames/s. The number of frames
the board sent is checked two ways: frames from 0xF9 at the witness and the
port's TX counter. They matched in every test.

| Test | Scenario | Result | Sent by the board | Verdict |
| --- | --- | --- | --- | --- |
| A2 | 20 × engine hours | 20/20, 12,345.65 h; median 1.3 ms, max 2.1 ms | 20 | PASS |
| A3 | 20 × VIN, broadcast | 20/20, `TESTVIN0123456789`; median 304 ms, max 401 ms | 20 | PASS |
| A4 | 20 × VIN, addressed | 20/20; median 211 ms, max 215 ms; CTS `11 03 01 FF FF EC FE 00` and EndOfMsgAck `13 12 00 03 FF EC FE 00` — 20/20 at the witness | 60 | PASS |
| A5 | Unknown PGN, then `mute` | NACK in 1.3 ms; "no response" after 1250.0 ms; success after `unmute` | — | PASS |
| A6 | Abort on packet 1 (addressed) and 2 (broadcast); 900 ms and 150 ms pauses; ECU abort — 5 times each, a normal request after each group | 28 results in the expected order; a partial VIN never returned | 57 | PASS |
| A7 | 20 addressed VINs every 950 ms over DM1 by BAM once a second | 20/20 VINs correct; 4 sessions overlapped DM1 at the witness | 60 | PASS |
| A8 | Without `--tx`; PGN 61444; a second 65253 request within 60 s; a request during a session | all four refused before sending | 4 (only the two allowed requests) | PASS |

VIN by BAM takes longer than by RTS/CTS because the ECU sends one BAM at a
time: when a DM1 BAM is running, the VIN waits for it. The sender sets the
pause between BAM packets; the simulator uses 100 ms. Engine hours and VIN
values are synthetic (`ecu-sim`).

Found by the bench:

- **Library bug, fixed.** The ECU aborted the VIN BAM after the second packet and
  immediately started a DM1 BAM from the same address. The first DM1 packet was
  taken as the third VIN packet and gave "sequence error". Under J1939-21 a new
  announcement from the same source replaces the session; it now gives
  "aborted", with a unit test. No unit test had this sequence; the bench caught it.
- **The rate limiter fired on delivery jitter.** Commands came over ssh every
  2.1 s, but one arrived after 1.967 s and the 2 s limiter refused it, as
  designed. The interval counts from `req_start`, not from the command
  sender's schedule; worth remembering when choosing the limit.

## Block B: reading the bus (B1, B2, B3, B5)

Three nodes on the bus. On the Pi's first controller `bus-gen`: EEC1 every
20 ms, CCVS every 100 ms, VD once a second, a test frame with a counter every
10 ms. On the second controller `ecu-sim`: ACK node, DM1 by BAM once a second,
fuel, tachograph and time messages. The board reads the bus through J1 in
listen-only mode: `can-host --bitrate auto` and the agent
`ackline-peripheral --source unix:`. The witness is `candump -L` on the Pi.
Script: `tests/ti_block_b.sh`.

| Test | Scenario | Result | Verdict |
| --- | --- | --- | --- |
| B1 | Stream for 21 min, then `ecu-sim` and its port off for 60 s | Board TX 0, no frame from 0xF9 at the witness. Without an ACK node the generator went error-passive, 15 s after the node came back — error-active | PASS |
| B2 | 10 starts of `can-host` at 250 and at 500 kbit/s; 5 starts on a silent bus with the stream switched on after 30 s | 250: 10/10, median 61 ms, max 68 ms. 500: 10/10, median 1063 ms, max 2071 ms. Silent bus: 5/5, median 817 ms, max 876 ms from the command that starts the stream. Generator error-active throughout, board TX 0 | PASS |
| B3 | Stream for 10 min, journal compared with the witness | 4258 records. All found at the witness, data equal, no PGN outside the whitelist. Shortest interval: EEC1 500 ms, others 1000 ms | PASS for data and filtering; the 2 ms timestamp criterion **not verified** (below) |
| B5 | DM1 by BAM for 21 min, 10 × `dm1 break` | 1286 sessions: 1275 rebuilt from the journal with the correct three codes, 11 incomplete, 11 events 10, no wrong bytes. Board TX 0 | PASS |

Caveats:

- **The run lasted 21 minutes instead of 30** because of a pause calculation error
  in the script. The error is fixed; the 30-minute run was not repeated.
- **The B3 criterion "timestamp difference at most 2 ms" is not verified.**
  2110 of 4258 records differ by more than 2 ms, max 4.5 ms. The witness on the
  Pi has its own clock: −36 ms from the board, drifting over 10 minutes. In a
  30 s run the maximum was 0.7 ms. A strict check needs a witness on the same
  clock, such as a second CAN port of the board; until then the criterion
  stays in "not verified".
- **B5 has eleven events 10 for ten requested breaks.** The eleventh session was
  cut when `ecu-sim` was stopped for B1.
- **The generator's error counters were not recorded:** the MCP2515 driver does
  not expose them. The controller state was recorded instead.

Found by the bench:

- **Bitrate detection bug, fixed.** In the first B2 run one start in ten at
  500 kbit/s never found the bitrate; on repeat, two in eight. Right after the
  port switched to 250 kbit/s one frame left over from the previous bitrate got
  in. The core believed frames were flowing and stayed at 250 for good: a
  controller in error-passive reports no more errors, so the counter never
  reset. Now only valid frames of the current window count. Unit test added.
  After the fix: 30 starts of 30, four of them took about 2 s.
- **The B2 script silently stopped** when the Pi was switched to 500 kbit/s:
  `ip link set up` sometimes fails at the first attempt. Retries added.

## Block B: request window and portability (B6, B7, B8)

`can-host --tx` without the filter, so that the generator's test frame
`18FF00F0` with its running counter (every 10 ms) reaches the journal. Counter
gaps around events 7 and 8 are the read gap of the port mode change. Requests
are sent with `can-host --send "req PGN DST"`.

| Test | Scenario | Result | Verdict |
| --- | --- | --- | --- |
| B6 | 20 requests each through the window: hours, VIN broadcast, VIN addressed; every 5 s | 60 of 60 succeeded. 100 frames sent (20 + 20 + 60), the port TX counter also 100, TX 0 outside windows. Every window marked by events 7 and 8. Test-stream frames lost: entering the window 33 for 60 windows (max 1 per window), leaving 4 (max 1). Largest gap 10 ms | PASS |
| B7 | No answer (`mute`); second request within 60 s; VIN aborted after the first packet | Without an answer the window closed after 1279 ms, port back to listen-only. The second request refused without opening a window. After the abort the window closed after 799 ms with "aborted". Then the ACK node off for 10 s: the board sent nothing, the generator went error-passive | PASS |
| B8 | `readelf`, `nm`, unit tests on two architectures, port size | NEEDED: only `libc.so.6`. Undefined symbols: `memcpy`, `memset`. Unit tests of `libcancore` and `libj1939req`: 2/2 on x86-64 and 2/2 on aarch64. `can_host.c` is 381 lines | PASS |

Found by the bench:

- **The first request frame did not leave.** Right after the port restart (leaving
  listen-only) the socket write failed and the window closed with "send failed".
  `can-host` now retries the send for 100 ms.
- **The RTS/CTS EndOfMsgAck never reached the bus.** The core closed the window
  right after writing the last frame, the port stopped, and the frame stayed
  in the controller. `ecu-sim` logged "no EndOfMsgAck" 20 of 20 times and the
  TX counter showed 80 instead of 100. The VIN was assembled correctly, so the
  request result alone could not show the bug. The core now stays a
  transmitter for 20 ms after the result. After the fix: 20 of 20, TX 100.

## Block V: end to end (bus → board → BLE → Pixel)

Raspberry Pi Zero 2 W (bus), SK-TDA4VM (device), Pixel 7a (app running as a
foreground service). Board: `can-host --bitrate auto` and the agent
`--source unix:`, window W = 256, advertising interval 100 ms. Script:
`tests/ti_block_v.sh`.

| Test | Scenario | Result | Verdict |
| --- | --- | --- | --- |
| V1 | 10 rounds of six generator commands, 20 s apart | 60 of 60 changes found. Median / max: engine off 1.55 / 1.71 s; engine on 0.45 / 0.66 s; bus cut 3.60 / 3.71 s; restored 0.67 / 1.21 s; EEC1 dropped 4.21 / 4.36 s; back 0.28 / 0.37 s | PASS |
| V2 | Live-value latency: 10 min without a drain, then during a 100,000-record drain | Without a drain, 3056 values: median 414 ms, p95 1026 ms, max 1285 ms. During the drain, 983 values: 464 / 1069 / 1335 ms. "Data fresh" never lost. Limit 3500 ms | PASS |
| V3 | Drain of 100,000 records, 3 runs per combination | MTU 517: balanced 12.48 kB/s (30 ms), high 24.56 kB/s (15 ms). MTU 247: balanced 26.31 kB/s, high **34.26 kB/s**. All 12 drains completed | PASS |
| V4 | Phone off for 10 min, 3 times | 4320 / 4308 / 4310 records accumulated; caught up in 8.0 / 8.7 / 9.2 s, continued from the right record, 0 restarts; live values during catch-up no older than 1.69 s | PASS |
| V5 | Drain (high, MTU 517) while copying a file from the board over its Wi-Fi | BLE: 24.21 kB/s without the copy and 24.43 kB/s with it, 0 disconnects. Board Wi-Fi: 0.8–0.9 MB/s without BLE, 0.04 MB/s during the drain (4.8 MB in 112 s) | PASS (BLE) |
| V6 | `kill -9` of `can-host` and of the agent, 5 times each | `can-host`: "bus not visible" after 3.4–3.6 s, "data fresh" 10.8–11.3 s after the kill (10 s pause before the restart). Agent: "link lost" after 1.9–2.1 s by the 2 s rule, "data fresh" after 6.8–8.4 s. No EEC1 frame lost while the agent was dead (largest gap 520 ms = throttling): the `can-host` queue kept them. 6 "process start" events, 0 queue-loss events, 0 gaps or duplicates at the phone | PASS |
| V6, hard | 5 × instant reboot of the board (`echo b > /proc/sysrq-trigger` over the UART, no sync — like a CPU power cut) | Before the fix: in all 5 cases the phone held 19–35 records the disk no longer had, and record numbers were issued again — **FAIL**. After the fix: "link lost" 1.8–2.2 s; "data fresh" 25.6–26.5 s; the phone's START = last record on disk + 1 in all 5 cases (17,881 → 17,882 and so on); journal of 19,780 records without gaps; 0 "records lost" placeholders needed | PASS |
| V7 | 1 hour: stream, phone connected, phone Bluetooth off for 1 min every 20 min, an hours request every 10 min | 26,057 records, all acknowledged; 3 sessions; 0 restarts; request windows 6/6, the board sent 6 frames; 0 queue loss. Memory of `can-host` / agent / `bluetoothd`: 1464 / 4096 / 5304 KB at minute 10 and at the end — growth 0 % | PASS |

Caveats and findings:

- **V7 ran 1 hour instead of 8.** Memory growth over a longer period is not excluded.
- **V6 hard: the cause and the fix.** The agent gave the phone records before they
  reached the disk. After the instant reboot the journal was recovered by CRC
  (torn tails of 8–528 bytes were cut), but 19–35 records the phone had already
  acknowledged were gone, and new records got the same numbers — the phone
  silently dropped them as duplicates. Fix: the agent calls `fdatasync` every
  100 ms and streams only synced records (`--sync-ms`, default 100); if an
  acknowledged number is still beyond the journal end at start-up, the gap is
  filled with event-11 "records lost" placeholders and numbering continues.
  Unit test `test_records_lost_fill`. After the fix there were no torn tails
  either. `kill -9` never produced a "journal recovered" event: it does not cut
  a write in the middle. A process crash and a power cut are different tests.
- **V5 measures the reverse.** Wi-Fi does not hurt BLE; a BLE download nearly
  stops Wi-Fi on the same Intel 8265 module (one antenna, 2.4 GHz). During long
  downloads the router dropped the board and `wpa_supplicant` blocked the
  access point for 10 minutes. For a device with BLE and Wi-Fi on one module:
  do not count on that Wi-Fi during a download.
- **`can-host` death costs every frame while it is gone:** nobody reads the bus.
  A separate bus-reading process needs a watchdog. The app honestly shows
  "bus not visible" meanwhile.
- **V1, first full run — script errors, fixed.** The phone's logcat keeps about
  5 minutes, and only 22 of 60 transitions remained. The command time was
  taken from the Pi's clock, hundreds of ms off the board. Now logcat is
  written to a file from the start, and `bus-gen` sends a marker frame before
  every command, so the board itself timestamps the command.
- **V7 started 18 minutes late:** a waiter in the script found itself through
  `pgrep -f`.
- **The phone's first connection to the board** sometimes succeeds only on the
  2nd–4th attempt (service discovery timeout, `GATT_CONNECTION_TIMEOUT`). The
  app reconnects by itself. Not seen on bench 1; cause not investigated.
- **V3 and the board's agent defaults:** V4 and V5 ran at MTU 517 although
  MTU 247 + high was best: the chain was already running and was not stopped.

## Bugs found by the SK-TDA4VM bench

Nine bugs in the project's own code were found on this bench. None of them was
caught by the unit tests, although every J1939 exchange of the test plan was in
them, typed byte by byte. All are fixed.

| # | Where | What happened | Fix |
| --- | --- | --- | --- |
| 1 | `libj1939req` | The ECU aborted a VIN BAM and immediately started a DM1 BAM from the same address; the first DM1 packet was taken as the next VIN packet ("sequence error") | A new announcement from the same source ends the session as "aborted" (J1939-21); unit test added |
| 2 | `libcancore` | Bitrate detection stuck at 250 kbit/s on a 500 kbit/s bus when one stale frame got in after the port switched | Only valid frames of the current detection window count; unit test added |
| 3 | `libcancore` | Whether a request was allowed was checked against the wrong whitelist: an EEC1 request would have opened a transmit window | Checked against the request whitelist |
| 4 | `can-host` | The first request frame after the port restart (leaving listen-only) failed to send | Send retried for 100 ms |
| 5 | `libcancore` | The window closed before the RTS/CTS EndOfMsgAck left the controller (TX 80 instead of 100; the VIN was still correct) | The core stays a transmitter for 20 ms after the result |
| 6 | `ecu-sim` | Frames of the bus generator from address 0x00 were dropped as the simulator's own, so distance and engine speed from the bus were not read | No filter by source address: the socket does not receive the simulator's own frames anyway (no `CAN_RAW_RECV_OWN_MSGS`) |
| 7 | agent | Without `-L`, Live Data took the first 8 identifiers, including request answers and VIN session frames; the app then expected them regularly and showed "signal missing" | Live Data learns only broadcast messages seen 3 times in a row at most 2 s apart |
| 8 | clients | The learned list of live signals was kept after a peripheral restart | Learned again when `uptime_s` in Status goes down; kept on an ordinary reconnect |
| 9 | agent | After an instant reboot the phone held 19–35 records the disk had lost, and record numbers were issued again (V6) | `fdatasync` every 100 ms and only synced records streamed (`--sync-ms`); "records lost" placeholders as a safety net; unit test `test_records_lost_fill` |

Bugs 7 and 8 were found during a live demonstration on the phone, not in a
numbered test.

## Bench 1 on the board (stage B-0)

Built with the TI SDK (aarch64-oe-linux-gcc 13.3) without warnings. All unit
tests pass on the board. Advertising interval 100 ms.

| Test | Linux central | Pixel 7a |
| --- | --- | --- |
| H1 | PASS: engine off 1.86 s (including ~0.25 s of command delivery over ssh and Wi-Fi), "bus silent" 8.30 s, fresh 0.81 s | PASS: 1.65 s; 8.14 s; 0.70 s |
| H8 | PASS: drain 243 s, never left "data fresh" | PASS: 234 s, never left |

H1–H9 of bench 1 repeated on 25 November with the Pixel after all agent
changes: 9 of 10 passed at once. **H4 is unstable**: in the afternoon 3 runs
failed (largest Status gap during a drain 2.1–4.2 s against a 2 s limit, drain
10–40 % slower); in the evening 5 of 5 passed (0.96–1.05 s), one of them with
the laptop CPU fully loaded. The agent, the app and CPU load are excluded;
btmon shows the gap forms in the peripheral host's queue before the air.
Probable cause: 2.4 GHz interference at that time — not proven. No false
"link lost" was ever shown.

## Differences between the bench and a vehicle device

- **Input connector J1 (`mcu_mcan0`)**, not J5 (`main_mcan0`): same MCAN
  controller and TCAN1046V transceiver.
- **The witness is the Raspberry Pi** (`candump`), not a second port of the board.
  The B6 read gap is measured by the running counter in the test frame, which
  needs no common clock.
- **Bus:** Pi controller 1 (generator, 16 MHz crystal), Pi controller 2 (ECU and
  ACK node, 8 MHz) and J1 of the board; 61 Ω. The non-removable 120 Ω
  terminator on the board's connector differs from a vehicle device.
- **Requests use a fixed source address 0xF9** without address claim. How to pick
  the address on a vehicle is an open question; whether a real ECU answers it
  was not tested.

## What the benches do not prove

- operation with a camera vendor's SDK;
- requests to a real ECU;
- electrical robustness of the input;
- the peripheral role on a real camera's radio module;
- operation on other manufacturers' buses.

# Part 3. Phone-to-server relay

Measured on 6 December 2026: the Pixel 7a relays the journal it receives from
the laptop peripheral (bench 1) to `ackline-server` on a VPS over HTTPS. The
server stores each device's journal in the same 24-byte record format and
answers 200 only after `fsync`; the phone advances its "confirmed by the
server" number only on that answer (`app/lib/relay.dart`, `server/`).

| Test | Scenario | Result | Verdict |
| --- | --- | --- | --- |
| S1 | Download of 100,000 records over BLE (balanced, MTU 517, W = 256) with the relay running | BLE download 100,004 records in 213.7 s; the server confirmed the last record 0.5 s after the download ended. SHA-256 of the device journal, the phone's records and the server's journal equal (`2c352ec8…`) | PASS |
| S2 | Same download with faults (`tests/relay_faults.sh`): server process stopped for 60 s; then 503 answers for 120 s, and during them the app force-stopped and relaunched without reset | 100,004 records; the server's journal byte-identical to the device journal (SHA-256 `1630f6e2…`); 18 retries, 0 duplicates stored; after the relaunch the relay continued from its saved number (42,053), not from 1 | PASS |

Timing in S2, from the phone's log:

- **Server stopped** (nginx answered 502): retries after 1, 2, 4, 8, 16 and
  30 s; first confirmation 9 s after the server came back.
- **503 for 120 s with the app killed in the middle**: the relaunched app
  restored "confirmed 42,053" from its file and kept retrying; first
  confirmation 20 s after the 503 period ended — the 30 s retry ceiling.
- **Catch-up**: 56,000 records confirmed in 30 s after the last fault
  (batches of 2,000 records, 48 kB each).

Not tested: the phone's own network switched off (wireless adb would drop with
it); from the phone's side it is the same "no answer" path as a stopped server.
Recovery delay after an outage is bounded by the 30 s retry ceiling; a shorter
ceiling trades it for more requests during long outages.

## Reproducing

```sh
cmake -S . -B build && cmake --build build -j && ctest --test-dir build
CENTRAL=user@central tests/t3_link_drop.sh      # bench 1
CENTRAL=user@central tests/t4_kill.sh
CENTRAL=user@central tests/t5_matrix.sh
BOARD=user@board SIM_HOST=user@pi tests/ti_block_a.sh   # SK-TDA4VM bench
```

T1 and T2 are single client runs (`--duration 600` against a peripheral at 50
records/s; `--drain` against a 100,000-record `--prefill`). The T1 per-record
trace is in `measurements/t1_trace.csv`. Raw data: [measurements/](../measurements/).

These numbers come from two laptops, one phone and one ARM board. Another
controller, antenna or phone will give different absolute values; the
protocol accepts whatever MTU, interval and PHY the central negotiates.
