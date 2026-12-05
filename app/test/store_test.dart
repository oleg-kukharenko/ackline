// SPDX-License-Identifier: Apache-2.0
import 'dart:io';

import 'package:flutter_test/flutter_test.dart';
import 'package:ackline/protocol.dart';
import 'package:ackline/store.dart';

/// Records 1..n built from a fixed 24-byte template with seq and CRC patched.
List<int> records(int first, int count) {
  final out = <int>[];
  for (var s = first; s < first + count; s++) {
    final r = List<int>.filled(recordSize, 0x11);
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
  late Directory dir;
  setUp(() async => dir = await Directory.systemTemp.createTemp('store_test'));
  tearDown(() async => dir.delete(recursive: true));

  test('persists records across reopen', () async {
    final path = '${dir.path}/rx.bin';
    var s = RecordStore(path);
    expect((await s.open()).length, 0);
    s.append(records(1, 10));
    s.append(records(11, 5));
    await s.close();

    s = RecordStore(path);
    final bytes = await s.open();
    expect(s.records, 15);
    expect(bytes, records(1, 15));
    s.append(records(16, 1));
    expect(s.records, 16);
    await s.close();
    expect(await File(path).length(), 16 * recordSize);
  });

  test('cuts a partial tail', () async {
    final path = '${dir.path}/rx.bin';
    await File(path).writeAsBytes([...records(1, 7), 1, 2, 3]);
    final s = RecordStore(path);
    final bytes = await s.open();
    expect(s.records, 7);
    expect(s.truncatedBytes, 3);
    expect(bytes.length, 7 * recordSize);
    s.append(records(8, 1));
    await s.close();
    expect(await File(path).readAsBytes(), records(1, 8));
  });

  test('cuts from a corrupted record and from a sequence break', () async {
    final path = '${dir.path}/rx.bin';
    final data = records(1, 10);
    data[4 * recordSize + 9] ^= 0xFF; // record 5 corrupted
    await File(path).writeAsBytes(data);
    var s = RecordStore(path);
    await s.open();
    expect(s.records, 4);
    await s.close();

    await File(path).writeAsBytes([...records(1, 3), ...records(7, 2)]);
    s = RecordStore(path);
    await s.open();
    expect(s.records, 3);
    await s.close();
  });

  test('reset empties the store', () async {
    final path = '${dir.path}/rx.bin';
    final s = RecordStore(path);
    await s.open();
    s.append(records(1, 4));
    await s.reset();
    expect(s.records, 0);
    s.append(records(1, 2));
    await s.close();
    expect(await File(path).readAsBytes(), records(1, 2));
  });
}
