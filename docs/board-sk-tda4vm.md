# SK-TDA4VM: the in-cab device of the bench

The SK-TDA4VM is Texas Instruments' starter kit for the **TDA4VM, an
automotive-grade processor** of the Jacinto 7 family, made for ADAS and in-cab
vision systems. It plays the in-cab device of the ELD prototype — the box that
reads the truck's J1939 bus and hands its journal to the driver's phone over
BLE. Using an automotive SoC with the vendor's own SDK and toolchain shows
that the code moves from a laptop to that class of hardware unchanged.

## Board

| Item | Value |
| --- | --- |
| SoC | TI TDA4VM (Jacinto 7): Arm Cortex-A72 cores for Linux plus R5F and DSP cores; Linux sees about 2.1 GB of RAM, the rest is reserved for the DSP/R5F firmware |
| Software | TI Processor SDK Linux Edge AI 11.00.00.08, kernel 6.12.17-ti, U-Boot 2025.01, BlueZ 5.72 |
| Boot | from microSD (switches SW1); login prompt about 17 s after power-on |
| Storage used | microSD 32 GB: BOOT 128 MB, root file system 19 GB, a separate 10 GB data partition (`LABEL=data`, mounted with `nofail`) for the journal and logs |
| Power | USB-C PD on J14, 20 V / 3 A (60 W); a weak supply can cause resets |
| CAN | 4 MCAN controllers with TCAN1046V transceivers; 3-pin 2.54 mm headers: 1 — CAN_H, 2 — GND, 3 — CAN_L; **a non-removable 120 Ω terminator on every connector** |
| Radio | Intel Wireless-AC 8265 (Wi-Fi + Bluetooth 4.2) in the M.2 slot, U.FL antennas; the Bluetooth firmware (`intel/ibt-12-16`) had to be added to the SDK image |
| Debug | serial console (CP2108 USB-UART, 115200), Ethernet, Wi-Fi |

CAN connectors:

| Connector | Interface | On the bench |
| --- | --- | --- |
| J1 ("MCU CAN0") | `mcu_mcan0` | **the input under test**, wired to the bus |
| J2 | `main_mcan9` | unused |
| J5 ("CAN0") | `main_mcan0` | unused (same MCAN and transceiver as J1) |
| J6 | `main_mcan5` | unused |

Both J1 and J5 are labelled "CAN0" in different places; check with
`candump` on all four interfaces in listen-only mode which one sees the bus.

The SDK image lacked `vcan`, `can-j1939` and `can-isotp`; they were built from
the SDK kernel sources with the exact kernel version. `vcan0` is handy for
testing the programs without a bus.

## Build and deploy

The toolchain file uses the TI Processor SDK installed at `/opt/ti-sdk`
(`aarch64-oe-linux-gcc` 13.3, the compiler that built the board's kernel and
root file system; its sysroot has BlueZ, D-Bus, GLib, libsystemd and
libsocketcan).

```sh
cmake -S . -B build-arm64 -G Ninja -DCMAKE_TOOLCHAIN_FILE=deploy/aarch64-ti-sdk.cmake
cmake --build build-arm64
BOARD=user@192.0.2.20 deploy/deploy.sh build-arm64
```

`deploy.sh` streams the binaries over ssh to `/opt/ackline/bin` and
`libcancore.so` to `/opt/ackline/lib`. Copy `libsocketcan.so.2` from the SDK
sysroot to `/opt/ackline/lib` once; the binaries find both through their rpath.
`can-host` needs libsocketcan and is built only with this toolchain. The
whole tree builds without warnings, and all unit tests pass on the board.

## Services

`deploy/ackline-can-host.service` and `deploy/ackline-agent.service` start
the chain at boot:

| Unit | Runs |
| --- | --- |
| `ackline-can-host` | `can-host --if mcu_mcan0 --bitrate auto`; creates `/run/ackline/`; log appended to `/var/lib/ackline/can-host.log` |
| `ackline-agent` | `ackline-peripheral -j /var/lib/ackline/j.bin --source unix:/run/ackline/can.sock` (default `--sync-ms 100`); log in `/var/lib/ackline/agent.log`; starts after `can-host` and bluetooth |

Both restart on failure. `/var/lib/ackline` should be on a partition of its
own (the bench used the 10 GB data partition), so that journal writes never
fill or endanger the root file system.

Set the advertising interval to 100 ms in `/etc/bluetooth/main.conf`
(`deploy/main.conf.example`) and restart bluetoothd.

## How the chain runs

1. `can-host` puts `mcu_mcan0` into listen-only mode and tries 250 and
   500 kbit/s until it has 10 valid frames of the current window.
2. With the bitrate known it passes only the whitelisted PGNs (61444, 65265,
   65217, 65248, 65253, 65260, 65226; `--pgn` adds more), throttles them
   (EEC1 500 ms, others 1 s; BAM sessions unthrottled) and sends the agent
   24-byte messages ([protocol.md](protocol.md)).
3. The agent journals frames and events, computes the frame age and the engine
   state, and serves Status, Live Data and the journal to the phone.
4. A request (only with `--tx`): `can-host --send "req 65253 0"`. The core
   leaves listen-only, sends the request, receives the answer and returns to
   listen-only 20 ms later; the agent journals events 7 and 8.

## Observations

- **Wi-Fi and BLE share the Intel 8265 module and its antenna.** During a long
  BLE download the board's Wi-Fi throughput fell from 0.8–0.9 MB/s to
  0.04 MB/s; the access point dropped the board and `wpa_supplicant` put the
  network on its ignore list for 10 minutes. BLE itself was never affected.
  Recovery over the serial console:
  `wpa_cli -i wlp1s0 bssid_ignore clear; wpa_cli -i wlp1s0 enable_network 0; wpa_cli -i wlp1s0 reassociate`.
  A device with BLE and Wi-Fi on one module cannot count on that Wi-Fi while
  a download runs.
- **The clock is wrong after boot** until NTP synchronises; timestamps taken
  right after a reboot need another reference (the bench used the phone's clock).
- **The first phone connection** sometimes succeeds only on the 2nd–4th
  attempt (service discovery timeout); the app reconnects by itself.
- **MTU 247 is faster than MTU 517 on Bluetooth 4.2 too** (34.3 vs 24.6 kB/s
  at high connection priority): a notification longer than one link-layer
  packet costs a whole connection event.
- **The bus-reading process needs a watchdog.** While `can-host` is down nobody
  reads the bus; the phone shows "bus not visible" in 3.4–3.6 s.
- **Before connecting to a vehicle** remember the board's 120 Ω terminators:
  the vehicle bus is already terminated. See [SAFETY.md](../SAFETY.md).
