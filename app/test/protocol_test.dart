// SPDX-License-Identifier: Apache-2.0
// Reference vectors shared with the C++ tests (tests/test_proto.cpp), written
// out as hex strings rather than produced by the code under test.

import 'package:flutter_test/flutter_test.dart';
import 'package:ackline/protocol.dart';

List<int> hex(String s) {
  final clean = s.replaceAll(RegExp(r'\s'), '');
  return [for (var i = 0; i < clean.length; i += 2) int.parse(clean.substring(i, i + 2), radix: 16)];
}

// docs/protocol.md; the same four vectors as tests/test_proto.cpp.
// Frame, DLC 8: seq=1, ts=1763700000123, id=0x0CF00401 (EEC1 from 0x01), data=01..08
final record1 = hex('01000000 7B45B6A49A81 0104F00C 0102030405060708 18FD');
// Frame, DLC 3: Request (PGN 59904) 0xF9 -> 0x00 for PGN 65260, padding 0xFF
final request3 = hex('02000000 FA45B6A49A31 F900EA18 ECFE00FFFFFFFFFF C8B0');
// Event "process start" (type 1, code 1), counter 7
final eventStart = hex('03000000 E848B6A49A01 01000020 0700000000000000 4A9B');
// Time anchor (type 2), client time 1763700001999
final anchor = hex('04000000 D04CB6A49A01 00000040 CF4CB6A49A010000 D312');

List<int> packet(int first, int count) {
  // Builds records for the receiver tests by patching seq into record1 and
  // recomputing the CRC with the function under test (the CRC itself is
  // pinned by the vectors above).
  final out = <int>[];
  for (var s = first; s < first + count; s++) {
    final r = List<int>.of(record1);
    for (var i = 0; i < 4; i++) {
      r[i] = (s >> (8 * i)) & 0xFF;
    }
    final crc = crc16CcittFalse(r, 0, 22);
    r[22] = crc & 0xFF;
    r[23] = crc >> 8;
    out.addAll(r);
  }
  return out;
}

void main() {
  test('CRC-16/CCITT-FALSE check value', () {
    expect(crc16CcittFalse('123456789'.codeUnits), 0x29B1);
    expect(crc16CcittFalse(const []), 0xFFFF);
  });

  test('frame, DLC 8, non-zero source address', () {
    final r = decodeRecord(record1)!;
    expect(r.seq, 1);
    expect(r.timestampMs, 1763700000123);
    expect(r.type, typeFrame);
    expect(r.dlc, 8);
    expect(r.id, 0x0CF00401);
    expect(r.priority, 3);
    expect(r.pgn, 0xF004);
    expect(r.sourceAddress, 0x01);
    expect(r.data, [1, 2, 3, 4, 5, 6, 7, 8]);
    expect(r.wellFormed, isTrue);
  });

  test('frame, DLC 3: Request', () {
    final r = decodeRecord(request3)!;
    expect(r.seq, 2);
    expect(r.timestampMs, 1763700000250);
    expect(r.type, typeFrame);
    expect(r.dlc, 3);
    expect(r.id, 0x18EA00F9);
    expect(r.priority, 6);
    expect(r.pgn, 59904); // PDU1: destination byte is not part of the PGN
    expect(r.sourceAddress, 0xF9);
    expect(r.data.sublist(0, 3), [0xEC, 0xFE, 0x00]);
    expect(r.data.sublist(3), everyElement(0xFF));
  });

  test('event: process start', () {
    final r = decodeRecord(eventStart)!;
    expect(r.seq, 3);
    expect(r.timestampMs, 1763700001000);
    expect(r.type, typeEvent);
    expect(r.id, eventProcessStart);
    expect(r.dlc, 0);
    expect(r.data, [7, 0, 0, 0, 0, 0, 0, 0]);
    expect(r.wellFormed, isTrue);
  });

  test('time anchor', () {
    final r = decodeRecord(anchor)!;
    expect(r.seq, 4);
    expect(r.timestampMs, 1763700002000);
    expect(r.type, typeTimeAnchor);
    expect(r.id, 0);
    var clientMs = 0;
    for (var i = 5; i >= 0; i--) {
      clientMs = (clientMs << 8) | r.data[i];
    }
    expect(clientMs, 1763700001999);
    expect(r.wellFormed, isTrue);
  });

  test('reserved type and oversize DLC are not well formed', () {
    final reserved = List<int>.of(eventStart);
    reserved[13] |= 0x60; // type 3
    final big = List<int>.of(record1);
    big[9] = (big[9] & 0x0F) | 0x90; // DLC 9
    for (final r in [reserved, big]) {
      final crc = crc16CcittFalse(r, 0, 22);
      r[22] = crc & 0xFF;
      r[23] = crc >> 8;
      expect(decodeRecord(r)!.wellFormed, isFalse);
    }
  });

  test('any single-bit corruption is detected', () {
    for (final v in [record1, request3, eventStart, anchor]) {
      for (var i = 0; i < recordSize; i++) {
        final bad = List<int>.of(v);
        bad[i] ^= 0x10;
        expect(decodeRecord(bad), isNull, reason: 'byte $i');
      }
    }
  });

  test('control encoding', () {
    expect(encodeControl(ControlCommand.start, 10000), hex('0110270000'));
    expect(encodeControl(ControlCommand.ack, 0x01020304), hex('0204030201'));
    expect(encodeControl(ControlCommand.stop, 0), hex('0300000000'));
  });

  test('status decoding', () {
    // first=1 last=100000 acked=4660 window=512 mtu=517 retx=7 flags=0x02
    // frame_age=1234 ms, bus active, engine stopped, uptime 3600 s
    final s = PeripheralStatus.decode(
        hex('01000000 A0860100 34120000 0002 0502 07000000 02 D2040000 01 02 100E0000'))!;
    expect(s.firstSeq, 1);
    expect(s.lastSeq, 100000);
    expect(s.ackedSeq, 0x1234);
    expect(s.window, 512);
    expect(s.mtu, 517);
    expect(s.retransmits, 7);
    expect(s.flags, 2);
    expect(s.frameAgeMs, 1234);
    expect(s.busState, 1);
    expect(s.engineState, 2);
    expect(s.uptimeS, 3600);
    expect(PeripheralStatus.decode(List.filled(21, 0)), isNull); // pre-heartbeat size
    final bad = hex('01000000 A0860100 34120000 0002 0502 07000000 02 D2040000 01 03 100E0000');
    expect(PeripheralStatus.decode(bad), isNull); // no such engine state
  });

  test('receiver: in order, duplicates, gap and restart', () {
    final rx = Receiver(1);
    var got = 0;
    void sink(List<int> b, int o) => got++;

    expect(rx.onPacket(packet(1, 10), sink).accepted, 10);
    final dup = rx.onPacket(packet(6, 10), sink); // 6..10 held, 11..15 new
    expect(dup.duplicates, 5);
    expect(dup.accepted, 5);
    expect(rx.nextExpected, 16);

    final gap = rx.onPacket(packet(20, 3), sink); // 16..19 lost
    expect(gap.needRestart, isTrue);
    expect(gap.discarded, 3);
    rx.restartPending = true;
    final stale = rx.onPacket(packet(23, 2), sink);
    expect(stale.needRestart, isFalse);
    expect(stale.discarded, 2);
    expect(rx.onPacket(packet(16, 4), sink).accepted, 4);
    expect(rx.restartPending, isFalse);
    expect(rx.nextExpected, 20);
    expect(got, 19);
    expect(rx.gaps, 1);
  });

  test('receiver: bad length and bad CRC', () {
    final rx = Receiver(1);
    final p = packet(1, 3);
    p[24 + 5] ^= 0xFF;
    final r = rx.onPacket(p, (_, __) {});
    expect(r.accepted, 1);
    expect(r.crcError, isTrue);
    expect(r.needRestart, isTrue);
    expect(rx.onPacket(packet(2, 1).sublist(0, 23), (_, __) {}).formatError, isTrue);
  });
}
