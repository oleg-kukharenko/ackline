// SPDX-License-Identifier: Apache-2.0
// What the app tells its user about the vehicle side (docs/protocol.md,
// section 9). Same rules as src/client/heartbeat.cpp in ackline-client, written
// separately; times are milliseconds on a monotonic clock.

import 'protocol.dart';

enum VehicleState {
  waiting('waiting'), // subscribed, no Status yet
  fresh('data fresh'), // engine running, frames and every live value younger than T
  signalMissing('signal missing'), // bus active, a live value older than T (or engine unknown)
  engineOffBusActive('engine off, bus active'), // observed now
  engineOffBusSilent('engine off, bus silent'), // last known, not observed
  busNotVisible('bus not visible'), // no frame for T or longer, engine not stopped
  linkLost('link lost'); // no notification of any kind for 2 s, or disconnected

  const VehicleState(this.label);
  final String label;
}

class HeartbeatConfig {
  const HeartbeatConfig({
    this.linkLostMs = 2000,
    this.reconnectMs = 6000,
    this.freshnessMs = 3500, // T = 5000 ms requirement - 1500 ms queue margin
    this.learnMs = 3000,
  });
  final int linkLostMs; // show "link lost"
  final int reconnectMs; // drop the link and reconnect
  final int freshnessMs;
  final int learnMs; // live identifiers are collected this long
}

class HeartbeatMonitor {
  HeartbeatMonitor([this.cfg = const HeartbeatConfig(), List<int> liveIds = const []])
      : _fixedIds = liveIds.isNotEmpty,
        _ids = List.of(liveIds);

  final HeartbeatConfig cfg;
  final bool _fixedIds;
  final List<int> _ids;
  final Map<int, int> _liveLast = {}; // id -> ms of the last Live Data record
  int _learnUntil = 0;
  bool _learningStarted = false;
  int? _lastUptime; // peripheral uptime from the last Status, across sessions
  bool _connected = false;
  int _lastNotification = 0;
  PeripheralStatus? _status;
  int _statusAt = 0;

  List<int> get liveIds => List.unmodifiable(_ids);
  PeripheralStatus? get lastStatus => _status;

  /// A new session has subscribed (or re-subscribed) at [now].
  void startSession(int now) {
    _connected = true;
    _lastNotification = now;
    _status = null;
    if (!_fixedIds && !_learningStarted) {
      _learningStarted = true;
      _learnUntil = now + cfg.learnMs;
    }
    // After a reconnect a live value's age would include the outage, which
    // "link lost" already reported: every value gets a fresh start.
    _liveLast
      ..clear()
      ..addEntries(_ids.map((id) => MapEntry(id, now)));
  }

  void onStatus(PeripheralStatus st, int now) {
    // A smaller uptime than before means the peripheral process restarted:
    // its Live Data list may differ, so a learned list is learned again. A
    // mere reconnect keeps it, so that a signal lost meanwhile is still missed.
    final prev = _lastUptime;
    if (prev != null && st.uptimeS < prev && !_fixedIds) {
      _ids.clear();
      _liveLast.clear();
      _learningStarted = true;
      _learnUntil = now + cfg.learnMs;
    }
    _lastUptime = st.uptimeS;
    _status = st;
    _statusAt = now;
    _lastNotification = now;
  }

  void onLive(JournalRecord rec, int now) {
    _lastNotification = now;
    if (_liveLast.containsKey(rec.id)) {
      _liveLast[rec.id] = now;
      return;
    }
    if (!_fixedIds && _learningStarted && now <= _learnUntil && _ids.length < maxLiveIds) {
      _ids.add(rec.id);
      _liveLast[rec.id] = now;
    }
  }

  void onJournalData(int now) => _lastNotification = now;

  void onDisconnect() => _connected = false;

  int silenceMs(int now) => now - _lastNotification;

  /// frame_age_ms of the last Status plus the time since it arrived; null if
  /// no Status yet or no frame since the peripheral started.
  int? frameAge(int now) {
    final st = _status;
    if (st == null || st.frameAgeMs == noFrameAge) return null;
    return st.frameAgeMs + (now - _statusAt);
  }

  List<int> missing(int now) =>
      [for (final id in _ids) if (now - (_liveLast[id] ?? now) >= cfg.freshnessMs) id];

  VehicleState evaluate(int now) {
    if (!_connected || now - _lastNotification > cfg.linkLostMs) return VehicleState.linkLost;
    final st = _status;
    if (st == null) return VehicleState.waiting;
    final age = frameAge(now);
    final busActive = age != null && age < cfg.freshnessMs;
    if (st.engineState == engineStopped) {
      return busActive ? VehicleState.engineOffBusActive : VehicleState.engineOffBusSilent;
    }
    if (!busActive) return VehicleState.busNotVisible;
    if (st.engineState == engineUnknown || missing(now).isNotEmpty) return VehicleState.signalMissing;
    return VehicleState.fresh;
  }

  /// Human-readable reason for the state, e.g. "no 18FEF117".
  String detail(int now) {
    switch (evaluate(now)) {
      case VehicleState.linkLost:
        if (!_connected) return 'disconnected';
        return 'no notification for ${(silenceMs(now) / 1000).toStringAsFixed(1)} s';
      case VehicleState.engineOffBusSilent:
      case VehicleState.busNotVisible:
        final age = frameAge(now);
        if (age == null) return 'no frame since the peripheral started';
        return 'last frame ${(age / 1000).toStringAsFixed(1)} s ago';
      case VehicleState.signalMissing:
        if (_status?.engineState == engineUnknown) return 'engine state unknown';
        return 'no ${missing(now).map((id) => id.toRadixString(16).toUpperCase().padLeft(8, '0')).join(' ')}';
      default:
        return '';
    }
  }

  bool reconnectDue(int now) => _connected && now - _lastNotification >= cfg.reconnectMs;
}
