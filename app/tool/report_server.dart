// SPDX-License-Identifier: Apache-2.0
// Receives measurement reports from the phone client over the local network
// and appends them to a CSV file. Run on the peripheral host for the duration
// of a test session only:
//
//   dart run tool/report_server.dart [--port 8765] [--out ../../measurements/phone_reports.csv]
//                                    [--journal /path/to/journal.bin]
//
// Accepts POST /report with a text body of one CSV header line followed by one
// or more data lines; the header is written once per file. A report whose
// header differs from the file's (a newer app with more columns) goes to a
// sibling file named after its column count, e.g. phone_reports_41col.csv, so
// that no file mixes layouts. Anything else gets
// 404/405/413. No authentication: bind it on a trusted LAN only.
//
// With --journal, every report's sha256 is checked against the SHA-256 of the
// first last_seq * 24 bytes of the peripheral's journal (the phone starts
// from record 1 after Reset), and MATCH / MISMATCH is printed.

import 'dart:convert';
import 'dart:io';

import 'package:crypto/crypto.dart';

Future<void> main(List<String> args) async {
  var port = 8765;
  var out = '../../measurements/phone_reports.csv';
  String? journal;
  for (var i = 0; i + 1 < args.length; i += 2) {
    if (args[i] == '--port') port = int.parse(args[i + 1]);
    if (args[i] == '--out') out = args[i + 1];
    if (args[i] == '--journal') journal = args[i + 1];
  }
  const maxBody = 64 * 1024;
  final file = File(out);
  final server = await HttpServer.bind(InternetAddress.anyIPv4, port);
  stdout.writeln('report server on port $port, appending to ${file.absolute.path}');

  await for (final req in server) {
    final peer = req.connectionInfo?.remoteAddress.address ?? '?';
    if (req.uri.path != '/report') {
      req.response.statusCode = HttpStatus.notFound;
      await req.response.close();
      continue;
    }
    if (req.method != 'POST') {
      req.response.statusCode = HttpStatus.methodNotAllowed;
      await req.response.close();
      continue;
    }
    final bytes = <int>[];
    var tooBig = false;
    await for (final chunk in req) {
      bytes.addAll(chunk);
      if (bytes.length > maxBody) {
        tooBig = true;
        break;
      }
    }
    if (tooBig) {
      req.response.statusCode = HttpStatus.requestEntityTooLarge;
      await req.response.close();
      continue;
    }
    final lines = const LineSplitter().convert(utf8.decode(bytes)).where((l) => l.trim().isNotEmpty).toList();
    if (lines.length < 2) {
      req.response.statusCode = HttpStatus.badRequest;
      await req.response.close();
      continue;
    }
    final target = await _fileFor(file, lines.first);
    final exists = await target.exists() && await target.length() > 0;
    final sink = target.openWrite(mode: FileMode.append);
    if (!exists) sink.writeln(lines.first);
    for (final l in lines.skip(1)) {
      sink.writeln(l);
    }
    await sink.close();
    stdout.writeln('${DateTime.now().toIso8601String()} $peer: ${lines.length - 1} line(s) -> ${target.path}');
    final header = lines.first.split(',');
    for (final l in lines.skip(1)) {
      stdout.writeln('  $l');
      if (journal != null) stdout.writeln('  ${await _verify(journal, header, l.split(','))}');
    }
    req.response
      ..statusCode = HttpStatus.ok
      ..write('ok\n');
    await req.response.close();
  }
}

Future<File> _fileFor(File base, String header) async {
  Future<bool> fits(File f) async {
    if (!await f.exists() || await f.length() == 0) return true;
    final first = await f.openRead().transform(utf8.decoder).transform(const LineSplitter()).first;
    return first == header;
  }

  if (await fits(base)) return base;
  final cols = header.split(',').length;
  final p = base.path;
  final dot = p.lastIndexOf('.');
  final alt = File(dot > 0 ? '${p.substring(0, dot)}_${cols}col${p.substring(dot)}' : '${p}_${cols}col');
  return alt;
}

Future<String> _verify(String journalPath, List<String> header, List<String> row) async {
  final iSeq = header.indexOf('last_seq');
  final iSha = header.indexOf('sha256');
  if (iSeq < 0 || iSha < 0 || row.length != header.length) return 'cannot verify: unexpected columns';
  final records = int.tryParse(row[iSeq]) ?? -1;
  final f = File(journalPath);
  final size = await f.length();
  if (records < 0 || records * 24 > size) return 'cannot verify: journal has ${size ~/ 24} records, report says $records';
  final raf = await f.open();
  final bytes = await raf.read(records * 24);
  await raf.close();
  final expected = sha256.convert(bytes).toString();
  return expected == row[iSha]
      ? 'MATCH: SHA-256 of journal records 1..$records equals the phone\'s'
      : 'MISMATCH: journal 1..$records is $expected, phone ${row[iSha]}';
}
