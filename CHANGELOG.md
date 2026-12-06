# Changelog

## Unreleased

- Phone-to-server relay: `ackline-server` (Go, standard library) and the app's
  relay queue; byte-identical under server stop, 503 and app kill.
- Measurement only: the peripheral logs window stalls and ACK latency per
  download; `tools/hci_window_stats.py` measures the same at HCI level.
- Results: window × MTU matrix on the Pixel 7a, 5 runs per cell
  (`measurements/2026-12-06_window_mtu/`); MTU 247 + W = 512 + `high` is the
  fastest phone combination (38.9 kB/s).
- App: no debug banner; README and docs figures have captions; bench photo and
  app screenshots added.

## v0.1.0 — first public release

- BLE peripheral (`ackline-peripheral`) and Linux central (`ackline-client`)
  with the journal, START/ACK window protocol, Status heartbeat, Live Data and
  time anchors.
- Durable streaming: only records synced to disk are served (`--sync-ms`),
  "records lost" placeholders as a safety net.
- Android app (Flutter, foreground service) with an independent
  implementation of the format.
- Portable bus-reading core `libcancore` and request library `libj1939req`
  (C11, libc only), `can-host` on SocketCAN, `j1939-req` tool.
- Raspberry Pi bus simulator (`bus-gen`, `ecu-sim`).
- Test scripts and results of bench 1 and the SK-TDA4VM bench.

Formerly developed as JRNL-PROTO.
