// SPDX-License-Identifier: Apache-2.0
// BLE central logic: scan by service UUID, connect, negotiate, subscribe,
// START/ACK protocol, integrity checks, automatic reconnect, statistics, and
// the vehicle-side state from the Status heartbeat and Live Data
// (docs/protocol.md).
// No UI code here; the screen polls the public fields four times a second.

import 'dart:async';
import 'dart:io';
import 'dart:typed_data';

import 'package:crypto/crypto.dart';
import 'package:device_info_plus/device_info_plus.dart';
import 'package:flutter_blue_plus/flutter_blue_plus.dart';
import 'package:flutter/services.dart';
import 'package:path_provider/path_provider.dart';

import 'heartbeat.dart';
import 'protocol.dart';
import 'relay.dart';
import 'store.dart';
import 'vehicle_data.dart';

enum LinkState { idle, scanning, connecting, streaming, stalled, disconnected }

enum PhyChoice { le1m, le2m }

class Settings {
  ConnectionPriority priority = ConnectionPriority.balanced;
  PhyChoice phy = PhyChoice.le1m;
  int ackEvery = 128; // N
  int ackIntervalMs = 200; // T
  int mtu = 517; // ATT MTU requested after connecting (23..517)
}

class _LinkLost implements Exception {
  _LinkLost(this.reason);
  final String reason;
  @override
  String toString() => reason;
}

class JournalSession {
  final Settings settings = Settings();

  // ---- state shown on screen ----
  LinkState state = LinkState.idle;
  String lastEvent = '';
  int? mtu;
  bool? phy2mSupported;
  String requestedPriority = '-';
  String requestedPhy = '-';
  int journalLastSeq = 0; // from Status
  int window = 0; // from Status
  int effectiveAckEvery = 128;

  Receiver rx = Receiver(1);
  int notifications = 0;
  int restartsSent = 0;
  int sessions = 0;
  int reconnects = 0;
  int acksSent = 0;
  int ackErrors = 0;

  // ---- heartbeat (docs/protocol.md) ----
  final HeartbeatMonitor monitor = HeartbeatMonitor();
  final Stopwatch _clock = Stopwatch()..start();
  int get _nowMs => _clock.elapsedMilliseconds;
  int get nowMs => _nowMs; // the clock the monitor uses
  VehicleState vehicleState = VehicleState.linkLost;
  String vehicleDetail = 'not connected';
  int statusNotifications = 0;
  int maxStatusGapMs = 0;
  int _lastStatusMs = -1;
  int liveRecords = 0;
  /// Engine speed, wheel speed, distance, hours, VIN, fault codes (vehicle_data.dart).
  VehicleData vehicle = VehicleData();
  int eventsReceived = 0;
  final List<int> _anchorsSent = [];
  int anchorsReceived = 0;
  int anchorsMatched = 0;
  int malformedRecords = 0;
  int stateChanges = 0;
  bool _liveAvailable = false;
  bool get liveAvailable => _liveAvailable;

  DateTime? firstStart; // first START of this measurement
  DateTime? drainCompleteAt; // when lastInOrder reached the journal end seen at first START
  int drainTarget = 0;
  double currentKBps = 0;
  double currentRecordsPerSec = 0;

  // ---- internals ----
  bool _running = false;
  final BytesBuilder _accepted = BytesBuilder(copy: false);
  String _sha = '';
  int _shaLen = -1;
  BluetoothDevice? _device;
  BluetoothCharacteristic? _control;
  final List<StreamSubscription> _subs = [];
  Timer? _tick;
  Completer<void>? _lost;
  bool _ackInFlight = false;
  int _lastAcked = 0;
  DateTime _lastAckTime = DateTime.now();
  DateTime? _restartSentAt;
  int _rateAccepted = 0;
  DateTime _rateTime = DateTime.now();

  bool get running => _running;
  int get acceptedBytes => rx.accepted * recordSize;

  double get averageRecordsPerNotification =>
      notifications == 0 ? 0 : (rx.accepted + rx.duplicates + rx.discarded) / notifications;

  /// Seconds from the first START to the end of the drain (or to now).
  double get elapsedSeconds {
    final start = firstStart;
    if (start == null) return 0;
    final end = drainCompleteAt ?? DateTime.now();
    return end.difference(start).inMicroseconds / 1e6;
  }

  double get averageKBps => elapsedSeconds > 0 ? acceptedBytes / 1000 / elapsedSeconds : 0;
  double get averageRecordsPerSec => elapsedSeconds > 0 ? rx.accepted / elapsedSeconds : 0;

  /// SHA-256 over the raw bytes of all accepted records, in order.
  String get sha256Hex {
    if (_shaLen != _accepted.length) {
      _sha = sha256.convert(_accepted.toBytes()).toString();
      _shaLen = _accepted.length;
    }
    return _sha;
  }

  void _event(String s) {
    lastEvent = '${DateTime.now().toIso8601String().substring(11, 23)} $s';
    // ignore: avoid_print
    print('ackline: $s');
  }

  // ---- persistence ----

  RecordStore? _store;
  String? _idFile;
  Relay? relay; // phone -> server, off unless RELAY_URL was set at build time
  List<int>? _firstRecord;
  int resumedFrom = 0; // records restored from storage at app start

  /// Loads the records kept from earlier runs of the app, so that a killed
  /// app resumes from the next record and the SHA-256 still covers 1..N.
  Future<void> init() async {
    if (_store != null) return;
    final dir = await getApplicationSupportDirectory();
    final store = RecordStore('${dir.path}/received.bin');
    final bytes = await store.open();
    _store = store;
    _accepted.clear();
    if (bytes.isNotEmpty) _accepted.add(Uint8List.fromList(bytes));
    _shaLen = -1;
    rx = Receiver(store.records + 1);
    _lastAcked = store.records;
    resumedFrom = store.records;
    _idFile = '${dir.path}/peripheral_id.txt';
    final idf = File(_idFile!);
    if (await idf.exists()) {
      final id = (await idf.readAsString()).trim();
      if (id.isNotEmpty) _knownRemoteId = id;
    }
    final r = Relay(
      storePath: store.path,
      statePath: '${dir.path}/relay_state.txt',
      available: () => _store?.records ?? 0,
      deviceIdSource: _relayDeviceId,
      log: _event,
    );
    relay = r;
    await r.start();
    _event(store.records > 0
        ? 'restored ${store.records} records from storage'
            '${store.truncatedBytes > 0 ? ' (cut ${store.truncatedBytes} damaged bytes)' : ''}'
        : 'storage empty');
  }

  /// Server-side name of this journal: a hash of the peripheral's address and
  /// of the journal's first record (a new journal gets a new name).
  String? _relayDeviceId() {
    final id = _knownRemoteId;
    final store = _store;
    if (id == null || store == null || store.records == 0) return null;
    if (_firstRecord == null) {
      final raf = File(store.path).openSync();
      try {
        _firstRecord = raf.readSync(recordSize);
      } finally {
        raf.closeSync();
      }
    }
    return Relay.deviceIdFor(id, _firstRecord!);
  }

  void _rememberRemoteId(String id) {
    if (id == _knownRemoteId) return;
    _knownRemoteId = id;
    final f = _idFile;
    if (f != null) File(f).writeAsStringSync(id);
  }

  // ---- public controls ----

  // The session runs inside an Android foreground service (SessionService),
  // as a driver app must: otherwise Android throttles and then freezes the
  // app once the screen is off, while the Bluetooth link stays up.
  static const _service = MethodChannel('ackline/service');
  bool serviceRunning = false;

  Future<void> _serviceCall(String method, [String? text]) async {
    try {
      await _service.invokeMethod(method, {'text': text});
      if (method == 'start') serviceRunning = true;
      if (method == 'stop') serviceRunning = false;
    } on PlatformException catch (e) {
      _event('foreground service $method failed: ${e.message}');
    } on MissingPluginException {
      // unit tests: no platform side
    }
  }

  Future<void> start() async {
    if (_running) return;
    await init();
    _running = true;
    await _serviceCall('start', 'Scanning for the vehicle');
    _event('foreground service ${serviceRunning ? 'started' : 'not running'}');
    await FlutterBluePlus.setLogLevel(LogLevel.warning, color: false);
    try {
      phy2mSupported = (await FlutterBluePlus.getPhySupport()).le2M;
    } catch (_) {
      phy2mSupported = null;
    }
    unawaited(_loop());
  }

  Future<void> stop() async {
    _running = false;
    _lost?.complete();
    await _teardown(disconnect: true);
    state = LinkState.idle;
    await _serviceCall('stop');
  }

  /// Forgets all received records, on screen and in storage.
  Future<void> reset() async {
    await init();
    await _store?.reset();
    _firstRecord = null;
    await relay?.reset();
    resumedFrom = 0;
    rx = Receiver(1);
    _accepted.clear();
    _shaLen = -1;
    notifications = 0;
    restartsSent = 0;
    sessions = 0;
    reconnects = 0;
    acksSent = 0;
    ackErrors = 0;
    statusNotifications = 0;
    maxStatusGapMs = 0;
    liveRecords = 0;
    vehicle = VehicleData();
    eventsReceived = 0;
    _anchorsSent.clear();
    anchorsReceived = 0;
    anchorsMatched = 0;
    malformedRecords = 0;
    stateChanges = 0;
    firstStart = null;
    drainCompleteAt = null;
    drainTarget = 0;
    _lastAcked = 0;
    currentKBps = 0;
    currentRecordsPerSec = 0;
    _event('reset');
  }

  // ---- connection loop ----

  Future<void> _loop() async {
    while (_running) {
      try {
        await _session();
      } on _LinkLost catch (e) {
        _event('link lost: $e');
      } catch (e) {
        _event('session failed: $e');
      }
      monitor.onDisconnect();
      _updateState();
      await _teardown(disconnect: true);
      if (!_running) break;
      state = LinkState.disconnected;
      reconnects++;
      await Future<void>.delayed(const Duration(seconds: 1));
    }
  }

  Future<void> _session() async {
    state = LinkState.scanning;
    if (FlutterBluePlus.adapterStateNow != BluetoothAdapterState.on) {
      _event('waiting for Bluetooth');
      await FlutterBluePlus.adapterState.firstWhere((s) => s == BluetoothAdapterState.on || !_running);
      if (!_running) return;
    }

    final device = await _scan();
    if (device == null) return;
    _device = device;

    state = LinkState.connecting;
    _lost = Completer<void>();
    await device.connect(timeout: const Duration(seconds: 15), mtu: null);
    _subs.add(device.connectionState.listen((s) {
      if (s == BluetoothConnectionState.disconnected && !(_lost?.isCompleted ?? true)) {
        _lost!.completeError(_LinkLost('disconnected'));
      }
    }));

    mtu = await device.requestMtu(settings.mtu);
    requestedPriority = settings.priority.name;
    await device.requestConnectionPriority(connectionPriorityRequest: settings.priority);
    if (settings.phy == PhyChoice.le2m) {
      requestedPhy = '2M';
      await device.setPreferredPhy(
          txPhy: Phy.le2m.mask, rxPhy: Phy.le2m.mask, option: PhyCoding.noPreferred);
    } else {
      requestedPhy = '1M';
      await device.setPreferredPhy(
          txPhy: Phy.le1m.mask, rxPhy: Phy.le1m.mask, option: PhyCoding.noPreferred);
    }

    // Services are always rediscovered; after a peripheral restart the
    // handles change and Android's GATT cache can be stale.
    var services = await device.discoverServices();
    var chars = _findCharacteristics(services);
    if (chars == null) {
      _event('characteristics not found; clearing GATT cache');
      await device.clearGattCache();
      services = await device.discoverServices();
      chars = _findCharacteristics(services);
      if (chars == null) throw _LinkLost('Ackline service not found after cache clear');
    }
    final (data, control, status, liveChar) = chars;
    _rememberRemoteId(device.remoteId.str);
    _control = control;

    final st = PeripheralStatus.decode(await status.read());
    if (st == null) throw _LinkLost('bad Status length');
    journalLastSeq = st.lastSeq;
    window = st.window;
    effectiveAckEvery = settings.ackEvery;
    if (window > 1 && effectiveAckEvery > window ~/ 2) effectiveAckEvery = window ~/ 2;
    if (rx.nextExpected > st.lastSeq + 1) {
      throw _LinkLost('phone holds ${rx.lastInOrder} records but the journal has ${st.lastSeq}; press Reset');
    }

    _subs.add(data.onValueReceived.listen(_onData));
    await data.setNotifyValue(true);

    // Heartbeat and live values, then the time anchor, then START. The
    // monitor's session starts first: a Status may arrive before
    // setNotifyValue returns.
    monitor.startSession(_nowMs);
    _subs.add(status.onValueReceived.listen(_onStatus));
    await status.setNotifyValue(true);
    _liveAvailable = liveChar != null;
    if (liveChar != null) {
      _subs.add(liveChar.onValueReceived.listen(_onLive));
      await liveChar.setNotifyValue(true);
    }
    final anchorMs = DateTime.now().millisecondsSinceEpoch;
    try {
      await control.write(encodeTimeAnchor(anchorMs));
      _anchorsSent.add(anchorMs);
    } catch (e) {
      _event('TIME_ANCHOR failed: $e');
    }

    sessions++;
    if (firstStart == null) {
      drainTarget = st.lastSeq;
      firstStart = DateTime.now();
    }
    rx.restartPending = false;
    _ackInFlight = false;
    _lastAcked = rx.lastInOrder;
    _lastAckTime = DateTime.now();
    final from = rx.nextExpected; // records may arrive before write() returns
    await control.write(encodeControl(ControlCommand.start, from));
    _event('START $from (journal ${st.firstSeq}..${st.lastSeq}, MTU $mtu)');
    state = LinkState.streaming;
    _rateAccepted = rx.accepted;
    _rateTime = DateTime.now();

    _tick = Timer.periodic(const Duration(milliseconds: 20), (_) => _onTick());
    await _lost!.future;
  }

  // Address of the peripheral after the first successful connection. Scanning
  // also matches it, because after a controller reset the peripheral was seen
  // advertising empty packets (no service UUID) until it re-registered its
  // advertisement; the peripheral uses a fixed public address.
  String? _knownRemoteId;

  Future<BluetoothDevice?> _scan() async {
    final target = Guid(serviceUuid);
    while (_running) {
      final known = _knownRemoteId;
      _event(known == null ? 'scanning' : 'scanning (service UUID or $known)');
      final found = Completer<BluetoothDevice>();
      final sub = FlutterBluePlus.onScanResults.listen((results) {
        for (final r in results) {
          final match = r.advertisementData.serviceUuids.contains(target) ||
              (known != null && r.device.remoteId.str == known);
          if (match && !found.isCompleted) found.complete(r.device);
        }
      });
      try {
        // Android ORs the filters: service UUID, or the known address.
        await FlutterBluePlus.startScan(
            withServices: [target],
            withRemoteIds: known == null ? const [] : [known],
            timeout: const Duration(seconds: 10));
        final device = await found.future.timeout(const Duration(seconds: 10));
        await FlutterBluePlus.stopScan();
        _event('found ${device.remoteId}');
        return device;
      } on TimeoutException {
        _event('not found, rescanning');
      } finally {
        await sub.cancel();
      }
    }
    return null;
  }

  (BluetoothCharacteristic, BluetoothCharacteristic, BluetoothCharacteristic, BluetoothCharacteristic?)?
      _findCharacteristics(List<BluetoothService> services) {
    for (final s in services) {
      if (s.uuid != Guid(serviceUuid)) continue;
      BluetoothCharacteristic? data, control, status, live;
      for (final c in s.characteristics) {
        if (c.uuid == Guid(journalDataUuid)) data = c;
        if (c.uuid == Guid(controlUuid)) control = c;
        if (c.uuid == Guid(statusUuid)) status = c;
        if (c.uuid == Guid(liveDataUuid)) live = c;
      }
      if (data != null && control != null && status != null) return (data, control, status, live);
    }
    return null;
  }

  // ---- heartbeat path ----

  void _onStatus(List<int> value) {
    final now = _nowMs;
    final st = PeripheralStatus.decode(value);
    if (st == null) return;
    if (_lastStatusMs >= 0 && now - _lastStatusMs > maxStatusGapMs) maxStatusGapMs = now - _lastStatusMs;
    _lastStatusMs = now;
    statusNotifications++;
    journalLastSeq = st.lastSeq;
    monitor.onStatus(st, now);
    _updateState();
  }

  void _onLive(List<int> value) {
    final now = _nowMs;
    if (value.isEmpty || value.length % recordSize != 0) return;
    for (var off = 0; off < value.length; off += recordSize) {
      final r = decodeRecord(value, off);
      if (r == null || r.seq != 0 || r.type != typeFrame) continue;
      liveRecords++;
      monitor.onLive(r, now);
      vehicle.onFrame(r);
      // One line per live value for the latency test (docs/test-bench.md):
      // identifier, the record's time on the device, the phone's wall clock.
      // ignore: avoid_print
      print('ackline: live ${r.id.toRadixString(16).toUpperCase().padLeft(8, "0")} ts=${r.timestampMs} rx=${DateTime.now().millisecondsSinceEpoch}');
    }
    _updateState();
  }

  /// Logs every change of the vehicle-side state ("ackline: state: A -> B");
  /// the heartbeat tests time transitions from these lines.
  void _updateState() {
    final now = _nowMs;
    final s = monitor.evaluate(now);
    vehicleDetail = monitor.detail(now);
    if (s == vehicleState && stateChanges > 0) return;
    _event('state: ${stateChanges > 0 ? vehicleState.label : '-'} -> ${s.label}'
        '${vehicleDetail.isEmpty ? '' : ' ($vehicleDetail)'}');
    vehicleState = s;
    stateChanges++;
    if (serviceRunning) {
      unawaited(_serviceCall('update', vehicleDetail.isEmpty ? s.label : '${s.label} ($vehicleDetail)'));
    }
  }

  /// Device events and time anchors arriving in the journal.
  void _noteRecord(List<int> bytes, int offset) {
    final r = decodeRecord(bytes, offset);
    if (r == null) return;
    if (!r.wellFormed) {
      malformedRecords++;
      return;
    }
    if (r.type == typeFrame) vehicle.onFrame(r);
    if (r.type == typeTimeAnchor) {
      anchorsReceived++;
      var clientMs = 0;
      for (var i = 5; i >= 0; i--) {
        clientMs = (clientMs << 8) | r.data[i];
      }
      final ours = _anchorsSent.contains(clientMs);
      if (ours) anchorsMatched++;
      _event('time anchor seq ${r.seq}: peripheral ${r.timestampMs - clientMs >= 0 ? '+' : ''}'
          '${r.timestampMs - clientMs} ms${ours ? ', sent by this app' : ''}');
    } else if (r.type == typeEvent) {
      eventsReceived++;
    }
  }

  // ---- data path ----

  void _onData(List<int> value) {
    monitor.onJournalData(_nowMs);
    notifications++;
    final packet = BytesBuilder(copy: false);
    final res = rx.onPacket(value, (bytes, offset) {
      packet.add(Uint8List.fromList(bytes.sublist(offset, offset + recordSize)));
      _noteRecord(bytes, offset);
    });
    if (packet.length > 0) {
      final accepted = packet.takeBytes();
      _store?.append(accepted); // one write per notification
      _accepted.add(accepted);
    }
    if (res.needRestart) _sendStart('gap at ${rx.nextExpected}');
    if (drainCompleteAt == null && drainTarget > 0 && rx.lastInOrder >= drainTarget) {
      drainCompleteAt = DateTime.now();
      _event('journal drained: ${rx.lastInOrder} records in ${elapsedSeconds.toStringAsFixed(1)} s, '
          'max Status gap $maxStatusGapMs ms, reconnects $reconnects, '
          'anchors back $anchorsMatched/${_anchorsSent.length}, events $eventsReceived');
      // Report automatically once the measured drain is complete.
      unawaited(saveReport());
    }
  }

  void _sendStart(String why) {
    final c = _control;
    if (c == null) return;
    rx.restartPending = true;
    _restartSentAt = DateTime.now();
    restartsSent++;
    _event('$why: START ${rx.nextExpected}');
    c.write(encodeControl(ControlCommand.start, rx.nextExpected)).catchError((Object e) {
      _event('START failed: $e');
    });
  }

  void _onTick() {
    final now = DateTime.now();

    // ACK every N records or every T ms, at most one in flight.
    final unacked = rx.lastInOrder - _lastAcked;
    final c = _control;
    if (c != null &&
        !_ackInFlight &&
        unacked > 0 &&
        (unacked >= effectiveAckEvery ||
            now.difference(_lastAckTime).inMilliseconds >= settings.ackIntervalMs)) {
      final seq = rx.lastInOrder;
      _ackInFlight = true;
      _lastAcked = seq;
      _lastAckTime = now;
      acksSent++;
      c.write(encodeControl(ControlCommand.ack, seq)).then((_) {
        _ackInFlight = false;
      }, onError: (Object e) {
        _ackInFlight = false;
        ackErrors++;
      });
    }

    // A restart that got no answer is sent again.
    final rs = _restartSentAt;
    if (rx.restartPending && rs != null && now.difference(rs).inMilliseconds > 2000) {
      _sendStart('restart unanswered');
    }

    // Current rate, once a second.
    final dt = now.difference(_rateTime).inMicroseconds / 1e6;
    if (dt >= 1) {
      final n = rx.accepted - _rateAccepted;
      currentRecordsPerSec = n / dt;
      currentKBps = n * recordSize / 1000 / dt;
      _rateAccepted = rx.accepted;
      _rateTime = now;
    }

    // Vehicle-side state; "link lost" is shown after 2 s without any
    // notification, the link is dropped only after 6 s (longer than the
    // phone's 5 s supervision timeout, so a short fade does not cost a
    // full reconnect).
    _updateState();
    final ms = _nowMs;
    state = vehicleState == VehicleState.linkLost ? LinkState.stalled : LinkState.streaming;
    if (monitor.reconnectDue(ms) && !(_lost?.isCompleted ?? true)) {
      _lost!.completeError(_LinkLost('no notification for ${monitor.cfg.reconnectMs ~/ 1000} s'));
    }
  }

  Future<void> _teardown({required bool disconnect}) async {
    _tick?.cancel();
    _tick = null;
    for (final s in _subs) {
      await s.cancel();
    }
    _subs.clear();
    _control = null;
    final d = _device;
    _device = null;
    if (disconnect && d != null) {
      try {
        await d.disconnect(queue: false);
      } catch (_) {}
    }
    try {
      await FlutterBluePlus.stopScan();
    } catch (_) {}
  }

  // ---- report ----

  static const _reportHeader =
      'time,manufacturer,model,android,sdk,security_patch,priority,phy_requested,phy2m_supported,'
      'ack_every,ack_interval_ms,window,mtu,records,last_seq,journal_last,notifications,'
      'records_per_notification,gaps,restarts_sent,duplicates,discarded,crc_errors,format_errors,'
      'sessions,reconnects,acks,ack_errors,seconds,kB_s,records_s,drain_complete,sha256,'
      'status_notifications,max_status_gap_ms,live_records,live_ids,events,anchors_sent,'
      'anchors_received,anchors_matched,malformed,state_changes,final_state';

  /// Report receiver on the test host, set at build time:
  /// `flutter build apk --debug --dart-define=REPORT_URL=http://host:8765/report`.
  static const reportUrl = String.fromEnvironment('REPORT_URL');

  /// Appends one CSV line to report.csv in the app's external files
  /// directory (pull with `adb pull /sdcard/Android/data/<package>/files/report.csv`)
  /// and, if REPORT_URL was set at build time, posts it to the test host.
  /// Returns a short status for the screen.
  Future<String> saveReport() async {
    final dir = await getExternalStorageDirectory() ?? await getApplicationDocumentsDirectory();
    final file = File('${dir.path}/report.csv');
    final info = await DeviceInfoPlugin().androidInfo;
    if (!await file.exists()) {
      await file.writeAsString('$_reportHeader\n');
    }
    final line = [
      DateTime.now().toIso8601String(),
      info.manufacturer,
      info.model,
      info.version.release,
      info.version.sdkInt,
      info.version.securityPatch ?? '',
      requestedPriority,
      requestedPhy,
      phy2mSupported ?? '',
      effectiveAckEvery,
      settings.ackIntervalMs,
      window,
      mtu ?? '',
      rx.accepted,
      rx.lastInOrder,
      journalLastSeq,
      notifications,
      averageRecordsPerNotification.toStringAsFixed(2),
      rx.gaps,
      restartsSent,
      rx.duplicates,
      rx.discarded,
      rx.crcErrors,
      rx.formatErrors,
      sessions,
      reconnects,
      acksSent,
      ackErrors,
      elapsedSeconds.toStringAsFixed(3),
      averageKBps.toStringAsFixed(2),
      averageRecordsPerSec.toStringAsFixed(1),
      drainCompleteAt != null ? 'yes' : 'no',
      sha256Hex,
      statusNotifications,
      maxStatusGapMs,
      liveRecords,
      monitor.liveIds.length,
      eventsReceived,
      _anchorsSent.length,
      anchorsReceived,
      anchorsMatched,
      malformedRecords,
      stateChanges,
      vehicleState.label,
    ].join(',');
    await file.writeAsString('$line\n', mode: FileMode.append);
    var status = 'saved on phone';
    if (reportUrl.isNotEmpty) {
      status += await _postReport('$_reportHeader\n$line\n');
    }
    _event('report: $status');
    return status;
  }

  Future<String> _postReport(String body) async {
    final client = HttpClient()..connectionTimeout = const Duration(seconds: 5);
    try {
      final req = await client.postUrl(Uri.parse(reportUrl));
      req.headers.contentType = ContentType('text', 'csv', charset: 'utf-8');
      req.write(body);
      final resp = await req.close().timeout(const Duration(seconds: 5));
      await resp.drain<void>();
      return resp.statusCode == 200 ? ', sent to host' : ', host answered ${resp.statusCode}';
    } catch (e) {
      return ', NOT sent ($e)';
    } finally {
      client.close(force: true);
    }
  }
}
