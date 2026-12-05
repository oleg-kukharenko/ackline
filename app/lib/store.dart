// SPDX-License-Identifier: Apache-2.0
// Persistent copy of the accepted records, so that the app resumes from the
// right record after being killed (and the SHA-256 still covers records 1..N).
// Same layout as the peripheral's journal: 24-byte records, record N at
// offset (N - 1) * 24. On open the file is validated like the journal: from
// the first record with a bad CRC or out-of-order seq, or an incomplete tail,
// everything is cut off.

import 'dart:io';
import 'dart:typed_data';

import 'protocol.dart';

class RecordStore {
  RecordStore(this.path);

  final String path;
  RandomAccessFile? _raf;
  int _records = 0;
  int truncatedBytes = 0;

  int get records => _records;

  /// Opens (or creates) the file, cuts an invalid tail and returns the bytes
  /// of the valid records, in order.
  Future<Uint8List> open() async {
    final file = File(path);
    if (!await file.exists()) await file.create(recursive: true);
    final bytes = await file.readAsBytes();
    var valid = 0;
    while (valid + recordSize <= bytes.length) {
      final rec = decodeRecord(bytes, valid);
      if (rec == null || rec.seq != valid ~/ recordSize + 1) break;
      valid += recordSize;
    }
    truncatedBytes = bytes.length - valid;
    _raf = await file.open(mode: FileMode.append);
    if (truncatedBytes > 0) {
      await _raf!.truncate(valid);
      await _raf!.setPosition(valid);
    }
    _records = valid ~/ recordSize;
    return Uint8List.sublistView(bytes, 0, valid);
  }

  /// Appends whole records (a multiple of 24 bytes, continuing the sequence).
  /// Written straight through to the OS: a killed app loses nothing that this
  /// call returned for (power loss is out of scope, as on the peripheral).
  void append(List<int> bytes) {
    final raf = _raf;
    if (raf == null || bytes.isEmpty) return;
    raf.writeFromSync(bytes);
    _records += bytes.length ~/ recordSize;
  }

  /// Deletes all records.
  Future<void> reset() async {
    final raf = _raf;
    if (raf != null) {
      await raf.truncate(0);
      await raf.setPosition(0);
    } else {
      final f = File(path);
      if (await f.exists()) await f.delete();
    }
    _records = 0;
    truncatedBytes = 0;
  }

  Future<void> close() async {
    await _raf?.close();
    _raf = null;
  }
}
