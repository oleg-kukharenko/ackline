// SPDX-License-Identifier: Apache-2.0
// Vehicle values for the driver's screen, decoded from J1939 frames that
// arrive as Live Data or as journal records: engine speed (EEC1), wheel-based
// speed (CCVS), total distance (VD, VDHR), engine hours (HOURS), VIN (VI,
// assembled from BAM or RTS/CTS sessions in the journal) and the number of
// active fault codes (DM1). Scales follow SAE J1939-71; "not available"
// values (all ones) are ignored. Each value keeps the time of the frame it
// came from, so the screen can show how old it is: a drained journal brings
// old values, and only a newer frame replaces a value.

import 'protocol.dart';

const pgnEec1 = 61444;
const pgnCcvs = 65265;
const pgnVd = 65248;
const pgnVdhr = 65217;
const pgnHours = 65253;
const pgnVi = 65260;
const pgnDm1 = 65226;
const _pgnTpCm = 60416; // 0xEC00
const _pgnTpDt = 60160; // 0xEB00

class Reading {
  final double value;
  final int timestampMs;
  const Reading(this.value, this.timestampMs);
}

class _Tp {
  final int pgn;
  final int size;
  final int packets;
  final List<int> data = [];
  int next = 1;
  _Tp(this.pgn, this.size, this.packets);
}

class VehicleData {
  Reading? engineRpm;
  Reading? speedKmh;
  Reading? distanceKm; // VDHR when present (finer), else VD
  Reading? engineHours;
  String? vin;
  int? vinTimestampMs;
  Reading? faultCodes; // DM1: number of active codes
  bool _distanceFromVdhr = false;

  // multi-packet sessions per (source, destination)
  final Map<int, _Tp> _tp = {};

  /// Takes one frame record (Live Data copy or journal record).
  void onFrame(JournalRecord r) {
    if (r.type != typeFrame) return;
    final d = r.data;
    final ts = r.timestampMs;
    switch (r.pgn) {
      case pgnEec1:
        final raw = _u16(d, 3);
        if (raw < 0xFE00) engineRpm = _newer(engineRpm, raw * 0.125, ts);
      case pgnCcvs:
        final raw = _u16(d, 1);
        if (raw < 0xFE00) speedKmh = _newer(speedKmh, raw / 256.0, ts);
      case pgnVdhr:
        final raw = _u32(d, 0);
        if (raw < 0xFAFFFFFF) {
          final before = distanceKm;
          distanceKm = _newer(distanceKm, raw * 0.005, ts);
          if (!identical(before, distanceKm)) _distanceFromVdhr = true;
        }
      case pgnVd:
        final raw = _u32(d, 4);
        // VD only while no VDHR has been seen: VDHR has 25 times the resolution
        if (raw < 0xFAFFFFFF && !_distanceFromVdhr) distanceKm = _newer(distanceKm, raw * 0.125, ts);
      case pgnHours:
        final raw = _u32(d, 0);
        if (raw < 0xFAFFFFFF) engineHours = _newer(engineHours, raw * 0.05, ts);
      case pgnVi:
        if (r.dlc > 0) _message(pgnVi, d.sublist(0, r.dlc.clamp(0, 8)), ts);
      case pgnDm1:
        if (r.dlc == 8) _message(pgnDm1, d, ts);
      case _pgnTpCm:
        _onCm(r);
      case _pgnTpDt:
        _onDt(r);
    }
  }

  void _onCm(JournalRecord r) {
    final d = r.data;
    final key = _key(r);
    final ctl = d[0];
    if (ctl == 0x20 || ctl == 0x10) {
      // BAM or RTS: size, packets, PGN
      final pgn = d[5] | d[6] << 8 | d[7] << 16;
      final size = d[1] | d[2] << 8;
      if (pgn == pgnVi || pgn == pgnDm1) {
        _tp[key] = _Tp(pgn, size, d[3]);
      } else {
        _tp.remove(key);
      }
    } else if (ctl == 0xFF) {
      _tp.remove(key); // connection abort
    }
  }

  void _onDt(JournalRecord r) {
    final key = _key(r);
    final s = _tp[key];
    if (s == null) return;
    final d = r.data;
    if (d[0] != s.next) {
      _tp.remove(key); // out of order: the session is lost
      return;
    }
    s.data.addAll(d.sublist(1, 8));
    s.next++;
    if (s.next > s.packets) {
      _tp.remove(key);
      if (s.data.length >= s.size) _message(s.pgn, s.data.sublist(0, s.size), r.timestampMs);
    }
  }

  void _message(int pgn, List<int> bytes, int ts) {
    if (pgn == pgnVi) {
      final end = bytes.indexOf(0x2A); // '*'
      final chars = (end >= 0 ? bytes.sublist(0, end) : bytes).where((c) => c >= 0x20 && c < 0x7F && c != 0xFF);
      final s = String.fromCharCodes(chars);
      if (s.isNotEmpty && (vinTimestampMs == null || ts >= vinTimestampMs!)) {
        vin = s;
        vinTimestampMs = ts;
      }
    } else if (pgn == pgnDm1 && bytes.length >= 6) {
      // 2 lamp bytes, then 4 bytes per code; SPN 0 means "no fault"
      var n = 0;
      for (var i = 2; i + 3 < bytes.length; i += 4) {
        final spn = bytes[i] | bytes[i + 1] << 8 | (bytes[i + 2] >> 5) << 16;
        if (spn != 0 && spn != 0x7FFFF) n++;
      }
      faultCodes = _newer(faultCodes, n.toDouble(), ts);
    }
  }

  static int _key(JournalRecord r) => (r.sourceAddress << 8) | ((r.id >> 8) & 0xFF);
  static int _u16(List<int> d, int i) => d[i] | d[i + 1] << 8;
  static int _u32(List<int> d, int i) => d[i] | d[i + 1] << 8 | d[i + 2] << 16 | d[i + 3] << 24;
  static Reading _newer(Reading? old, double v, int ts) =>
      old == null || ts >= old.timestampMs ? Reading(v, ts) : old;
}
