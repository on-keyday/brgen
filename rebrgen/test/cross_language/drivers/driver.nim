# Driver of the cross language test for ebm2nim. See ../README.md for the protocol.
# run.py compiles it with the generated file (generated.nim) and formats.nim, which it writes from
# the generated file: the table of the formats and the getters of each object (crossGetters).
# The fields are read by fieldPairs: the union objects (`kind` and the members m0, m1 ...) give the
# fields of the member that they hold, as members of the object that has them.
import std/[os, strutils, options, typetraits, sequtils]
from std/unicode import Rune, runes, validateUtf8
import generated, renamed

proc crossJsonUnit(result: var string, c: int) =
  result.add("\\u" & toHex(c, 4).toLowerAscii)

proc crossJson*(s: string): string =
  result = "\""
  # a name that is not ASCII (データ) is UTF-8: write its letters, not its bytes; other bytes one by one
  let letters = validateUtf8(s) == -1
  for r in (if letters: toSeq(s.runes) else: toSeq(s.items).mapIt(Rune(ord(it)))):
    let c = int(r)
    if c == ord('"'): result.add("\\\"")
    elif c == ord('\\'): result.add("\\\\")
    elif c < 0x20 or (c >= 0x7f and c < 0x10000): crossJsonUnit(result, c)
    elif c >= 0x10000:
      crossJsonUnit(result, 0xd800 + ((c - 0x10000) shr 10))
      crossJsonUnit(result, 0xdc00 + ((c - 0x10000) and 0x3ff))
    else: result.add(char(c))
  result.add("\"")

# the name in the .bgn: ebm2nim adds X to a word of its own code (run.py lists them in renamed.nim)
proc crossName(k: string): string =
  let soft = k.startsWith("?")
  result = if soft: k[1 .. ^1] else: k
  if result in crossRenamed:
    result.setLen(result.len - 1)
  if soft:
    result = "?" & result

# a field of this name is in res already: run.py compares names without case and `_`, and a getter
# ("?name") of a field that is there does not count
proc crossHas(res: seq[(string, string)], name: string): bool =
  let n = crossName(name).replace("_", "").toLowerAscii
  for (k, _) in res:
    if crossName(k).replace("_", "").toLowerAscii == n:
      return true

proc crossInt(v: int64): string =
  if v < 0: crossJson("i64:" & $v) else: $v

proc crossFloat(v: float64): string =
  if v != v: crossJson("f:nan") else: crossJson("f:" & toHex(cast[uint64](v), 16).toLowerAscii)

proc crossDump*[T](v: T): string

proc crossMembers[T](v: T, res: var seq[(string, string)]) =
  when T is ref:
    if v != nil:
      crossMembers(v[], res)
  else:
    for name, x in fieldPairs(v):
      when name == "kind" and compiles(v.m0):
        discard
      elif compiles(x.kind) and compiles(x.m0):
        # the storage of a union belongs to v: the member that it holds
        var i = 0
        for mname, m in fieldPairs(x):
          when mname != "kind":
            if x.kind == i + 1:
              when compiles(crossMembers(m, res)) and (typeof(m) is object or typeof(m) is ref):
                crossMembers(m, res)
              else:
                res.add((name, crossDump(m)))
            inc i
      else:
        when typeof(x) is ref:
          if x != nil:
            res.add((name, crossDump(x)))
        elif typeof(x) is Option:
          if x.isSome:
            res.add((name, crossDump(x.get)))
        elif typeof(x) is BgnReader:
          discard
        else:
          res.add((name, crossDump(x)))
    when compiles(crossGetters(v, res)):
      crossGetters(v, res)

proc crossDump*[T](v: T): string =
  when T is bool:
    result = if v: "1" else: "0"
  elif T is uint64:
    result = $v
  elif T is SomeUnsignedInt:
    result = $v
  elif T is SomeSignedInt:
    result = crossInt(int64(v))
  elif T is float32 or T is float64:
    result = crossFloat(float64(v))
  elif T is distinct:
    result = crossDump(distinctBase(T)(v))
  elif T is seq or T is array:
    var parts: seq[string]
    for x in v:
      parts.add(crossDump(x))
    result = "[" & parts.join(",") & "]"
  elif T is Option:
    result = if v.isSome: crossDump(v.get) else: "null"
  elif T is ref:
    if v == nil:
      result = "null"
    else:
      result = crossDump(v[])
  elif T is object:
    var res: seq[(string, string)]
    crossMembers(v, res)
    var parts: seq[string]
    for (k, x) in res:
      parts.add(crossJson(crossName(k)) & ":" & x)
    result = "{" & parts.join(",") & "}"
  else:
    result = crossJson("unknown")

proc crossHex(s: string): seq[byte] =
  var i = 0
  while i + 1 < s.len:
    result.add(byte(parseHexInt(s[i .. i + 1])))
    i += 2

proc crossRun*[T](data: seq[byte], reuse: var T, useReuse: bool): seq[(string, string)] =
  var v: T
  var n: int
  try:
    if useReuse:
      # one object for all the inputs of the format: decode into it
      n = reuse.decodeInto(data)
      v = reuse
    else:
      (v, n) = T.decode(data)
  except BgnError as e:
    return @[("s", crossJson("decode")), ("e", crossJson("BgnError: " & e.msg)), ("c", "false")]
  except CatchableError as e:
    return @[("s", crossJson("decode")), ("e", crossJson($e.name & ": " & e.msg)), ("c", "true")]
  result = @[("n", $n), ("v", crossDump(v))]
  try:
    let encoded = v.encode()
    var h = ""
    for b in encoded:
      h.add(toHex(int(b), 2).toLowerAscii)
    result.add(("s", crossJson("ok")))
    result.add(("o", crossJson(h)))
  except BgnError as e:
    result.add(("s", crossJson("encode")))
    result.add(("e", crossJson("BgnError: " & e.msg)))
    result.add(("c", "false"))
  except CatchableError as e:
    result.add(("s", crossJson("encode")))
    result.add(("e", crossJson($e.name & ": " & e.msg)))
    result.add(("c", "true"))

include formats

let args = commandLineParams()
let start = parseInt(args[1])
let reuse = existsEnv("EBM_CROSS_REUSE")
var i = 0
for line in readFile(args[0]).split('\n'):
  if i >= start and line.len > 0:
    let parts = line.split('\t', 1)
    let name = parts[0]
    var res = crossFind(name, crossHex(if parts.len > 1: parts[1] else: ""), reuse)
    res.add(("i", $i))
    var items: seq[string]
    for (k, x) in res:
      items.add(crossJson(k) & ":" & x)
    echo "{" & items.join(",") & "}"
    flushFile(stdout)
  inc i
