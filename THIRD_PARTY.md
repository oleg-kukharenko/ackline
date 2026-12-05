# Third-party components

Ackline's own code is under the Apache License 2.0. It uses the components
below; none is copied into this repository, and no GPL or AGPL code is linked
statically or copied.

## Device and Linux programs (C, C++)

| Package | Version | License | How it is used |
| --- | --- | --- | --- |
| libsystemd (sd-bus, sd-event) | from the distribution / TI SDK sysroot (systemd 255 on Ubuntu 24.04) | LGPL-2.1-or-later | dynamic linking: D-Bus to BlueZ and the event loop of `ackline-peripheral` and `ackline-client` |
| BlueZ (bluetoothd) | 5.72 | GPL-2.0 (daemon), LGPL-2.1 (libraries) | separate process reached over D-Bus; not linked |
| libsocketcan | from the TI SDK sysroot | LGPL-2.1 | dynamic linking by `can-host` (bitrate and mode of the CAN port); not in this repository, copied from the SDK to the board |
| glibc | system | LGPL-2.1 | dynamic linking |

`libcancore` and `libj1939req` depend only on libc.

## Android app (Dart, Kotlin)

Direct dependencies (`app/pubspec.yaml`, versions from `app/pubspec.lock`):

| Package | Version | License | How it is used |
| --- | --- | --- | --- |
| flutter_blue_plus | 1.36.8 (pinned) | BSD-3-Clause | BLE central API |
| crypto | 3.0.8 | BSD-3-Clause | SHA-256 of the received records |
| path_provider | 2.1.5 | BSD-3-Clause | app storage directory |
| device_info_plus | 11.3.0 | BSD-3-Clause | phone model and Android version in reports |
| cupertino_icons | 1.0.8 | MIT | Flutter template asset |
| Flutter SDK | 3.27.4 | BSD-3-Clause | framework |
| flutter_lints (dev) | 5.0.0 | BSD-3-Clause | static analysis |

**Why flutter_blue_plus is pinned to 1.x:** version 1.36.8 and its platform
packages (`flutter_blue_plus_android` 7.0.4, `_darwin` 7.0.3, `_linux` 7.0.3,
`_platform_interface` 7.0.0, `_web` 7.0.2) are under BSD-3-Clause. From 2.0 the
plugin uses its own "FlutterBluePlus License", which is not an OSI-approved
license, and adds a network check at build time.

Transitive packages are BSD-3-Clause, MIT or Apache-2.0, with one exception:
`bluez` 0.8.3 and `dbus` 0.7.12 are under MPL-2.0. They are pulled in by
`flutter_blue_plus_linux` for a Linux desktop build of the app; they are used
unmodified and are not part of the Android build. The full list with versions
is in `app/pubspec.lock`.

Android build: Android Gradle Plugin 8.1.0 and Kotlin 2.1.10 (Apache-2.0);
the Kotlin code uses only the Android SDK.

## Tools

| Package | License | How it is used |
| --- | --- | --- |
| Go standard library | BSD-3-Clause | `tools/dumpstat`, `server/` (no third-party Go modules) |
| TI Processor SDK Linux (toolchain, sysroot) | TI and open-source licenses per component | cross-compiling for the SK-TDA4VM; not distributed here |
