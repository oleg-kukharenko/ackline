# Changelog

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
