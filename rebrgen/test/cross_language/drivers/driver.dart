// Driver of the cross language test for ebm2dart. See ../README.md for the protocol.
// run.py makes this file the library of the generated file and of formats.dart (both are parts of
// it: the members whose names start with `_` are private to the library). A native program has no
// reflection: formats.dart, which run.py writes from the generated file, has the table of the
// formats (crossFormats) and the fields and the getters of each class (crossMembers). An enum is
// an int at run time, and a u64 is its bits (sent as "i64:" when negative).
import 'dart:io';
import 'dart:typed_data';

part 'formats.dart';
part 'generated.dart';

class CrossDecoded {
  final Object value;
  final int next;
  final Uint8List Function() encode;
  CrossDecoded(this.value, this.next, this.encode);
}

// a getter that throws has no value
Object? crossTry(Object? Function() f) {
  try {
    return f();
  } catch (e) {
    return null;
  }
}

String cross_json(String s) {
  final r = StringBuffer('"');
  for (final c in s.codeUnits) {
    if (c == 0x22) {
      r.write('\\"');
    } else if (c == 0x5c) {
      r.write('\\\\');
    } else if (c < 0x20 || c >= 0x7f) {
      r.write('\\u${c.toRadixString(16).padLeft(4, '0')}');
    } else {
      r.writeCharCode(c);
    }
  }
  r.write('"');
  return r.toString();
}

String cross_int(int v) => v < 0 ? cross_json('i64:$v') : '$v';

final ByteData _crossBits = ByteData(8);

String cross_float(double v) {
  if (v.isNaN) {
    return cross_json('f:nan');
  }
  _crossBits.setFloat64(0, v);
  final hi = _crossBits.getUint32(0).toRadixString(16).padLeft(8, '0');
  final lo = _crossBits.getUint32(4).toRadixString(16).padLeft(8, '0');
  return cross_json('f:$hi$lo');
}

void cross_members(List<(String, Object?)> members, List<(String, String)> out) {
  for (final (name, x) in members) {
    if (x == null) {
      continue;
    }
    // the storage of a union belongs to the object
    final inner = name.startsWith('_') ? crossMembers(x) : null;
    if (inner != null) {
      cross_members(inner, out);
    } else {
      out.add((name, cross_dump(x)));
    }
  }
}

// A list is a JSON array; a class is a JSON object
String cross_dump(Object? v) {
  if (v == null) {
    return 'null';
  }
  if (v is bool) {
    return v ? '1' : '0';
  }
  if (v is int) {
    return cross_int(v);
  }
  if (v is double) {
    return cross_float(v);
  }
  if (v is Uint8List) {
    return '[${v.join(',')}]';
  }
  if (v is List) {
    return '[${v.map(cross_dump).join(',')}]';
  }
  final members = crossMembers(v);
  if (members == null) {
    return cross_json('unknown:${v.runtimeType}');
  }
  final out = <(String, String)>[];
  cross_members(members, out);
  return '{${out.map((e) => '${cross_json(e.$1)}:${e.$2}').join(',')}}';
}

// A BgnException is a check that the generated code makes (an error report, an assertion, the
// end of the input). The others (an index out of range, a stack overflow) are crashes.
(String, bool) cross_describe(Object e) {
  if (e is BgnException) {
    return (e.toString(), false);
  }
  return ('${e.runtimeType}: $e', true);
}

List<(String, String)> cross_run(CrossDecoded Function(Uint8List) f, Uint8List data) {
  final CrossDecoded decoded;
  try {
    decoded = f(data);
  } catch (e) {
    final (text, crash) = cross_describe(e);
    return [('s', cross_json('decode')), ('e', cross_json(text)), ('c', crash ? 'true' : 'false')];
  }
  final res = <(String, String)>[('n', '${decoded.next}'), ('v', cross_dump(decoded.value))];
  try {
    final encoded = decoded.encode();
    res.add(('s', cross_json('ok')));
    res.add(('o', cross_json(encoded.map((b) => b.toRadixString(16).padLeft(2, '0')).join())));
  } catch (e) {
    final (text, crash) = cross_describe(e);
    res.add(('s', cross_json('encode')));
    res.add(('e', cross_json(text)));
    res.add(('c', crash ? 'true' : 'false'));
  }
  return res;
}

Uint8List cross_hex(String s) {
  final out = Uint8List(s.length ~/ 2);
  for (var i = 0; i < out.length; i++) {
    out[i] = int.parse(s.substring(i * 2, i * 2 + 2), radix: 16);
  }
  return out;
}

void main(List<String> args) {
  final start = int.parse(args[1]);
  final lines = File(args[0]).readAsStringSync().split('\n');
  for (var i = 0; i < lines.length; i++) {
    final line = lines[i];
    if (i < start || line.isEmpty) {
      continue;
    }
    final tab = line.indexOf('\t');
    final name = tab < 0 ? line : line.substring(0, tab);
    final hex = tab < 0 ? '' : line.substring(tab + 1);
    // a format inside another one is a class of the file as well
    final format = crossFormats[name] ?? crossFormats[name.split('.').last];
    final res = format != null
        ? cross_run(format, cross_hex(hex))
        : [('s', cross_json('decode')), ('e', cross_json('no format $name')), ('c', 'true')];
    res.add(('i', '$i'));
    stdout.writeln('{${res.map((e) => '${cross_json(e.$1)}:${e.$2}').join(',')}}');
  }
  // the end of main writes what is left in stdout (exit() would not)
}
