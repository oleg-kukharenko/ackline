// SPDX-License-Identifier: Apache-2.0
// The relay against a small in-test HTTP server that behaves like
// server/main.go: 200 with last_seq after storing, 409 gap with next, and
// 503 on demand. Records are built by hand, as in protocol_test.dart.

import 'dart:convert';
import 'dart:io';
import 'dart:typed_data';

import 'package:flutter_test/flutter_test.dart';
import 'package:ackline/protocol.dart';
import 'package:ackline/relay.dart';

Uint8List rec(int seq) {
  final b = Uint8List(recordSize);
  final v = ByteData.sublistView(b);
  v.setUint32(0, seq, Endian.little);
  v.setUint32(10, 0x0CF00400, Endian.little);
  for (var i = 14; i < 22; i++) {
    b[i] = (seq + i) & 0xFF;
  }
  v.setUint16(22, crc16CcittFalse(b, 0, 22), Endian.little);
  return b;
}

void main() {
  late HttpServer srv;
  late Directory dir;
  final stored = BytesBuilder(copy: false);
  var last = 0;
  var fail503 = 0; // answer 503 this many times
  var forceGapOnce = false;
  var requests = 0;

  setUp(() async {
    dir = await Directory.systemTemp.createTemp('relay');
    stored.clear();
    last = 0;
    fail503 = 0;
    forceGapOnce = false;
    requests = 0;
    srv = await HttpServer.bind(InternetAddress.loopbackIPv4, 0);
    srv.listen((req) async {
      requests++;
      final body = await req.fold<BytesBuilder>(BytesBuilder(), (b, d) => b..add(d)).then((b) => b.takeBytes());
      final resp = req.response..headers.contentType = ContentType.json;
      if (req.headers.value('authorization') != 'Bearer t') {
        resp.statusCode = 401;
      } else if (fail503 > 0) {
        fail503--;
        resp.statusCode = 503;
        resp.write('{"error":"test_fault"}');
      } else if (forceGapOnce) {
        forceGapOnce = false;
        resp.statusCode = 409;
        resp.write(jsonEncode({'error': 'gap', 'next': last + 1}));
      } else {
        final first = ByteData.sublistView(body).getUint32(0, Endian.little);
        if (first > last + 1) {
          resp.statusCode = 409;
          resp.write(jsonEncode({'error': 'gap', 'next': last + 1}));
        } else {
          final n = body.length ~/ recordSize;
          final fresh = first + n - 1 - last;
          if (fresh > 0) stored.add(body.sublist((n - fresh) * recordSize));
          if (fresh > 0) last += fresh;
          resp.write(jsonEncode({'last_seq': last}));
        }
      }
      await resp.close();
    });
  });

  tearDown(() async {
    await srv.close(force: true);
    await dir.delete(recursive: true);
  });

  Future<(Relay, File)> make(int records) async {
    final f = File('${dir.path}/received.bin');
    final b = BytesBuilder();
    for (var s = 1; s <= records; s++) {
      b.add(rec(s));
    }
    await f.writeAsBytes(b.takeBytes());
    final r = Relay(
      storePath: f.path,
      statePath: '${dir.path}/relay_state.txt',
      available: () => f.lengthSync() ~/ recordSize,
      deviceIdSource: () => 'dev-test',
      log: (_) {},
      url: 'http://127.0.0.1:${srv.port}',
      token: 't',
    )
      ..autoTick = false
      ..noBackoffWait = true;
    await r.start();
    return (r, f);
  }

  test('confirms in batches, the server holds the journal byte for byte', () async {
    final (r, f) = await make(4500);
    for (var i = 0; i < 10 && r.confirmed < 4500; i++) {
      await r.tick();
    }
    expect(r.confirmed, 4500);
    expect(stored.toBytes(), await f.readAsBytes());
    expect(requests, 3); // 2000 + 2000 + 500
  });

  test('retries after 503 without losing or repeating records', () async {
    final (r, f) = await make(3000);
    fail503 = 3;
    for (var i = 0; i < 10 && r.confirmed < 3000; i++) {
      await r.tick();
    }
    expect(r.failures, 3);
    expect(r.confirmed, 3000);
    expect(stored.toBytes(), await f.readAsBytes());
  });

  test('a gap answer makes it resend from what the server expects', () async {
    final (r, f) = await make(2500);
    await r.tick(); // 1..2000 stored
    r.confirmed = 2200; // pretend the phone lost track
    forceGapOnce = true;
    for (var i = 0; i < 10 && r.confirmed < 2500; i++) {
      await r.tick();
    }
    expect(r.confirmed, 2500);
    expect(stored.toBytes(), await f.readAsBytes());
  });

  test('the confirmed number survives a restart of the app', () async {
    final (r, _) = await make(1000);
    await r.tick();
    expect(r.confirmed, 1000);
    final r2 = Relay(
      storePath: '${dir.path}/received.bin',
      statePath: '${dir.path}/relay_state.txt',
      available: () => 1000,
      deviceIdSource: () => 'dev-test',
      log: (_) {},
      url: 'http://127.0.0.1:${srv.port}',
      token: 't',
    )..autoTick = false;
    await r2.start();
    expect(r2.confirmed, 1000);
    expect(r2.deviceId, 'dev-test');
  });
}
