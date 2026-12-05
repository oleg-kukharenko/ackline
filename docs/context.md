# Context and roadmap

## Why this project exists

In US trucking, the driver's hours of service are recorded by an ELD
(electronic logging device): a device on the diagnostic connector reads the
engine bus, and an app on the phone turns that data into the driver's log.
Many providers build on the same hardware: dozens of solutions in the
[FMCSA ELD registry](https://eld.fmcsa.dot.gov/List) use, for example,
Pacific Track PT30 and PT40 devices or similar devices from other makers.

That makes one engineering task come back again and again: connect the in-cab
device to the phone over BLE, survive radio outages, process crashes and power
cuts, and never lose or repeat a record on the way. Ackline solves it in a
reproducible form and on a device of its own. The chain "J1939 bus → device →
BLE → phone" runs on TI's SK-TDA4VM board (TDA4VM, an automotive processor); a
Raspberry Pi with a bus generator and an engine ECU simulator plays the truck,
and a reference Android app runs on the phone. Every place where data got
lost was found on the bench and measured ([results.md](results.md)). The work
happens on the desk, without a truck.

## Development paths

1. **Telemetry without a log.** The shortest path: engine parameters,
   distance, engine hours and position go to a server for fleet analytics. No
   regulatory requirements; the difficulty is reliable BLE in the background
   and catching up on stored events — exactly what Ackline measures.

2. **The device layer of someone else's ELD.** The same pipeline becomes a
   module in a provider's app that already has the log and the registration.
   The boundary is clear: everything up to the event "data received and
   stored". With a closed device — PT30, PT40 or any similar ELD — this is
   work through the maker's SDK. The development scheme is the same: Ackline
   brings the journal, resume and link-liveness logic, and only the layer that
   takes data from the SDK changes per device.

3. **A full ELD.** Here the project stops being an integration. It adds
   hours-of-service calculation under FMCSA rules, a log with edits,
   unidentified driving, malfunction codes and data transfer to an inspector,
   where the full option is mandatory: web services together with email, or
   Bluetooth together with USB. The regulatory setting changes too. In the
   US the maker still self-certifies the solution, but since December 2025
   [FMCSA reviews each application before it is listed](https://www.fmcsa.dot.gov/newsroom/trumps-department-transportation-streamlines-vetting-process-electronic-logging-devices).
   In Canada
   [both the device and the app are tested by an accredited third party](https://tc.canada.ca/en/road-transportation/electronic-logging-devices/certification-electronic-logging-devices).
   This is months of team work, not a continuation of the prototype.

4. **Other devices.** The architecture is not tied to one model. Similar
   devices on the market work the same way; with devices that have their own
   cellular modem, such as the
   [PT40](https://manualmachine.com/pacifictrack/pt40/10796491-user-manual)
   (LTE Cat-M1/NB), the phone drops out of the chain and only the server side
   remains.

5. **Open hardware.** The adapter's function can be rebuilt on an affordable
   microcontroller, as production devices do: the
   [IOSiX Micro ELD v2](https://fleetmaintenance.com/in-the-bay/diagnostic-and-repair/product/21223431/iosix-micro-eld-version-2-no-ios-1020)
   is, according to a distributor's listing, built on an ESP32. Protocol and
   firmware are then entirely your own — and so is the certification.

6. **Security.** An ELD is a wireless node with access to the truck's bus.
   [Researchers at Colorado State (VehicleSec 2024)](https://www.ndss-symposium.org/wp-content/uploads/vehiclesec2024-47-paper.pdf)
   modified the firmware of an off-the-shelf ELD so that it sent TSC1
   messages requesting zero engine torque, and the engine stopped responding
   to the accelerator. A bench with a bus generator and replay of recordings
   ([CAN-logger](https://github.com/oleg-kukharenko/CAN-logger)) suits both
   testing such scenarios and debugging a filter between the device and the
   bus. Ackline's listen-only mode and request whitelist are such a filter on
   its own side.

The near-term items are listed in the README's Roadmap: an HOS application on
top of certified ELD hardware through its vendor SDK, and the phone-to-server
relay.

## Out of scope

Ackline does not modify the firmware of production devices and does not
reverse-engineer closed protocols. Today the whole chain runs on its own
device; work with third-party devices (PT30, PT40 and similar ELDs) is
planned only through the maker's official interface (SDK), and the bench
replaces everything else.
