# Test benches

Ackline was measured on two benches. Bench 1 isolates the BLE protocol; the
SK-TDA4VM bench runs the whole data path of the ELD prototype on an automotive
ARM board and a real CAN bus. Results: [results.md](results.md).

## Bench 1: BLE protocol (laptops and a phone)

No CAN bus: frames come from the generator built into `ackline-peripheral`.

| Device | Role | Notes |
| --- | --- | --- |
| ThinkPad T495s, Intel Wireless-AC 9260 (Bluetooth 5.1), Ubuntu 24.04, BlueZ 5.72 | peripheral: `ackline-peripheral` | advertising interval 100 ms in `/etc/bluetooth/main.conf` |
| ThinkPad X1 Carbon Gen 8, Intel AX201 (Bluetooth 5.2), Ubuntu 24.04, BlueZ 5.72 | Linux central: `ackline-client`, btmon | `[LE] ConnectionSupervisionTimeout=200` (2 s) |
| Google Pixel 7a, Android 17 | Android central: the app in `app/` | no pairing |

The scenario scripts run on the peripheral host and drive the Linux central
over ssh (`CENTRAL=user@host`, key-based login, passwordless `sudo` for
`btmon` and `btmgmt` there, this repository built in `build/` on both). The
phone is driven over adb (USB or wireless debugging).

```sh
CENTRAL=user@central tests/t3_link_drop.sh   # central adapter off for 30 s mid-drain
CENTRAL=user@central tests/t4_kill.sh        # kill -9 of the peripheral mid-drain
CENTRAL=user@central tests/t5_matrix.sh      # MTU x interval x PHY
CENTRAL=user@central tests/resume_stress.sh  # random fault series
CENTRAL=user@central tests/heartbeat_h.sh h1 # heartbeat scenarios H1-H9
CLIENT=phone tests/heartbeat_h.sh h1         # the same with the Android app
tests/phone_bench.sh 100000 256              # phone drains (P1-P5), then phone_fault.sh / phone_soak.sh
```

Each fault script passes only if the received file is byte-identical to the
peripheral's journal (phone: SHA-256 of the accepted records equals that of
the journal, checked by `app/tool/report_server.dart`).

## SK-TDA4VM bench: bus → device → phone

```text
  Raspberry Pi Zero 2 W ("truck")              SK-TDA4VM ("in-cab device")                Pixel 7a
  ┌───────────────────────────────┐            ┌─────────────────────────────────────┐    ┌──────────┐
  │ CAN 1 (16 MHz): bus-gen       │──┐         │ J1 mcu_mcan0 (TCAN1046V, 120 Ω)     │    │ app      │
  │ CAN 2 (8 MHz):  ecu-sim, ACK  │──┼─ twisted│   │                                 │    │ (fore-   │
  │ witness: candump              │  │  pair   │   ▼                                 │    │ ground   │
  └───────────────────────────────┘  │ 250k    │ can-host (libcancore + libj1939req) │    │ service) │
                                     │ 61 Ω    │   │ SOCK_SEQPACKET                  │BLE │          │
                                     └────────►│   ▼                                 │4.2 │          │
                                               │ ackline-peripheral --source unix:   │◄──►│          │
                                               └─────────────────────────────────────┘    └──────────┘
```

| Device | Role |
| --- | --- |
| SK-TDA4VM (TI TDA4VM, an **automotive** Jacinto 7 processor) | the in-cab device: `can-host` reads the bus, the agent keeps the journal and serves BLE. Details: [board-sk-tda4vm.md](board-sk-tda4vm.md) |
| Raspberry Pi Zero 2 W with two MCP2515 CAN controllers | the truck: `bus-gen` streams J1939 traffic, `ecu-sim` is the engine ECU at 0x00 and the bus's ACK node. Details: [sim/README.md](../sim/README.md). The same hardware runs [CAN-logger](https://github.com/oleg-kukharenko/CAN-logger), a J1939 logger that also generates and simulates any bus (J1939, J1962, body bus and others) |
| Google Pixel 7a | the driver's phone |
| Linux laptop | build host, scenario scripts |

### Bus wiring

- One twisted pair, three nodes: Pi controller 1 (`bus-gen`), Pi controller 2
  (`ecu-sim`), board connector J1. 250 kbit/s.
- **Termination: about 60 Ω in total, measured 61 Ω.** One 120 Ω terminator
  on the Pi side and the board's own 120 Ω (every CAN connector of the
  SK-TDA4VM has a non-removable 120 Ω terminator). Measure between CAN_H and
  CAN_L with everything powered off; 60 ± 5 Ω is fine. Without a terminator
  on the Pi's bus side the bus does not work (verified: 0 of 20 frames, both
  controllers error-passive).
- Board connectors are 3-pin 2.54 mm headers: 1 — CAN_H, 2 — GND, 3 — CAN_L.
- Without an ACK node a transmitter goes error-passive: that is how the bench
  proves the board in listen-only mode acknowledges nothing (B1).

### Start-up order

1. Pi: bring the CAN ports up at 250 kbit/s one after another and start
   `bus-gen` and `ecu-sim` (systemd units in `deploy/`, or by hand, see
   `sim/README.md`).
2. Board: power on; `ackline-can-host` and `ackline-agent` start at boot
   (`deploy/*.service`). `can-host` reports `bitrate found: 250000` within
   about 0.1 s of frames appearing.
3. Phone: start the app; the state goes to `data fresh`.

### Scenario scripts

All need `BOARD=user@board` and `SIM_HOST=user@pi` (ssh with key-based
login, passwordless `sudo` for `ip link` on the Pi). The simulator's programs
and FIFOs are expected in `ackline-sim/` under the Pi user's home, and the
Pi's CAN ports are expected under the names `hat0` (generator, `bus-gen`) and
`modb` (ECU, `ecu-sim`). Name them with a udev rule by SPI device, e.g.
`SUBSYSTEM=="net", ACTION=="add", KERNELS=="spi0.0", NAME="hat0"` — kernel
`canN` numbers change with probe order.

| Script | Tests |
| --- | --- |
| `tests/ti_block_a.sh` | A2–A8: requests and multi-packet answers through `j1939-req` |
| `tests/ti_block_b.sh main\|b2\|b6\|b7\|b8` | B1, B3, B5 in one run; B2 bitrate detection; B6 read gap of the request window; B7 window limits; B8 portability |
| `tests/ti_block_v.sh v1..v7` | V1–V7 with the phone: state changes, live-value latency, throughput, catch-up, Wi-Fi, `kill -9`, endurance |
| `tests/ti_v6_hard.sh` | V6 with instant reboots of the board (sysrq over the serial console; `CONSOLE_IN` = FIFO feeding the UART) |
| `PERIPH_HOST=user@board tests/heartbeat_h.sh` | bench-1 scenarios H1–H9 with the peripheral on the board |

Every script writes its files with `SHA256SUMS` under
`build/ti-stand/<date>/<test>/`.

### Timing across machines

Clocks differ between the Pi, the board and the phone (the board's clock is
wrong right after a reboot until NTP catches up). The scripts therefore avoid
cross-machine timestamps:
- `bus-gen` puts a marker frame `18FF01F0` on the bus before every command,
  so the board timestamps the command itself;
- the B6 read gap is measured by the running counter in the test frame
  `18FF00F0`;
- after a reboot, event times are taken from the phone's own clock.

### 500 kbit/s

The Pi's ports can be switched to 500 kbit/s for B2 (only in kernel memory,
until reboot). Bit timing seen: 16 MHz controller sample point 0.875; 8 MHz
controller 250 ns quanta, sample point 0.750; board 0.875. At 500 kbit/s the
MCP2515 on the Pi loses single frames on receive (SPI overrun on a Pi Zero),
while the bus itself shows no errors.
