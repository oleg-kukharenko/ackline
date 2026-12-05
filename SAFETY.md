# Safety

Ackline is research for ELD (electronic logging device) prototypes. It is
**not a certified ELD and not a replacement for one**. It can transmit on a
vehicle bus. Read this before connecting anything to a vehicle.

## What the device can send

- **Transmission is off by default.** Without `--tx`, `can-host` keeps the CAN
  port in listen-only mode: it sends no frame and acknowledges no frame. On the
  bench this was verified for 21 minutes on a live bus (test B1).
- **Requests only from a whitelist.** With `--tx` the only frames allowed are
  requests (PGN 59904) for engine hours (65253) and VIN (65260), plus the
  transport-protocol frames needed to receive a multi-packet answer (CTS,
  EndOfMsgAck). `--allow` adds a PGN to the whitelist; think before using it.
- **Rate limit.** One request per PGN per 60 s; one request window at a time.
- **Every refusal happens before anything is sent** (wrong PGN, too soon,
  busy, transmission disabled): the bench counted 0 frames for 4 refusals (A8).
- **A request window is short.** The port leaves listen-only for one request
  and returns 20 ms after the result, or after 2 s without an answer.

## Known limits

- **Source address 0xF9 without address claim.** Requests are sent from a fixed
  address and the device does not take part in J1939 address claiming. This was
  not tested against a real ECU: whether a real ECU answers, and whether another
  node already uses 0xF9, is unknown.
- **Termination.** Every CAN connector of the SK-TDA4VM has a non-removable
  120 Ω terminator. A vehicle bus is already terminated (about 60 Ω); adding
  120 Ω lowers it to about 40 Ω. Remove the terminator or connect through an
  isolating interface.
- **Electrical robustness** of the input (transients, ground offsets, 24 V
  systems) was not tested.
- **Bitrate detection** listens only, but a wrong manual `--bitrate` on a
  port in normal mode produces error frames on the bus. Use `--bitrate auto`.

## Connecting to a vehicle

At your own risk:

- only on a stationary vehicle, engine off or idling, parking brake set;
- only with the vehicle owner's permission;
- start with transmission off (no `--tx`) and confirm with the port's TX
  counter that nothing is sent;
- never on a vehicle in traffic.

The authors accept no liability for damage to vehicles, equipment or data
(see LICENSE, sections 7 and 8).
