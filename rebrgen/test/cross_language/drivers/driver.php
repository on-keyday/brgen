<?php
// Driver of the cross language test for ebm2php. See ../README.md for the protocol.
declare(strict_types=1);

// A warning (an undefined index, a float that loses precision) is an error here
set_error_handler(function (int $no, string $msg, string $file, int $line) {
    throw new \ErrorException($msg, 0, $no, $file, $line);
});

[, $generated, $cases, $start] = $argv;
$start = (int)$start;
$before = get_declared_classes();
require $generated;
// a format named like a word of PHP (Int, String, List, ...) has another name in the generated code
$info = dirname($generated) . '/test_info.json';
$names = is_file($info) ? (json_decode(file_get_contents($info), true)['type_names'] ?? []) : [];
$classes = [];
foreach (array_diff(get_declared_classes(), $before) as $c) {
    $parts = explode('\\', $c);
    $classes[end($parts)] = $c;
}

// A BgnError (a \RuntimeException of the runtime of the file, ADR 0074) or a \RuntimeException is a
// check that the generated code makes (an error report, an assertion, the end of the input). The
// other errors are not: an index out of range (\OutOfRangeException), a value that the writer cannot
// write in its bytes (\RangeException), a TypeError, a division by zero are what a panic or an
// IndexError is in the other languages.
function crash(\Throwable $e): bool
{
    $class = get_class($e);
    $parts = explode('\\', $class);
    return $class !== \RuntimeException::class && !($e instanceof \RuntimeException && end($parts) === 'BgnError');
}

// Hidden names of the generated code (ADR 0044): _tmpN, _StructN, _encode, _decode
const SKIPPED = ['decode' => true, 'encode' => true, '__construct' => true];

function members(object $v, array &$out): void
{
    foreach (get_object_vars($v) as $name => $x) {
        // a union field that holds no member
        if ($x === null) {
            continue;
        }
        // the storage of a union or of packed bit fields belongs to v
        if (str_starts_with($name, '_') && is_object($x) && !($x instanceof \UnitEnum)) {
            members($x, $out);
        }
        else {
            $out[$name] = dump($x);
        }
    }
    foreach ((new \ReflectionClass($v))->getMethods(\ReflectionMethod::IS_PUBLIC) as $m) {
        $name = $m->getName();
        if ($m->isStatic() || isset(SKIPPED[$name]) || str_starts_with($name, '_') || str_starts_with($name, 'set_') ||
            $m->getNumberOfRequiredParameters() !== 0) {
            continue;
        }
        try {
            $x = $m->invoke($v);
        }
        catch (\Throwable $e) {
            continue;
        }
        if ($x !== null) {
            $out['?' . $name] = dump($x);
        }
    }
}

// A list is a JSON array; a struct is a JSON object
function dump(mixed $v): mixed
{
    if ($v === null) {
        return null;
    }
    if (is_bool($v)) {
        return $v ? 1 : 0;
    }
    if (is_int($v)) {
        return $v < 0 ? "i64:$v" : $v;
    }
    if (is_float($v)) {
        return is_nan($v) ? 'f:nan' : 'f:' . bin2hex(pack('E', $v));
    }
    if (is_string($v)) {
        return array_values(unpack('C*', $v) ?: []);
    }
    if ($v instanceof \BackedEnum) {
        return dump($v->value);
    }
    if (is_array($v)) {
        return array_map('dump', array_values($v));
    }
    $out = [];
    members($v, $out);
    ksort($out, SORT_STRING);
    return (object)$out;
}

function run(string $class, string $data): array
{
    try {
        $next = 0;
        $object = $class::decode($data, 0, $next);
    }
    catch (\Throwable $e) {
        return ['s' => 'decode', 'e' => get_class($e) . ': ' . $e->getMessage(), 'c' => crash($e)];
    }
    $res = ['n' => $next];
    try {
        $res['v'] = dump($object);
    }
    catch (\Throwable $e) {
        return $res + ['s' => 'dump', 'e' => get_class($e) . ': ' . $e->getMessage(), 'c' => true];
    }
    try {
        $encoded = $object->encode();
    }
    catch (\Throwable $e) {
        return $res + ['s' => 'encode', 'e' => get_class($e) . ': ' . $e->getMessage(), 'c' => crash($e)];
    }
    return $res + ['s' => 'ok', 'o' => bin2hex($encoded)];
}

$i = 0;
foreach (file($cases, FILE_IGNORE_NEW_LINES) as $line) {
    if ($i >= $start) {
        [$fmt, $hex] = array_pad(explode("\t", $line, 2), 2, '');
        // a format inside another one is a class of the file as well
        $parts = array_map(fn($part) => $names[$part] ?? $part, explode('.', $fmt));
        $class = $classes[$fmt] ?? $classes[end($parts)] ?? null;
        if ($class === null) {
            $res = ['s' => 'decode', 'e' => "no format $fmt", 'c' => true];
        }
        else {
            $res = run($class, hex2bin($hex));
        }
        $res['i'] = $i;
        echo json_encode($res, JSON_UNESCAPED_SLASHES | JSON_INVALID_UTF8_SUBSTITUTE), "\n";
        flush();
    }
    $i++;
}
