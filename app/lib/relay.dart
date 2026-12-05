// SPDX-License-Identifier: Apache-2.0
// Relay of the received journal to the fleet server (server/ in this
// repository): the same rule as on the device-to-phone link, one step further.
// Records leave the phone's queue only after the server answers 200, which it
// does only after storing them; without an answer the same batch is sent
// again, oldest first. The "confirmed by the server" number is kept in a file,
// so a killed app resumes where the server stopped.
//
// The server is set at build time:
//   flutter build apk --dart-define=RELAY_URL=https://host --dart-define=RELAY_TOKEN=...
// Without RELAY_URL the relay is off.

import 'dart:async';
import 'dart:convert';
import 'dart:io';
import 'dart:typed_data';

import 'package:crypto/crypto.dart';

import 'protocol.dart';

class Relay {
  Relay({
    required this.storePath,
    required this.statePath,
    required this.available,
    required this.deviceIdSource,
    required this.log,
    String? url,
    String? token,
  })  : url = url ?? envUrl,
        token = token ?? envToken;

  static const envUrl = String.fromEnvironment('RELAY_URL');
  static const envToken = String.fromEnvironment('RELAY_TOKEN');
  static bool get configuredByBuild => envUrl.isNotEmpty && envToken.isNotEmpty;

  final String url;
  final String token;
  bool get configured => url.isNotEmpty && token.isNotEmpty;

  static const batchRecords = 2000; // 48,000 bytes per request
  static const maxBackoff = Duration(seconds: 30);

  final String storePath; // the phone's received.bin
  final String statePath; // "deviceId confirmed"
  final int Function() available; // records in received.bin
  final String? Function() deviceIdSource;
  final void Function(String) log;

  String? deviceId;
  int confirmed = 0; // last record the server confirmed
  String state = 'off'; // off, waiting, sending, up to date, retrying, stopped: <reason>
  String lastError = '';
  int requests = 0;
  int failures = 0;
  DateTime? lastConfirmedAt;

  Timer? _timer;
  bool autoTick = true;
  /// Tests: no waiting between retries.
  bool noBackoffWait = false;
  bool _busy = false;
  Duration _backoff = const Duration(seconds: 1);
  DateTime _notBefore = DateTime.fromMillisecondsSinceEpoch(0);
  int _loggedAt = 0;
  final HttpClient _http = HttpClient()..connectionTimeout = const Duration(seconds: 10);

  static String deviceIdFor(String remoteId, List<int> firstRecord) {
    final a = sha256.convert(utf8.encode(remoteId)).toString().substring(0, 8);
    final b = sha256.convert(firstRecord).toString().substring(0, 8);
    return 'dev-$a-$b';
  }

  Future<void> start() async {
    if (!configured) {
      state = 'off';
      return;
    }
    await _load();
    state = 'waiting';
    if (autoTick) _timer ??= Timer.periodic(const Duration(seconds: 1), (_) => _tick());
    log('relay: server ${Uri.parse(url).host}, confirmed $confirmed');
  }

  void stop() {
    _timer?.cancel();
    _timer = null;
  }

  /// The phone's journal was cleared: start over with a new device id.
  Future<void> reset() async {
    deviceId = null;
    confirmed = 0;
    _backoff = const Duration(seconds: 1);
    _notBefore = DateTime.fromMillisecondsSinceEpoch(0);
    try {
      await File(statePath).delete();
    } catch (_) {}
    if (configured) state = 'waiting';
  }

  Future<void> _load() async {
    try {
      final parts = (await File(statePath).readAsString()).trim().split(' ');
      if (parts.length == 2) {
        deviceId = parts[0];
        confirmed = int.parse(parts[1]);
      }
    } catch (_) {}
  }

  Future<void> _save() async {
    final tmp = File('$statePath.tmp');
    await tmp.writeAsString('$deviceId $confirmed', flush: true);
    await tmp.rename(statePath);
  }

  /// One step of the send loop (the timer calls it every second).
  Future<void> tick() => _tick();

  Future<void> _tick() async {
    if (_busy || state.startsWith('stopped')) return;
    if (DateTime.now().isBefore(_notBefore)) return;
    final have = available();
    if (confirmed > have) confirmed = have; // journal cut on open
    deviceId ??= deviceIdSource();
    if (deviceId == null) {
      state = 'waiting';
      return;
    }
    if (confirmed >= have) {
      state = 'up to date';
      return;
    }
    _busy = true;
    try {
      await _sendOne(have);
    } finally {
      _busy = false;
    }
  }

  Future<void> _sendOne(int have) async {
    final n = (have - confirmed).clamp(0, batchRecords);
    final batch = await _read(confirmed + 1, n);
    state = 'sending';
    requests++;
    int status;
    String body;
    try {
      final req = await _http
          .postUrl(Uri.parse('$url/v1/devices/$deviceId/records'))
          .timeout(const Duration(seconds: 15));
      req.headers.set(HttpHeaders.authorizationHeader, 'Bearer $token');
      req.headers.contentType = ContentType.binary;
      req.contentLength = batch.length;
      req.add(batch);
      final resp = await req.close().timeout(const Duration(seconds: 30));
      status = resp.statusCode;
      body = await resp.transform(utf8.decoder).join().timeout(const Duration(seconds: 15));
    } catch (e) {
      _fail('no answer: ${e.runtimeType}');
      return;
    }
    Map<String, dynamic> j = {};
    try {
      j = jsonDecode(body) as Map<String, dynamic>;
    } catch (_) {}
    if (status == 200) {
      final last = (j['last_seq'] as num?)?.toInt() ?? 0;
      confirmed = last.clamp(0, have);
      lastConfirmedAt = DateTime.now();
      _backoff = const Duration(seconds: 1);
      _notBefore = DateTime.fromMillisecondsSinceEpoch(0);
      lastError = '';
      await _save();
      if (confirmed - _loggedAt >= 5000 || confirmed == have) {
        _loggedAt = confirmed;
        log('relay: confirmed $confirmed of $have');
      }
      state = confirmed >= have ? 'up to date' : 'sending';
    } else if (status == 409 && j['error'] == 'gap') {
      // The server holds less than we thought: resend from what it expects.
      final next = (j['next'] as num?)?.toInt() ?? 1;
      confirmed = (next - 1).clamp(0, have);
      await _save();
      log('relay: server expects $next, resending from there');
    } else if (status == 401 || status == 409 || (status >= 400 && status < 500)) {
      state = 'stopped: HTTP $status ${j['error'] ?? ''}'.trim();
      lastError = state;
      log('relay: $state');
    } else {
      _fail('HTTP $status');
    }
  }

  void _fail(String why) {
    failures++;
    lastError = why;
    state = 'retrying in ${_backoff.inSeconds} s ($why)';
    log('relay: $why, retry in ${_backoff.inSeconds} s');
    _notBefore = noBackoffWait ? DateTime.fromMillisecondsSinceEpoch(0) : DateTime.now().add(_backoff);
    final doubled = _backoff * 2;
    _backoff = doubled > maxBackoff ? maxBackoff : doubled;
  }

  Future<Uint8List> _read(int fromSeq, int count) async {
    final raf = await File(storePath).open();
    try {
      await raf.setPosition((fromSeq - 1) * recordSize);
      return await raf.read(count * recordSize);
    } finally {
      await raf.close();
    }
  }
}
