# Security

## Pairing and encryption are not implemented

Ackline's BLE service uses no pairing, no bonding and no encryption. **Any
device in radio range can connect, read the journal and send Control
commands.** This is part of the design of this research prototype, which
measures the transport; a production ELD needs an authenticated, encrypted
link (LE Secure Connections pairing, or application-level authentication)
before carrying driver or vehicle data.

**Planned:** LE Secure Connections pairing with bonding, so that only the
driver's phone can read the journal, plus authentication of the client at the
application level. It is deferred because the prototype measures the transport
first: pairing changes the reconnection path, and its cost has to be measured
on its own rather than mixed into the resume numbers.

**Phone to server.** The relay uses HTTPS and a bearer token. In this version
the token is set at build time and shared by all phones of a build; a
production setup needs a token per phone, issued at registration and
revocable. The server accepts records only from holders of a token and stores
nothing it cannot verify (CRC, consecutive numbers).

Other limits worth knowing:

- one client at a time, without authorisation of that client;
- the journal on the device is a plain file;
- the bench scripts assume key-based ssh to test machines.

## Reporting a vulnerability

Use GitHub's private vulnerability reporting for this repository
("Security" tab → "Report a vulnerability"). Please do not open a public issue
for a vulnerability.
