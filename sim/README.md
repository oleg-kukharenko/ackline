# Raspberry Pi bus simulator: bus-gen and ecu-sim

Two small C11 programs that turn a Raspberry Pi with two MCP2515 CAN
controllers into "the truck" of the SK-TDA4VM bench
([docs/test-bench.md](../docs/test-bench.md)). Both need only libc and
SocketCAN and are built on the Pi itself:

```sh
gcc -std=c11 -O2 -Wall -Wextra -o bus-gen bus_gen.c
gcc -std=c11 -O2 -Wall -Wextra -o ecu-sim ecu_sim.c
```

Bring the ports up at 250 kbit/s one after another (a concurrent bring-up of
two MCP2515 on one SPI bus froze a Pi Zero 2 W), then:

```sh
./bus-gen --if can0 --ctl ackline-sim/bus-gen.ctl
./ecu-sim --if can1 --ctl ackline-sim/ecu-sim.ctl
```

or install the binaries in `/opt/ackline-sim` and use the systemd units
`deploy/ackline-bus-gen@.service` and `deploy/ackline-ecu-sim@.service`
(instance = CAN interface). Each program writes one log line per event,
`<epoch ms> <text>`, and reads commands from its FIFO, one per line:
`echo "engine off" > ackline-sim/bus-gen.ctl`.

## bus-gen — J1939 traffic

| Message | PGN | Identifier | Period |
| --- | --- | --- | --- |
| EEC1, engine speed | 61444 | `0CF00400` | 20 ms |
| CCVS, wheel speed | 65265 | `18FEF100` | 100 ms |
| VD, distance (integrated from speed) | 65248 | `18FEE000` | 1 s |
| test frame with a running 32-bit counter in bytes 1–4 (read gaps are counted from it) | — | `18FF00F0` | 10 ms |

A marker frame `18FF01F0` goes on the bus before every command, so the
receiver can timestamp the command itself.

Commands: `engine off [DELAY_MS]` (speed to 0 in 1 s; the bus goes silent
DELAY_MS later, default 3000, -1 = never), `engine on`, `bus cut`,
`bus restore`, `drop ID`, `undrop ID` (hex), `seq on|off`.

## ecu-sim — engine ECU at address 0x00 and the bus's ACK node

Answers requests (PGN 59904):

| Requested | PGN | Answer |
| --- | --- | --- |
| engine hours | 65253 | single frame `18FEE500 81 C4 03 00 FF FF FF FF` = 12,345.65 h |
| VIN | 65260 | `TESTVIN0123456789`: BAM on a broadcast request, RTS/CTS on an addressed one |
| distance (VD) | 65248 | the last VD seen on the bus, else 123,456 km |
| distance (VDHR) | 65217 | the same total in 5 m units |
| anything else | — | NACK (PGN 59392) when addressed, silence when broadcast |

Sends DM1 (PGN 65226) once a second: three codes through BAM, or one code in
a single frame after `dm1 short`. With `std on`: LFE 65266 (100 ms), LFC 65257,
IO 65244, VDHR 65217 (1 s) from 0x00, TCO1 65132 (50 ms) and TD 65254 (1 s)
from the tachograph at 0xEE, values following EEC1 and CCVS on the bus.

Commands: `mute`, `unmute`, `vin break N`, `vin slow MS`, `vin abort`,
`dm1 short|long|break|off|on`, `hours run|fixed`, `std on|off`.

All values (VIN, hours, distance) are synthetic.
