# Pitfalls

What cost time on the benches, so that it does not cost yours.

## BlueZ and Linux

- **The peripheral cannot set the link parameters.** BlueZ's D-Bus API gives a
  peripheral no way to request the connection interval or PHY; the central
  decides. A Linux peripheral's kernel also asks for its default 30–50 ms
  right after connecting (L2CAP Connection Parameter Update).
- **Linux central connection parameters are sticky.** The kernel creates them
  for a peer address on the first connection and keeps them for the lifetime
  of the adapter; `main.conf` changes, bluetoothd restarts, `RemoveDevice` and
  adapter power cycles do not apply to that peer until `btusb` is reloaded.
  Compare throughput only at the same interval (check with btmon).
- **`NotifyAcquired` must be exported** on the notifying characteristic,
  otherwise bluetoothd silently uses `StartNotify` and the socket path never
  starts.
- **After a peripheral restart the central's bluetoothd drops the service
  UUID from the cached device** and does not restore it from advertisements.
  A client that scans by UUID alone never finds the peripheral again: remove
  the cached device before scanning and remember its path (`OUT.peer` of
  `ackline-client`; do not delete it between runs).
- **After a controller firmware reset the kernel re-enables advertising with
  empty data.** bluetoothd still reports it active; phones that filter by UUID
  in the controller see nothing. Re-register the advertisement after every
  disconnect and periodically while idle; power-cycle the adapter if that
  fails.
- **A raw HCI Reset behind the kernel's back** leaves the controller without LE
  event masks: later connections hang. Power-cycle the adapter afterwards.
- **Advertising interval decides reconnection time**: 1.28 s default — 5–27 s
  to rediscover; 100 ms — 0.7–2.2 s. Removing the keys from `main.conf` later
  does not reset the kernel value; write explicit values instead.
- **Two peripheral processes** register duplicate services; check that no
  stale one runs before a test.
- `btmgmt info` and `btmgmt advinfo` hung on the bench; avoid them in scripts.

## Android

- **Android keeps the link when the peripheral process dies.** Detect liveness
  with a heartbeat (no notification for 2 s → link lost), not with the
  connection state.
- **A backgrounded app is throttled and then frozen with the link up**: the
  peripheral stops getting ACKs while Status keeps flowing. Run the session in
  a foreground service of type `connectedDevice` with a partial wake lock.
- **An app left running connects to any new peripheral** and acknowledges the
  whole journal. Force-stop it before runs that do not involve the phone.
- **Connection priority sets throughput**: `balanced` ran at 30 ms (12 kB/s),
  `high` at 15 ms (24 kB/s). 2M PHY added nothing.
- **The phone's address changes between connections** (resolvable private
  addresses).
- `flutter_blue_plus` is pinned to 1.36.x: version 2.0 changed the licence.

## Shell scripts

- `pgrep -f` / `pkill -f` with a pattern that also appears in the calling
  shell's command line finds or kills that shell. Use `pgrep -x` or PIDs.
- Under `set -euo pipefail`, a reader that exits early in a pipeline
  (`head`, `grep -m1`, `awk ... exit`) kills the writer with SIGPIPE and the
  script stops silently. Write to a file first, then parse.
- Background jobs over ssh: `cd ... || exit 1; nohup ... > log 2>&1 < /dev/null &`,
  otherwise the ssh channel stays open.
- logcat keeps only a few minutes on a busy phone: stream it to a file from the
  start of a run.

## CAN and the Raspberry Pi simulator

- **Bring MCP2515 ports up one after another.** A concurrent bring-up of two
  controllers on one SPI bus froze a Pi Zero 2 W.
- **Connect MCP2515 modules with the Pi powered off**; hot-plugging browned it
  out.
- **A stale frame after switching bitrate** can make a detector believe the old
  bitrate works (a controller in error-passive stops reporting errors). Count
  only valid frames of the current detection window.
- **At 500 kbit/s the MCP2515 on a Pi Zero loses single frames** on receive
  (SPI overrun); the bus itself shows no errors.
- **A transmitter without an ACK node goes error-passive** — useful to prove
  that a listen-only node acknowledges nothing.
- **After the last frame of a transmit window, wait** (20 ms here) before
  stopping the port, or the frame stays in the controller.
- **The first write after a port restart can fail**; retry for a short time.
- The bus needs about 60 Ω between CAN_H and CAN_L; every SK-TDA4VM connector
  already has 120 Ω.

## Power loss

- `kill -9` and a power cut are different tests. `kill -9` never tore a
  journal record; an instant reboot tore 8–528 bytes and lost unsynced
  records. Stream only records that are already synced, or the phone will hold
  numbers the disk no longer has.
