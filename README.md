# Ackline ELD

**A J1939 journal that survives power loss and reaches the driver's phone over BLE byte for byte — measured under 340 random faults (300 with a Linux central, 40 with an Android phone).**

Ackline ELD is research for **ELD (electronic logging device) prototypes**: the
data path of an in-cab device that listens to a truck's J1939 bus, keeps a
journal on disk and hands it to the driver's phone over Bluetooth LE — without
losing or repeating a record, and telling "engine off", "bus not visible" and
"link lost" apart within 5 seconds. It is a reference for integrators who build
on certified ELDs and need a reliable link from the in-cab device to the
driver's phone, which relays the data to the fleet server — and the relay
from the phone to the server is part of the project too.

![Architecture: Raspberry Pi as the truck, SK-TDA4VM automotive board as the in-cab device, Android phone](docs/img/ackline_architecture.png)

*Figure 1. The data path on the hardware bench. A Raspberry Pi plays the truck
(J1939 stream and an engine ECU answering requests); the SK-TDA4VM automotive
board is the in-cab device: it reads the bus in listen-only mode, journals the
frames and serves them over BLE; the Android phone downloads the journal and
relays it to the fleet server over HTTPS.*

| Measured | Result |
| --- | --- |
| 300 random faults in one transfer (adapter off, `kill -9` and SIGTERM of the peripheral, `kill -9` of the client), 1 h 45 min | 315,312 records, byte-identical, no manual action |
| Download to Android (Pixel 7a), laptop peripheral | 11.9–13.3 kB/s at `balanced`, 24.4–24.7 kB/s at `high` connection priority; 38.9 kB/s with MTU 247, W = 512, `high` (median of 5) |
| Download from the automotive SK-TDA4VM board (Bluetooth 4.2) | 12.5–34.3 kB/s; best MTU 247 + `high` |
| State changes on the phone, bus → board → phone, 60 transitions | 0.2–4.4 s, limit 5 s |
| Listen-only on a live 250 kbit/s bus, 21 min | 0 frames transmitted, nothing acknowledged |
| Instant reboot of the board, 5 times | the phone continues exactly after the last record on disk; no number issued twice |
| Relay phone → server over HTTPS with the server stopped 60 s, 503 for 120 s and the app killed | server journal byte-identical to the device journal, 100,004 records |

Not a certified ELD and not a replacement for one. See [What it does not do](#what-it-does-not-do) and [SAFETY.md](SAFETY.md).

## Why

Many ELD providers build on the same in-cab hardware and face the same
task: move the data from the device to the driver's phone over BLE without
losing it, whatever breaks. The market context, six development paths (from
fleet telemetry to a full ELD, other devices, open hardware and security) and
the scope: [docs/context.md](docs/context.md).

An in-cab device of an ELD system has three jobs that look simple and are not:

1. **Hand over the whole journal, whatever breaks.** The radio fades, the
   device process crashes, Android freezes the app in the background, BlueZ
   caches stale services, the power goes. Each of these was hit on the bench
   and each lost or duplicated data before it was fixed.
2. **Tell the driver what is happening within seconds.** Android keeps the
   link open when the peripheral process is dead, and a multi-minute download
   hides the live state behind the backlog. Liveness has to come from a
   heartbeat, and live values need their own path.
3. **Read the truck's bus without touching it** — and still ask the engine ECU
   for engine hours and VIN. One stray frame or acknowledgement on someone
   else's bus is interference.

## How it works

1. The device journals 24-byte records (CAN frame with 29-bit ID and DLC,
   device event or time anchor; CRC-16) in an append-only file, syncs it every
   100 ms and serves only synced records.
2. The phone subscribes and sends **START** with the record after the last one
   it holds; the device streams within a window W past the last **ACK**. The
   client's START is the source of truth for resume.
3. A gap or a CRC error makes the client restart from the expected record;
   any disconnect ends in a reconnect and START from the next record.
4. A **Status** heartbeat every 500 ms carries the frame age, bus state, engine
   state and uptime; **Live Data** carries fresh copies of up to 8 signals
   during a download. No notification for 2 s → "link lost".
5. On the bus side, a portable C core reads in listen-only mode, detects
   250/500 kbit/s without transmitting, filters and throttles the PGNs, and
   opens a short, whitelisted request window for engine hours and VIN.
6. The phone relays the journal to the server over HTTPS by the same rule:
   a batch leaves the phone's queue only after the server confirms it is on
   disk; without an answer the same batch is sent again.

Details: [docs/protocol.md](docs/protocol.md).

![Protocol: START, window, cumulative ACK, restart from the expected record, Status heartbeat](docs/img/ackline_protocol.png)

*Figure 2. The download protocol. The phone's START names the first record it
does not hold; the device sends at most W records past the last cumulative ACK;
after a gap, a CRC error or a reconnect the phone simply sends START again. The
Status heartbeat every 500 ms is what tells the phone the device is alive.*

### The phone app

| ![Live stream: data fresh, engine speed and wheel speed](docs/img/app_live.png) | ![Download and relay: MTU, window, counters, records confirmed by the server](docs/img/app_relay.png) | ![Engine switched off: the app shows "engine off, bus silent"](docs/img/app_engine_off.png) |
| --- | --- | --- |
| *Figure 3a. Live stream after the download: "data fresh" comes from the Status heartbeat (frame age 0.5 s); engine and wheel speed from the Live Data path, 1 s old.* | *Figure 3b. Connection and counters during a download: negotiated ATT MTU 517, window W = 256 with an ACK every 128 records, 10.2 records per notification, and the relay's "Confirmed by server" counter following the download.* | *Figure 3c. Engine switched off on the simulated bus: within seconds the app shows "engine off, bus silent" (engine speed 0 rpm, last frame 4.8 s ago) — a state, not a lost link.* |

Screenshots: Pixel 7a, Android 17, laptop peripheral with the built-in
generator (synthetic data). Total distance, engine hours and VIN are empty
because the generator does not send those PGNs.

## What is in the repository

| Path | What | Language |
| --- | --- | --- |
| `src/peripheral/` | `ackline-peripheral`: BLE GATT peripheral on BlueZ (sd-bus, one sd-event loop, notifications through `AcquireNotify`, no third-party BLE library), journal, heartbeat, Live Data | C++17 |
| `src/client/` | `ackline-client`: Linux central for tests — resume, CRC and continuity checks, state machine, measurements | C++17 |
| `app/` | Android app (central) running as a foreground service; independent implementation of the format | Flutter, Kotlin |
| `src/cancore/` | `libcancore`: bus-reading core — bitrate detection without transmitting, PGN filter, throttling, BAM tracking, request window; depends only on libc | C11 |
| `src/j1939req/` | `libj1939req`: one bounded request (PGN 59904) and its answer — single frame, BAM, RTS/CTS; NACK and timeouts; whitelist and rate limit; libc only. `j1939-req` command-line tool | C11 |
| `src/canhost/` | `can-host`: the core on SocketCAN, feeding the agent through a socket | C11 |
| `server/` | `ackline-server`: receives the journal relayed by the phone over HTTPS, stores it per device in the same record format, answers only after `fsync`; standard library only | Go |
| `sim/` | `bus-gen` and `ecu-sim`: a Raspberry Pi playing the truck (J1939 stream, engine ECU answering hours and VIN, DM1, fault commands) | C11 |
| `tools/dumpstat/` | statistics of a `candump -L` recording: PGNs, periods, requests, transport sessions | Go |
| `tests/` | 6 unit-test suites (`ctest`) and the scenario scripts of every test | C, C++, bash |
| `deploy/` | systemd units, SDK toolchain file, deploy script, `main.conf` fragment | — |
| `docs/` | protocol, test benches, board, results, pitfalls, usage | — |
| `measurements/` | raw data behind the results | — |

## Quick start (bench 1: two Linux machines)

Ubuntu 24.04 on both machines, Bluetooth LE adapter, BlueZ:

```sh
sudo apt install build-essential cmake pkg-config libsystemd-dev bluez
cmake -S . -B build && cmake --build build -j && ctest --test-dir build
```

```sh
./build/ackline-peripheral -j /var/tmp/j.bin       # peripheral: journal + generator, 50 records/s
./build/ackline-client --duration 60 -o rx.bin      # central: live stream for 60 s, RESULT and HEARTBEAT lines
echo "engine off" > /var/tmp/j.bin.ctl              # peripheral: the central shows "engine off" within 2 s
```

A drain of a prepared journal: `ackline-peripheral -j /var/tmp/t2.bin --prefill 100000`,
then `ackline-peripheral -j /var/tmp/t2.bin -r 0` and `ackline-client --drain -o rx.bin`;
`cmp rx.bin /var/tmp/t2.bin` must print nothing. No root is needed on the peripheral.

The Android app:

```sh
cd app && flutter test && flutter build apk --debug
adb install -r build/app/outputs/flutter-apk/app-debug.apk
```

Options, scenario scripts and the phone test harness: [docs/usage.md](docs/usage.md).

## Hardware bench

The full data path runs on the **SK-TDA4VM, TI's starter kit for the TDA4VM
automotive processor**, on a real 250 kbit/s J1939 bus. A Raspberry Pi Zero 2 W
with two MCP2515 controllers plays the truck, a Pixel 7a the driver's phone.
Wiring, termination, start-up and scripts: [docs/test-bench.md](docs/test-bench.md);
the board: [docs/board-sk-tda4vm.md](docs/board-sk-tda4vm.md).

![Bench 2: the truck simulator in its enclosure connected by a CAN cable to the SK-TDA4VM board](docs/img/bench2_photo.jpg)

*Figure 4. Bench 2. Left: the truck simulator — a Raspberry Pi Zero 2 W with
MCP2515 CAN controllers in an enclosure, generating the J1939 stream and
answering requests as the engine ECU. The twisted pair is the 250 kbit/s CAN
bus. Right: the SK-TDA4VM board (TDA4VM automotive processor) as the in-cab
device; the antenna belongs to its Wi-Fi/Bluetooth module, which serves the
journal to the phone over BLE.*

The truck side can also be built with
[CAN-logger](https://github.com/oleg-kukharenko/CAN-logger), a two-bus CAN
device on a Raspberry Pi Zero 2 W that works as a J1939 logger and also as a
generator and simulator of any bus (J1939, J1962, body bus and others) with
an ECU simulator and replay; `sim/` here is the minimal simulator the
measurements were made with.

## Results

All tests, with failures and reruns as they happened:
[docs/results.md](docs/results.md). **All data in these results are
synthetic** — the peripheral's built-in generator, `bus-gen` and `ecu-sim`.
Tests on a real-vehicle recording are not part of this publication. Among the
results:

- **V6 failed first.** After instant reboots of the board the phone held 19–35
  records the disk no longer had, and numbers were issued again. Streaming
  only synced records fixed it; `kill -9` had never shown the problem.
- **MTU 247 beats MTU 517** on both peripheral controllers and on the phone
  (38.9 against 23.4 kB/s at W = 512, `high`, median of 5 runs): a
  notification longer than one link-layer packet costs a whole connection
  event. On Android 17 the phone negotiates 517 itself, so the limit has to be
  set on the device side.
- **A small window costs more at MTU 247, not less** (W = 128: −40.6 %
  against −28.7 % at MTU 517). The phone's ACK arrives 47–59 ms after a window
  at both MTUs and, with one ACK in flight, only once per window; MTU 247 sends
  the window faster, so the wait weighs more. Recommended for the Pixel 7a:
  MTU 247, W = 512, `high`.
- **H4 is unstable**: the heartbeat gap during a download exceeded 2 s in three
  afternoon runs and stayed near 1 s in five evening runs; probably 2.4 GHz
  interference, not proven.
- **B3's 2 ms timestamp criterion is not verified**: the witness had its own
  clock (differences up to 4.5 ms); data and filtering passed.
- **The bench found 9 bugs the unit tests did not** — all nine are listed in
  [docs/results.md](docs/results.md#bugs-found-by-the-sk-tda4vm-bench).

![Pixel 7a download speed by window and MTU, with the share of idle time](docs/img/ackline_window_mtu.png)

*Figure 5. Download speed on the Pixel 7a by window W and ATT MTU (median of 5
runs per cell, 100,000 records, priority `high`). Inside each bar: the share of
the download the transmitter stood idle waiting for an ACK. Details:
[docs/results.md](docs/results.md#android-window--mtu-matrix-5-runs-per-cell-6-december-2026).*

Pitfalls worth knowing before you build something similar: [docs/pitfalls.md](docs/pitfalls.md).

## Roadmap

- An HOS (hours of service) application for Android and iOS on top of
  certified ELD hardware through its vendor SDK, reusing Ackline's journal,
  resume and heartbeat design. The scheme is the same for any such device;
  only the layer that takes data from the SDK changes.
- Longer-term paths and their trade-offs: [docs/context.md](docs/context.md).

## What it does not do

- **No pairing and no encryption yet.** Any device in range can read the
  journal. Planned: LE Secure Connections pairing with bonding; deferred so that
  its cost is measured separately. See [SECURITY.md](SECURITY.md).
- One client at a time; no journal rotation.
- No iOS client (not built: no macOS host).
- No OBD-II or J1587.
- Requests were not tested against a real ECU: they use a fixed source
  address 0xF9 without address claim, and whether a real ECU answers it is
  unknown.
- Not a certified ELD.

## Safety

The device can transmit on a vehicle bus (PGN 59904 requests). Transmission is
off by default; only whitelisted PGNs (65253, 65260) may be requested, at most
once per 60 s, and every refusal happens before anything is sent. Every CAN
connector of the SK-TDA4VM has a non-removable 120 Ω terminator. Connecting to
a vehicle bus is at your own risk, only on a stationary vehicle and with the
owner's permission. Read [SAFETY.md](SAFETY.md) first.

## License

[Apache License 2.0](LICENSE). Third-party components: [THIRD_PARTY.md](THIRD_PARTY.md).
Copyright 2026 Oleg Kukharenko.
