// SPDX-License-Identifier: Apache-2.0
// ackline phone client: one-screen Android central for measuring the journal
// transfer from ackline-peripheral. See docs/usage.md, "Android app".

import 'dart:async';

import 'package:flutter/material.dart';
import 'package:flutter/services.dart';
import 'package:flutter_blue_plus/flutter_blue_plus.dart';

import 'heartbeat.dart';
import 'protocol.dart';
import 'relay.dart';
import 'session.dart';
import 'vehicle_data.dart';

void main() {
  runApp(const PhoneClientApp());
}

class PhoneClientApp extends StatelessWidget {
  const PhoneClientApp({super.key});

  @override
  Widget build(BuildContext context) {
    return MaterialApp(
      title: 'Ackline',
      debugShowCheckedModeBanner: false,
      theme: ThemeData(colorSchemeSeed: Colors.indigo, useMaterial3: true),
      home: const MeasureScreen(),
    );
  }
}

class MeasureScreen extends StatefulWidget {
  const MeasureScreen({super.key});

  @override
  State<MeasureScreen> createState() => _MeasureScreenState();
}

class _MeasureScreenState extends State<MeasureScreen> {
  final JournalSession session = JournalSession();
  late final Timer _refresh;
  final _ackEvery = TextEditingController(text: '128');
  final _ackInterval = TextEditingController(text: '200');

  @override
  void initState() {
    super.initState();
    // Four screen updates per second; notifications never touch the UI.
    _refresh = Timer.periodic(const Duration(milliseconds: 250), (_) {
      if (mounted) setState(() {});
    });
    _startUp();
  }

  // Restore stored records first, then apply launch extras (which may reset).
  Future<void> _startUp() async {
    await session.init();
    await _applyLaunchExtras();
  }

  /// Settings passed by `adb shell am start ... --es priority high --es phy 2M
  /// --ei ack_every N --ei ack_interval T --ez autostart true` (see
  /// MainActivity.kt); used by tests/phone_fault.sh instead of screen taps.
  Future<void> _applyLaunchExtras() async {
    Map<Object?, Object?> extras;
    try {
      extras = await const MethodChannel('ackline/launch').invokeMethod('extras') ?? {};
    } catch (_) {
      return;
    }
    final st = session.settings;
    switch (extras['priority']) {
      case 'balanced':
        st.priority = ConnectionPriority.balanced;
      case 'high':
        st.priority = ConnectionPriority.high;
      case 'lowpower' || 'low power':
        st.priority = ConnectionPriority.lowPower;
    }
    switch (extras['phy']) {
      case '1M':
        st.phy = PhyChoice.le1m;
      case '2M':
        st.phy = PhyChoice.le2m;
    }
    if (extras['ack_every'] is int) _ackEvery.text = '${extras['ack_every']}';
    if (extras['mtu'] is int) st.mtu = (extras['mtu'] as int).clamp(23, 517);
    if (extras['ack_interval'] is int) _ackInterval.text = '${extras['ack_interval']}';
    if (extras['reset'] == true) await session.reset();
    if (mounted) setState(() {});
    if (extras['autostart'] == true) {
      _applyAckSettings();
      await session.start();
    }
  }

  @override
  void dispose() {
    _refresh.cancel();
    session.stop();
    super.dispose();
  }

  void _applyAckSettings() {
    session.settings.ackEvery = int.tryParse(_ackEvery.text)?.clamp(1, 65535) ?? 128;
    session.settings.ackIntervalMs = int.tryParse(_ackInterval.text)?.clamp(1, 60000) ?? 200;
  }

  Widget _section(String title, List<Widget> rows) {
    return Card(
      margin: const EdgeInsets.symmetric(horizontal: 12, vertical: 6),
      child: Padding(
        padding: const EdgeInsets.all(12),
        child: Column(crossAxisAlignment: CrossAxisAlignment.start, children: [
          Text(title, style: Theme.of(context).textTheme.titleSmall),
          const SizedBox(height: 6),
          ...rows,
        ]),
      ),
    );
  }

  static Color _stateColor(VehicleState v) => switch (v) {
        VehicleState.fresh => Colors.green.shade700,
        VehicleState.engineOffBusActive || VehicleState.engineOffBusSilent => Colors.blueGrey,
        VehicleState.waiting => Colors.grey,
        VehicleState.signalMissing => Colors.orange.shade800,
        VehicleState.busNotVisible || VehicleState.linkLost => Colors.red.shade700,
      };

  static String _engineText(int? e) => switch (e) {
        engineRunning => 'running',
        engineStopped => 'stopped',
        engineUnknown => 'unknown',
        _ => '-',
      };

  String _ageText(JournalSession s) {
    if (s.monitor.lastStatus == null) return '-';
    final age = s.monitor.frameAge(s.nowMs);
    return age == null ? 'no frames since start' : '${(age / 1000).toStringAsFixed(1)} s';
  }

  /// "1500 rpm  (2 s ago)": a decoded value and the age of the frame it came from.
  String _reading(Reading? r, int decimals, String unit) =>
      r == null ? '—' : '${r.value.toStringAsFixed(decimals)}${unit.isEmpty ? '' : ' $unit'}  (${_age(r.timestampMs)})';

  String _age(int timestampMs) {
    final s = (DateTime.now().millisecondsSinceEpoch - timestampMs) / 1000;
    if (s < 1) return 'now';
    if (s < 120) return '${s.toStringAsFixed(0)} s ago';
    if (s < 7200) return '${(s / 60).toStringAsFixed(0)} min ago';
    return '${(s / 3600).toStringAsFixed(1)} h ago';
  }

  Widget _row(String label, String value) {
    return Padding(
      padding: const EdgeInsets.symmetric(vertical: 1),
      child: Row(children: [
        Expanded(child: Text(label)),
        Text(value, style: const TextStyle(fontFeatures: [FontFeature.tabularFigures()])),
      ]),
    );
  }

  @override
  Widget build(BuildContext context) {
    final s = session;
    final rx = s.rx;
    final running = s.running;
    return Scaffold(
      appBar: AppBar(title: const Text('Ackline')),
      body: ListView(children: [
        // Settings first and as one-tap chips, so they are on screen at launch
        // and can be set by adb-driven tests (tests/phone_fault.sh).
        _section('Settings (applied on next connection)', [
          Wrap(spacing: 6, crossAxisAlignment: WrapCrossAlignment.center, children: [
            const Text('Priority'),
            for (final (p, label) in const [
              (ConnectionPriority.balanced, 'balanced'),
              (ConnectionPriority.high, 'high'),
              (ConnectionPriority.lowPower, 'low power'),
            ])
              ChoiceChip(
                label: Text(label),
                selected: s.settings.priority == p,
                onSelected: running ? null : (_) => setState(() => s.settings.priority = p),
              ),
          ]),
          Wrap(spacing: 6, crossAxisAlignment: WrapCrossAlignment.center, children: [
            const Text('PHY'),
            for (final (p, label) in const [(PhyChoice.le1m, '1M'), (PhyChoice.le2m, '2M')])
              ChoiceChip(
                label: Text(label),
                selected: s.settings.phy == p,
                onSelected: running ? null : (_) => setState(() => s.settings.phy = p),
              ),
          ]),
          Row(children: [
            const Expanded(child: Text('ACK every N records / T ms')),
            SizedBox(
                width: 64,
                child: TextField(controller: _ackEvery, keyboardType: TextInputType.number)),
            const SizedBox(width: 8),
            SizedBox(
                width: 64,
                child: TextField(controller: _ackInterval, keyboardType: TextInputType.number)),
          ]),
        ]),
        _section('Vehicle (heartbeat)', [
          Text(s.vehicleState.label,
              style: Theme.of(context)
                  .textTheme
                  .titleLarge
                  ?.copyWith(color: _stateColor(s.vehicleState), fontWeight: FontWeight.bold)),
          if (s.vehicleDetail.isNotEmpty) Text(s.vehicleDetail),
          _row('Frame age (estimated)', _ageText(s)),
          _row('Engine (last EEC1)', _engineText(s.monitor.lastStatus?.engineState)),
          _row('Live identifiers', s.liveAvailable ? '${s.monitor.liveIds.length}' : 'no Live Data'),
          _row('Status notifications / max gap',
              '${s.statusNotifications} / ${(s.maxStatusGapMs / 1000).toStringAsFixed(2)} s'),
          _row('Live records', '${s.liveRecords}'),
          _row('Device events / time anchors back', '${s.eventsReceived} / ${s.anchorsMatched}'),
        ]),
        _section('Vehicle data', [
          _row('Engine speed', _reading(s.vehicle.engineRpm, 0, 'rpm')),
          _row('Wheel-based speed', _reading(s.vehicle.speedKmh, 1, 'km/h')),
          _row('Total distance', _reading(s.vehicle.distanceKm, 1, 'km')),
          _row('Engine hours', _reading(s.vehicle.engineHours, 2, 'h')),
          _row('VIN', s.vehicle.vin == null ? '—' : '${s.vehicle.vin}  (${_age(s.vehicle.vinTimestampMs!)})'),
          _row('Active fault codes (DM1)', _reading(s.vehicle.faultCodes, 0, '')),
        ]),
        _section('State', [
          _row('Link', s.state.name),
          Text(s.lastEvent, style: Theme.of(context).textTheme.bodySmall),
        ]),
        _section('Connection', [
          _row('MTU (negotiated)', s.mtu?.toString() ?? '-'),
          _row('Priority (requested)', s.requestedPriority),
          _row('PHY (requested)', s.requestedPhy),
          _row('PHY 2M supported by phone',
              s.phy2mSupported == null ? '-' : (s.phy2mSupported! ? 'yes' : 'no')),
          _row('Window W / ACK every', '${s.window} / ${s.effectiveAckEvery}'),
        ]),
        _section('Counters', [
          _row('Records accepted', '${rx.accepted}'),
          _row('Last in order', '${rx.lastInOrder}'),
          _row('Last in journal (Status)', '${s.journalLastSeq}'),
          _row('Notifications', '${s.notifications}'),
          _row('Records per notification', s.averageRecordsPerNotification.toStringAsFixed(2)),
          _row('Sessions / reconnects', '${s.sessions} / ${s.reconnects}'),
          _row('Server', Relay.configuredByBuild ? (s.relay?.state ?? '-') : 'off (no RELAY_URL)'),
          _row('Confirmed by server', '${s.relay?.confirmed ?? 0} of ${rx.lastInOrder}'),
          _row('Restored from storage at app start', '${s.resumedFrom}'),
        ]),
        _section('Speed', [
          _row('Current', '${s.currentKBps.toStringAsFixed(1)} kB/s  ${s.currentRecordsPerSec.toStringAsFixed(0)} rec/s'),
          _row('Average since START',
              '${s.averageKBps.toStringAsFixed(1)} kB/s  ${s.averageRecordsPerSec.toStringAsFixed(0)} rec/s'),
          _row('Elapsed${s.drainCompleteAt != null ? ' (drained)' : ''}',
              '${s.elapsedSeconds.toStringAsFixed(1)} s'),
        ]),
        _section('Errors', [
          _row('Gaps', '${rx.gaps}'),
          _row('Restarts sent (START)', '${s.restartsSent}'),
          _row('Duplicates received', '${rx.duplicates}'),
          _row('Discarded ahead of gap', '${rx.discarded}'),
          _row('CRC errors', '${rx.crcErrors}'),
          _row('Format errors', '${rx.formatErrors}'),
          _row('ACKs sent / failed', '${s.acksSent} / ${s.ackErrors}'),
        ]),
        _section('Integrity', [
          _row('SHA-256 of accepted records', s.sha256Hex.isEmpty ? '-' : s.sha256Hex.substring(0, 16)),
        ]),
      ]),
      // Buttons stay on screen regardless of scrolling (also for adb-driven tests).
      bottomNavigationBar: SafeArea(
        child: Padding(
          padding: const EdgeInsets.all(12),
          child: Wrap(spacing: 8, runSpacing: 8, children: [
            FilledButton(
              onPressed: running
                  ? null
                  : () {
                      _applyAckSettings();
                      session.start();
                    },
              child: const Text('Start'),
            ),
            OutlinedButton(onPressed: running ? () => session.stop() : null, child: const Text('Stop')),
            OutlinedButton(onPressed: running ? null : () => session.reset(), child: const Text('Reset')),
            OutlinedButton(
              onPressed: () async {
                final status = await session.saveReport();
                if (context.mounted) {
                  ScaffoldMessenger.of(context).showSnackBar(SnackBar(content: Text('Report $status')));
                }
              },
              child: const Text('Save report'),
            ),
          ]),
        ),
      ),
    );
  }
}
