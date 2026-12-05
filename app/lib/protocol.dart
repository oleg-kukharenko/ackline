// SPDX-License-Identifier: Apache-2.0
// Journal wire format, written independently of the C++ journal_proto
// library from the protocol description in docs/protocol.md.
// All multi-byte fields are little-endian.

import 'dart:typed_data';

const String serviceUuid = '7c480000-4605-4808-8f71-c12dd631d5e8';
const String journalDataUuid = '7c480001-4605-4808-8f71-c12dd631d5e8';
const String controlUuid = '7c480002-4605-4808-8f71-c12dd631d5e8';
const String statusUuid = '7c480003-4605-4808-8f71-c12dd631d5e8';
const String liveDataUuid = '7c480004-4605-4808-8f71-c12dd631d5e8';

/// Live Data: up to this many identifiers, records with seq 0.
const int maxLiveIds = 8;

/// engine_state in Status.
const int engineUnknown = 0;
const int engineRunning = 1;
const int engineStopped = 2;

const int recordSize = 24;
const int statusSize = 31;

/// Smallest ATT MTU for streaming: a Status notification must fit.
const int minStreamingMtu = statusSize + 3; // 34

/// frameAgeMs when no frame was generated since the peripheral started.
const int noFrameAge = 0xFFFFFFFF;

/// CRC-16/CCITT-FALSE: polynomial 0x1021, initial value 0xFFFF,
/// no reflection, no final XOR.
int crc16CcittFalse(List<int> data, [int start = 0, int? end]) {
  var crc = 0xFFFF;
  final stop = end ?? data.length;
  for (var i = start; i < stop; i++) {
    crc ^= (data[i] & 0xFF) << 8;
    for (var bit = 0; bit < 8; bit++) {
      crc = (crc & 0x8000) != 0 ? ((crc << 1) ^ 0x1021) & 0xFFFF : (crc << 1) & 0xFFFF;
    }
  }
  return crc;
}

int _le(List<int> b, int offset, int size) {
  var v = 0;
  for (var i = size - 1; i >= 0; i--) {
    v = (v << 8) | (b[offset + i] & 0xFF);
  }
  return v;
}

/// Record type, bits 31-29 of the id field (docs/protocol.md).
const int typeFrame = 0;
const int typeEvent = 1;
const int typeTimeAnchor = 2;

/// Event codes (type 1).
const int eventProcessStart = 1;
const int eventBusSilent = 2;
const int eventBusResumed = 3;
const int eventJournalRecovered = 4;
const int eventEngineStopped = 5;
const int eventEngineStarted = 6;
const int eventRequestWindowOpen = 7;
const int eventRequestWindowClosed = 8;
const int eventSourceQueueLoss = 9;
const int eventIncompleteTransport = 10;
/// Placeholder for a number the disk lost after a power cut although a client
/// already held it; data[0..3]: first lost seq, data[4..7]: count.
const int eventRecordsLost = 11;

class JournalRecord {
  JournalRecord(this.seq, this.timestampMs, this.dlc, this.type, this.id, this.data);

  final int seq; // 0: Live Data copy, not a journal record
  final int timestampMs; // 44 bits, ms since the Unix epoch
  final int dlc; // frames: 0..8; other types: 0
  final int type; // 0 frame, 1 event, 2 time anchor, 3..7 reserved
  final int id; // 29-bit CAN identifier (frames) or event code
  final List<int> data; // 8 bytes

  /// J1939 fields of a frame identifier. For PDU1 (PF < 240) the low PGN byte
  /// is the destination address and is not part of the PGN.
  int get priority => (id >> 26) & 0x7;
  int get pgn {
    final p = (id >> 8) & 0x3FFFF;
    return ((p >> 8) & 0xFF) < 240 ? p & 0x3FF00 : p;
  }

  int get sourceAddress => id & 0xFF;

  /// Known type, DLC 0..8 for frames and 0 for the others.
  bool get wellFormed => switch (type) {
        typeFrame => dlc <= 8,
        typeEvent || typeTimeAnchor => dlc == 0,
        _ => false,
      };

  @override
  String toString() => 'Record(seq=$seq, ts=$timestampMs, type=$type, id=0x${id.toRadixString(16)}, dlc=$dlc)';
}

/// Parses one 24-byte record at [offset]; returns null if its CRC is wrong.
JournalRecord? decodeRecord(List<int> bytes, [int offset = 0]) {
  final stored = _le(bytes, offset + 22, 2);
  if (stored != crc16CcittFalse(bytes, offset, offset + 22)) return null;
  final ts = _le(bytes, offset + 4, 6);
  final id = _le(bytes, offset + 10, 4);
  return JournalRecord(
    _le(bytes, offset, 4),
    ts & 0xFFFFFFFFFFF, // bits 43-0
    ts >> 44,
    id >> 29,
    id & 0x1FFFFFFF,
    List<int>.unmodifiable(bytes.sublist(offset + 14, offset + 22)),
  );
}

enum ControlCommand { start, ack, stop }

/// TIME_ANCHOR (0x04): opcode + client time in ms since the Unix epoch
/// (6 bytes); the peripheral journals it as a type-2 record.
Uint8List encodeTimeAnchor(int clientMs) {
  final out = Uint8List(7);
  out[0] = 0x04;
  for (var i = 0; i < 6; i++) {
    out[1 + i] = (clientMs >> (8 * i)) & 0xFF;
  }
  return out;
}

/// Control write: opcode (1 byte: START 0x01, ACK 0x02, STOP 0x03) + seq (4 bytes).
Uint8List encodeControl(ControlCommand cmd, int seq) {
  final out = Uint8List(5);
  out[0] = switch (cmd) {
    ControlCommand.start => 0x01,
    ControlCommand.ack => 0x02,
    ControlCommand.stop => 0x03,
  };
  for (var i = 0; i < 4; i++) {
    out[1 + i] = (seq >> (8 * i)) & 0xFF;
  }
  return out;
}

class PeripheralStatus {
  PeripheralStatus({
    required this.firstSeq,
    required this.lastSeq,
    required this.ackedSeq,
    required this.window,
    required this.mtu,
    required this.retransmits,
    required this.flags,
    required this.frameAgeMs,
    required this.busState,
    required this.engineState,
    required this.uptimeS,
  });

  final int firstSeq;
  final int lastSeq;
  final int ackedSeq;
  final int window;
  final int mtu;
  final int retransmits;
  final int flags; // 0x01 MTU too small, 0x02 a client holds the data socket
  final int frameAgeMs; // since the last generated frame; noFrameAge if none
  final int busState; // 0 no frames since start, 1 active, 2 silent (informational)
  final int engineState; // 0 unknown, 1 running, 2 stopped (last EEC1)
  final int uptimeS;

  /// Status layout (31 bytes): first 4, last 4, acked 4, window 2, mtu 2,
  /// retransmits 4, flags 1, frame_age_ms 4, bus_state 1, engine_state 1,
  /// uptime_s 4. Returns null for any other length or an unknown state.
  static PeripheralStatus? decode(List<int> b) {
    if (b.length != statusSize || b[25] > 2 || b[26] > 2) return null;
    return PeripheralStatus(
      firstSeq: _le(b, 0, 4),
      lastSeq: _le(b, 4, 4),
      ackedSeq: _le(b, 8, 4),
      window: _le(b, 12, 2),
      mtu: _le(b, 14, 2),
      retransmits: _le(b, 16, 4),
      flags: b[20],
      frameAgeMs: _le(b, 21, 4),
      busState: b[25],
      engineState: b[26],
      uptimeS: _le(b, 27, 4),
    );
  }
}

/// Outcome of feeding one notification to [Receiver].
class PacketResult {
  int accepted = 0;
  int duplicates = 0;
  int discarded = 0;
  bool formatError = false;
  bool crcError = false;
  bool needRestart = false;
}

/// In-order acceptance: CRC and sequence checks, duplicates, gaps.
/// [onAccepted] receives the raw 24 bytes of every accepted record (for the
/// SHA-256 and for counting).
class Receiver {
  Receiver(this.nextExpected);

  int nextExpected;
  bool restartPending = false;

  int accepted = 0;
  int duplicates = 0;
  int discarded = 0;
  int gaps = 0;
  int crcErrors = 0;
  int formatErrors = 0;

  int get lastInOrder => nextExpected - 1;

  PacketResult onPacket(List<int> value, void Function(List<int> bytes, int offset) onAccepted) {
    final res = PacketResult();
    if (value.isEmpty || value.length % recordSize != 0) {
      formatErrors++;
      res.formatError = true;
      if (!restartPending) {
        gaps++;
        res.needRestart = true;
      }
      return res;
    }
    for (var off = 0; off < value.length; off += recordSize) {
      final rec = decodeRecord(value, off);
      if (rec == null) {
        crcErrors++;
        res.crcError = true;
        if (!restartPending) {
          gaps++;
          res.needRestart = true;
        }
        return res;
      }
      if (rec.seq < nextExpected) {
        duplicates++;
        res.duplicates++;
        continue;
      }
      if (rec.seq > nextExpected) {
        final rest = (value.length - off) ~/ recordSize;
        discarded += rest;
        res.discarded += rest;
        if (!restartPending) {
          gaps++;
          res.needRestart = true;
        }
        return res;
      }
      restartPending = false;
      onAccepted(value, off);
      nextExpected++;
      accepted++;
      res.accepted++;
    }
    return res;
  }
}
