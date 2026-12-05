# Security

## Pairing and encryption are not implemented

Ackline's BLE service uses no pairing, no bonding and no encryption. **Any
device in radio range can connect, read the journal and send Control
commands.** This is part of the design of this research prototype, which
measures the transport; a production ELD needs an authenticated, encrypted
link (LE Secure Connections pairing, or application-level authentication)
before carrying driver or vehicle data.

Other limits worth knowing:

- one client at a time, without authorisation of that client;
- the journal on the device is a plain file;
- the bench scripts assume key-based ssh to test machines.

## Reporting a vulnerability

Use GitHub's private vulnerability reporting for this repository
("Security" tab → "Report a vulnerability"). Please do not open a public issue
for a vulnerability.
