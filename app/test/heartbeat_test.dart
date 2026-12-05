// SPDX-License-Identifier: Apache-2.0
// State rules of docs/protocol.md: the same scenarios as
// tests/test_heartbeat.cpp for ackline-client.

import 'package:flutter_test/flutter_test.dart';
import 'package:ackline/heartbeat.dart';
import 'package:ackline/protocol.dart';

const eec1 = 0x0CF00400;
const ccvs = 0x18FEF117;

PeripheralStatus status(int ageMs, int engine, {int uptime = 0}) => PeripheralStatus(
      firstSeq: 1,
      lastSeq: 0,
      ackedSeq: 0,
      window: 256,
      mtu: 517,
      retransmits: 0,
      flags: 0,
      frameAgeMs: ageMs,
      busState: ageMs == noFrameAge ? 0 : 1,
      engineState: engine,
      uptimeS: uptime,
    );

JournalRecord live(int id) => JournalRecord(0, 0, 8, typeFrame, id, List.filled(8, 0xFF));

/// Heartbeat every 500 ms with the frame age growing once frames stop at
/// [stopMs] (0: never); live values every second until then.
void feed(HeartbeatMonitor m, int from, int to, int stopMs, int engine, {List<int> ids = const [eec1, ccvs]}) {
  for (var t = from; t <= to; t += 100) {
    final stopped = stopMs > 0 && t >= stopMs;
    if (t % 500 == 0) m.onStatus(status(stopped ? t - stopMs : 20, engine), t);
    if (t % 1000 == 0 && !stopped) {
      for (final id in ids) {
        m.onLive(live(id), t);
      }
    }
  }
}

void main() {
  test('fresh, identifiers learned', () {
    final m = HeartbeatMonitor()..startSession(0);
    expect(m.evaluate(0), VehicleState.waiting);
    feed(m, 0, 10000, 0, engineRunning);
    expect(m.evaluate(10000), VehicleState.fresh);
    expect(m.liveIds, [eec1, ccvs]);
  });

  test('H1: engine off, then the bus goes silent', () {
    final m = HeartbeatMonitor()..startSession(0);
    feed(m, 0, 10000, 0, engineRunning);
    feed(m, 10100, 13500, 0, engineStopped);
    expect(m.evaluate(13500), VehicleState.engineOffBusActive);
    feed(m, 13600, 16900, 13500, engineStopped);
    expect(m.evaluate(16900), VehicleState.engineOffBusActive);
    feed(m, 17000, 17100, 13500, engineStopped);
    expect(m.evaluate(17100), VehicleState.engineOffBusSilent);
    feed(m, 17200, 30000, 13500, engineStopped);
    expect(m.detail(30000), 'last frame 16.5 s ago');
  });

  test('H1b: bus cut, age extrapolated between heartbeats', () {
    final m = HeartbeatMonitor()..startSession(0);
    feed(m, 0, 10000, 0, engineRunning);
    feed(m, 10100, 13400, 10000, engineRunning);
    expect(m.evaluate(13499), VehicleState.fresh);
    expect(m.evaluate(13500), VehicleState.busNotVisible);
  });

  test('H2: resume', () {
    final m = HeartbeatMonitor()..startSession(0);
    feed(m, 0, 10000, 0, engineRunning);
    feed(m, 10100, 20000, 10000, engineRunning);
    expect(m.evaluate(20000), VehicleState.busNotVisible);
    feed(m, 20100, 22000, 0, engineRunning);
    expect(m.evaluate(22000), VehicleState.fresh);
  });

  test('H3: link lost shown at 2 s, reconnect at 6 s', () {
    final m = HeartbeatMonitor()..startSession(0);
    feed(m, 0, 10000, 0, engineRunning);
    expect(m.evaluate(12000), isNot(VehicleState.linkLost));
    expect(m.evaluate(12001), VehicleState.linkLost);
    expect(m.reconnectDue(15999), isFalse);
    expect(m.reconnectDue(16000), isTrue);
    m.onStatus(status(20, engineRunning), 13000);
    expect(m.evaluate(13000), isNot(VehicleState.linkLost));
    m.onDisconnect();
    expect(m.detail(13000), 'disconnected');
  });

  test('H4: journal data alone keeps the link alive', () {
    final m = HeartbeatMonitor()..startSession(0);
    m.onStatus(status(20, engineRunning), 0);
    for (var t = 0; t <= 10000; t += 50) {
      m.onJournalData(t);
    }
    expect(m.evaluate(10000), isNot(VehicleState.linkLost));
    expect(m.reconnectDue(10000), isFalse);
  });

  test('H9: one signal missing, named', () {
    final m = HeartbeatMonitor()..startSession(0);
    feed(m, 0, 10000, 0, engineRunning);
    feed(m, 10100, 13400, 0, engineRunning, ids: const [eec1]);
    expect(m.evaluate(13400), VehicleState.fresh);
    feed(m, 13500, 13500, 0, engineRunning, ids: const [eec1]);
    expect(m.evaluate(13500), VehicleState.signalMissing);
    expect(m.detail(13500), 'no 18FEF117');
  });

  test('engine state unknown is not fresh; no frames since start', () {
    final m = HeartbeatMonitor()..startSession(0);
    feed(m, 0, 5000, 0, engineUnknown);
    expect(m.evaluate(5000), VehicleState.signalMissing);
    expect(m.detail(5000), 'engine state unknown');
    m.onStatus(status(noFrameAge, engineUnknown), 5500);
    expect(m.evaluate(5500), VehicleState.busNotVisible);
    expect(m.detail(5500), 'no frame since the peripheral started');
  });

  test('fixed identifiers, ages restart after a reconnect', () {
    final m = HeartbeatMonitor(const HeartbeatConfig(), [eec1, ccvs])..startSession(0);
    m.onStatus(status(20, engineRunning), 0);
    expect(m.evaluate(3600), VehicleState.linkLost);
    m.startSession(50000);
    m.onStatus(status(20, engineRunning), 50000);
    expect(m.evaluate(50000), VehicleState.fresh);
  });

  test('learned list kept on reconnect, learned again after a peripheral restart', () {
    const hours = 0x18FEE500;
    final m = HeartbeatMonitor()..startSession(0);
    m.onStatus(status(20, engineRunning, uptime: 100), 0);
    m.onLive(live(eec1), 0);
    m.onLive(live(hours), 500); // a one-off answer, never again
    m.onLive(live(ccvs), 1000);
    void run(int from, int to, int up0) {
      for (var t = from; t <= to; t += 500) {
        m.onStatus(status(20, engineRunning, uptime: up0 + (t - from) ~/ 1000), t);
        if (t % 1000 == 0) {
          m.onLive(live(eec1), t);
          m.onLive(live(ccvs), t);
        }
      }
    }

    run(1500, 10000, 101);
    expect(m.liveIds.length, 3);
    expect(m.evaluate(10000), VehicleState.signalMissing);
    m.onDisconnect();
    m.startSession(20000); // same process: uptime goes on
    run(20000, 26000, 120);
    expect(m.liveIds.length, 3);
    expect(m.evaluate(26000), VehicleState.signalMissing);
    m.onDisconnect();
    m.startSession(40000); // restarted: uptime back to 2 s
    run(40000, 46000, 2);
    expect(m.liveIds, [eec1, ccvs]);
    expect(m.evaluate(46000), VehicleState.fresh);
  });

  test('TIME_ANCHOR encoding', () {
    // 1763700001999 ms: 0x04 + 6 bytes little-endian (same vector as test_proto.cpp)
    expect(encodeTimeAnchor(1763700001999), [0x04, 0xCF, 0x4C, 0xB6, 0xA4, 0x9A, 0x01]);
  });
}
