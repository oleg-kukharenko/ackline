# Contributing

- **Open an issue before a large pull request**, so that the approach can be
  agreed first.
- **Tests must pass:** `cmake -S . -B build && cmake --build build && ctest --test-dir build`
  and `cd app && flutter analyze && flutter test`.
- **Add an SPDX header** to every new source file:
  `SPDX-License-Identifier: Apache-2.0`.
- **Reference vectors are written by hand.** Expected bytes of records, Status
  and Control messages in `tests/test_proto.cpp` and
  `app/test/protocol_test.dart` are assembled byte by byte from the tables in
  `docs/protocol.md`, with the CRC computed independently. Never generate them
  with the code under test: shared code cannot catch its own mistakes.
- **Results are not tuned.** If you report measurements, include failures and
  reruns as they happened, the hardware and the link parameters (from btmon).
- Code, comments and documentation are in English.

Results from other phones and other BLE controllers are especially welcome:
throughput at `high` priority, MTU 247 against 517, and how the foreground
service behaves on your Android version.
