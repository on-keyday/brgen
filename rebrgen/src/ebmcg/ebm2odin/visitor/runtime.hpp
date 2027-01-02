/*license*/
#pragma once
#include <string_view>

namespace CODEGEN_NAMESPACE {

    // The runtime of the generated code (ADR 0084): the error, the reader, the writer and the
    // helpers. It does not rely on a check that a flag of Odin removes (-no-bounds-check) or
    // changes (-integer-division-by-zero).
    inline constexpr std::string_view o_runtime = R"ODIN(// the kinds of a failure
Error_Kind :: enum {
	Short_Input, // the input ends: more of it can help
	Invalid, // the input is wrong
	Value, // a value cannot be encoded
	Short_Output, // the output has no room
	Unsupported, // the format is not supported
}

Failure :: struct {
	kind:   Error_Kind,
	path:   string, // the names in the .bgn of where it failed (`Message.body`), or empty
	what:   string, // what failed
	offset: int, // where the input ends, -1 when not known
	needed: int, // how many bytes more are needed, 0 when not known
}

// nil is success. An error of the allocator is given as it is
Error :: union {
	Failure,
	bgn_runtime.Allocator_Error,
}

// `<path>: <what>`, in memory of the allocator
error_text :: proc(err: Error, allocator := context.allocator) -> string {
	switch e in err {
	case Failure:
		if len(e.path) == 0 {
			return bgn_strings.clone(e.what, allocator)
		}
		return bgn_strings.concatenate({e.path, ": ", e.what}, allocator)
	case bgn_runtime.Allocator_Error:
		return bgn_strings.clone("the allocator failed", allocator)
	}
	return ""
}

@(private)
bgn_fail :: proc(kind: Error_Kind, path: string, what: string, offset: i64 = -1, needed: i64 = 0) -> Error {
	return Failure{kind, path, what, int(offset), int(needed)}
}

// the reader of the input
@(private)
Bgn_Reader :: struct {
	data:    []u8,
	pos:     i64,
	base:    i64, // where data starts in the input
	// the end is the end of a range of a known length: an input that ends in it is wrong
	bounded: bool,
}

@(private)
bgn_remaining :: proc(r: ^Bgn_Reader) -> i64 {
	return i64(len(r.data)) - r.pos
}

@(private)
bgn_need :: proc(r: ^Bgn_Reader, n: i64, path: string) -> Error {
	left := bgn_remaining(r)
	if n < 0 {
		return bgn_fail(.Invalid, path, "a length is negative or too large", r.base + r.pos)
	}
	if n > left {
		if r.bounded {
			// more input does not help: the range has its length
			return bgn_fail(.Invalid, path, "the range ends early", r.base + r.pos)
		}
		return bgn_fail(.Short_Input, path, "the input ends", r.base + r.pos, n - left)
	}
	return nil
}

// the reader of the next n bytes; r goes after them
@(private)
bgn_take :: proc(r: ^Bgn_Reader, n: i64, path: string) -> (s: Bgn_Reader, err: Error) {
	bgn_need(r, n, path) or_return
	s = Bgn_Reader{r.data[int(r.pos):int(r.pos + n)], 0, r.base + r.pos, true}
	r.pos += n
	return s, nil
}

// the rest of the input as a reader of its own, which ends where r ends
@(private)
bgn_rest :: proc(r: ^Bgn_Reader) -> Bgn_Reader {
	return Bgn_Reader{r.data[int(r.pos):], 0, r.base + r.pos, r.bounded}
}

// the reader of a range at an offset of the input. n < 0: up to the end
@(private)
bgn_at_offset :: proc(r: ^Bgn_Reader, offset: i64, n: i64, to_end: bool, path: string) -> (s: Bgn_Reader, err: Error) {
	rest := bgn_remaining(r)
	if offset < 0 || offset > rest {
		return {}, bgn_fail(r.bounded ? .Invalid : .Short_Input, path, "the subrange is out of the input", offset, offset < 0 ? 0 : offset - rest)
	}
	length := to_end ? rest - offset : n
	if length < 0 || length > rest - offset {
		return {}, bgn_fail(r.bounded ? .Invalid : .Short_Input, path, "the subrange is out of the input", offset, length < 0 ? 0 : length - (rest - offset))
	}
	start := r.pos + offset
	return Bgn_Reader{r.data[int(start):int(start + length)], 0, r.base + start, to_end ? r.bounded : true}, nil
}

// the next n bytes, as a copy
@(private)
bgn_read :: proc(r: ^Bgn_Reader, n: i64, path: string) -> (b: [dynamic]u8, err: Error) {
	b = bgn_peek(r, n, path) or_return
	r.pos += n
	return b, nil
}

@(private)
bgn_peek :: proc(r: ^Bgn_Reader, n: i64, path: string) -> (b: [dynamic]u8, err: Error) {
	bgn_need(r, n, path) or_return
	if n == 0 {
		return nil, nil
	}
	b = make([dynamic]u8, int(n)) or_return
	copy(b[:], r.data[int(r.pos):int(r.pos + n)])
	return b, nil
}

// the next n bytes into a fixed length array: an alignment reads fewer than all of it (the rest is zero)
@(private)
bgn_read_into :: proc(r: ^Bgn_Reader, a: []$T, n: i64, path: string) -> Error {
	bgn_peek_into(r, a, n, path) or_return
	r.pos += n
	return nil
}

@(private)
bgn_peek_into :: proc(r: ^Bgn_Reader, a: []$T, n: i64, path: string) -> Error {
	bgn_need(r, n, path) or_return
	if n > i64(len(a)) {
		return bgn_fail(.Invalid, path, "the array is shorter than what is read", r.base + r.pos)
	}
	for i in 0 ..< len(a) {
		a[i] = i < int(n) ? T(r.data[int(r.pos) + i]) : T(0)
	}
	return nil
}

// an unsigned integer of n bytes (1 to 8): one of 8 bytes is its bits
@(private)
bgn_read_uint :: proc(r: ^Bgn_Reader, n: i64, little: bool, path: string) -> (v: i64, err: Error) {
	bgn_need(r, n, path) or_return
	x: u64
	for i in 0 ..< n {
		x = (x << 8) | u64(r.data[int(r.pos + (little ? n - 1 - i : i))])
	}
	r.pos += n
	return i64(x), nil
}

@(private)
bgn_read_int :: proc(r: ^Bgn_Reader, n: i64, little: bool, path: string) -> (v: i64, err: Error) {
	x := bgn_read_uint(r, n, little, path) or_return
	unused := u64(64 - n * 8)
	return (x << unused) >> unused, nil
}

// the writer of the output
@(private)
Bgn_Writer :: struct {
	data:  [dynamic]u8,
	// data is the buffer of the caller, which does not grow
	fixed: bool,
}

@(private)
bgn_size :: proc(w: ^Bgn_Writer) -> i64 {
	return i64(len(w.data))
}

// n bytes more at the end
@(private)
bgn_grow :: proc(w: ^Bgn_Writer, n: int) -> (b: []u8, err: Error) {
	start := len(w.data)
	if w.fixed && n > cap(w.data) - start {
		return nil, bgn_fail(.Short_Output, "", "the output has no room", i64(start), i64(n - (cap(w.data) - start)))
	}
	if n > 0 {
		if start + n > cap(w.data) {
			reserve(&w.data, max(start + n, 2 * cap(w.data), 16)) or_return
		}
		resize(&w.data, start + n) or_return
	}
	return w.data[start:], nil
}

@(private)
bgn_write :: proc(w: ^Bgn_Writer, b: []u8) -> Error {
	to := bgn_grow(w, len(b)) or_return
	copy(to, b)
	return nil
}

// the first n bytes of an array
@(private)
bgn_write_head :: proc(w: ^Bgn_Writer, b: []u8, n: i64) -> Error {
	if n < 0 || n > i64(len(b)) {
		return bgn_fail(.Value, "", "the array has fewer bytes than are written")
	}
	return bgn_write(w, b[:int(n)])
}

// the low n bytes of v: encode has checked that the value of the field fits in them
@(private)
bgn_write_uint :: proc(w: ^Bgn_Writer, v: i64, n: int, little: bool) -> Error {
	to := bgn_grow(w, n) or_return
	x := u64(v)
	for i in 0 ..< n {
		to[little ? i : n - 1 - i] = u8(x & 0xff)
		x >>= 8
	}
	return nil
}

// what was written, for the caller, who frees it
@(private)
bgn_finish :: proc(w: ^Bgn_Writer) -> (out: []u8, err: Error) {
	if len(w.data) == 0 {
		delete(w.data)
		w.data = nil
		return nil, nil
	}
	shrink(&w.data) or_return
	return w.data[:], nil
}

// the values that an expression makes and that nothing keeps, until the function returns
@(private)
Bgn_Temp :: struct {
	next: ^Bgn_Temp,
	drop: proc(t: ^Bgn_Temp),
}

@(private)
Bgn_Temp_Of :: struct($T: typeid) {
	using head: Bgn_Temp,
	v:          T,
}

@(private)
bgn_temp :: proc(temps: ^^Bgn_Temp, v: $T) -> (p: ^T, err: Error) {
	t, failed := new(Bgn_Temp_Of(T))
	if failed != nil {
		v := v
		bgn_drop(&v)
		return nil, failed
	}
	t.v = v
	t.drop = proc(t: ^Bgn_Temp) {
		bgn_drop(&(^Bgn_Temp_Of(T))(t).v)
	}
	t.next = temps^
	temps^ = t
	return &t.v, nil
}

@(private)
bgn_drop_temps :: proc(temps: ^^Bgn_Temp) {
	for temps^ != nil {
		t := temps^
		temps^ = t.next
		t.drop(t)
		free(t)
	}
}

// T holds memory, or can: destroy and clone have something to do
@(private)
bgn_drop :: proc(v: ^$T) {
	when intrinsics.type_is_struct(T) || intrinsics.type_is_union(T) || intrinsics.type_is_dynamic_array(T) || intrinsics.type_is_array(T) || intrinsics.type_is_pointer(T) {
		destroy(v)
	}
}

@(private)
bgn_copy :: proc(v: $T) -> (r: T, err: Error) {
	when intrinsics.type_is_struct(T) || intrinsics.type_is_union(T) || intrinsics.type_is_dynamic_array(T) || intrinsics.type_is_array(T) || intrinsics.type_is_pointer(T) {
		return clone(v)
	} else {
		return v, nil
	}
}

@(private)
bgn_destroy_dynamic :: proc(v: ^[dynamic]$E) {
	for &e in v {
		bgn_drop(&e)
	}
	delete(v^)
	v^ = nil
}

@(private)
bgn_destroy_fixed :: proc(v: ^[$N]$E) {
	for &e in v {
		bgn_drop(&e)
	}
}

@(private)
bgn_destroy_pointer :: proc(v: ^^$E) {
	if v^ != nil {
		bgn_drop(v^)
		free(v^)
		v^ = nil
	}
}

@(private)
bgn_clone_dynamic :: proc(v: [dynamic]$E) -> (r: [dynamic]E, err: Error) {
	if len(v) == 0 {
		return nil, nil
	}
	// the results are copied before the defer runs: r stays empty when it fails
	c := make([dynamic]E, 0, len(v)) or_return
	defer if err != nil {
		bgn_destroy_dynamic(&c)
	}
	for e in v {
		append(&c, bgn_copy(e) or_return) or_return
	}
	return c, nil
}

@(private)
bgn_clone_fixed :: proc(v: [$N]$E) -> (r: [N]E, err: Error) {
	c: [N]E
	defer if err != nil {
		bgn_destroy_fixed(&c)
	}
	for i in 0 ..< N {
		c[i] = bgn_copy(v[i]) or_return
	}
	return c, nil
}

@(private)
bgn_clone_pointer :: proc(v: ^$E) -> (r: ^E, err: Error) {
	if v == nil {
		return nil, nil
	}
	c := new(E) or_return
	defer if err != nil {
		free(c)
	}
	c^ = bgn_copy(v^) or_return
	return c, nil
}

// the value of a variable that is not used after this
@(private)
bgn_move :: proc(p: ^$T) -> T {
	v := p^
	p^ = {}
	return v
}

// p gets v, and what it had is freed
@(private)
bgn_set :: proc(p: ^$T, v: T) {
	old := p^
	p^ = v
	bgn_drop(&old)
}

// v is one element more of a; it is freed if there is no memory for it
@(private)
bgn_push :: proc(a: ^[dynamic]$T, v: T) -> Error {
	if _, err := append(a, v); err != nil {
		v := v
		bgn_drop(&v)
		return err
	}
	return nil
}

// the value of a pointer, which must be there
@(private)
bgn_deref :: proc(p: ^$T) -> (r: ^T, err: Error) {
	if p == nil {
		return nil, bgn_fail(.Invalid, "", "a value is not set")
	}
	return p, nil
}

// the value of a pointer, which is made if it is not there
@(private)
bgn_ensure :: proc(p: ^^$T) -> (r: ^T, err: Error) {
	if p^ == nil {
		p^ = new(T) or_return
	}
	return p^, nil
}

@(private)
bgn_get :: proc(x: Maybe($T)) -> (r: T, err: Error) {
	v, ok := x.?
	if !ok {
		return {}, bgn_fail(.Invalid, "", "a value is not set")
	}
	return v, nil
}

@(private)
bgn_map :: proc($To: typeid, x: Maybe($From)) -> Maybe(To) {
	if v, ok := x.?; ok {
		return To(v)
	}
	return nil
}

// the arm of a union, which must hold it
@(private)
bgn_arm :: proc(u: ^$U, $A: typeid) -> (r: ^A, err: Error) {
	p, ok := &u.(A)
	if !ok {
		return nil, bgn_fail(.Invalid, "", "the union does not hold the member that is used")
	}
	return p, nil
}

// bytes of the program as an array that frees nothing
@(private)
bgn_literal :: proc(s: string) -> [dynamic]u8 {
	raw := bgn_runtime.Raw_Dynamic_Array{raw_data(s), len(s), len(s), bgn_runtime.nil_allocator()}
	return transmute([dynamic]u8)raw
}

@(private)
bgn_little :: proc() -> bool {
	return ODIN_ENDIAN == .Little
}

@(private)
bgn_index :: proc(length: int, i: i64) -> (r: int, err: Error) {
	if i < 0 || i >= i64(length) {
		return 0, bgn_fail(.Invalid, "", "an index is out of range")
	}
	return int(i), nil
}

// an element of an array
@(private)
bgn_at :: proc(a: $A, i: i64) -> (r: intrinsics.type_elem_type(A), err: Error) {
	if i < 0 || i >= i64(len(a)) {
		return {}, bgn_fail(.Invalid, "", "an index is out of range")
	}
	return a[int(i)], nil
}

@(private)
bgn_equal :: proc(a: $A, b: $B) -> bool {
	if len(a) != len(b) {
		return false
	}
	for i in 0 ..< len(a) {
		if a[i] != b[i] {
			return false
		}
	}
	return true
}

// a fixed length array of the elements of a, which has to have N of them
@(private)
bgn_to_fixed :: proc($N: int, a: $A) -> (r: [N]intrinsics.type_elem_type(A), err: Error) {
	if len(a) != N {
		return {}, bgn_fail(.Invalid, "", "the array does not have the number of elements of its type")
	}
	for i in 0 ..< N {
		r[i] = a[i]
	}
	return r, nil
}

// the elements of a as the type T
@(private)
bgn_map_array :: proc($T: typeid, a: $A) -> (r: [dynamic]T, err: Error) {
	if len(a) == 0 {
		return nil, nil
	}
	r = make([dynamic]T, len(a)) or_return
	for i in 0 ..< len(a) {
		r[i] = T(a[i])
	}
	return r, nil
}

// the low bits of v: for a value that the compiler may know and would refuse
@(private)
bgn_low :: proc($T: typeid, v: i64) -> T {
	return T(v)
}

// / and % round to zero, as in C. min(i64) / -1 is min(i64)
@(private)
bgn_div :: proc(a, b: i64) -> (r: i64, err: Error) {
	if b == 0 {
		return 0, bgn_fail(.Invalid, "", "division by zero")
	}
	return b == -1 ? 0 - a : a / b, nil
}

@(private)
bgn_mod :: proc(a, b: i64) -> (r: i64, err: Error) {
	if b == 0 {
		return 0, bgn_fail(.Invalid, "", "division by zero")
	}
	return b == -1 ? 0 : a % b, nil
}

// the order, the division and >> of two u64
@(private)
bgn_ult :: proc(a, b: i64) -> bool {
	return u64(a) < u64(b)
}

@(private)
bgn_udiv :: proc(a, b: i64) -> (r: i64, err: Error) {
	if b == 0 {
		return 0, bgn_fail(.Invalid, "", "division by zero")
	}
	return i64(u64(a) / u64(b)), nil
}

@(private)
bgn_umod :: proc(a, b: i64) -> (r: i64, err: Error) {
	if b == 0 {
		return 0, bgn_fail(.Invalid, "", "division by zero")
	}
	return i64(u64(a) % u64(b)), nil
}

// shifts of 64 or more bits give 0 (or the sign); a negative amount is as a large one
@(private)
bgn_shl :: proc(a, n: i64) -> i64 {
	return a << u64(n)
}

@(private)
bgn_shr :: proc(a, n: i64) -> i64 {
	return i64(u64(a) >> u64(n))
}

@(private)
bgn_sar :: proc(a, n: i64) -> i64 {
	return a >> u64(n)
}

// the integer of a float, toward zero
@(private)
bgn_f2i :: proc(x: f64) -> (r: i64, err: Error) {
	if !(x >= -9223372036854775808.0 && x < 9223372036854775808.0) {
		return 0, bgn_fail(.Value, "", "the float does not fit in 64 bits")
	}
	return i64(x), nil
}

@(private)
bgn_f2u :: proc(x: f64) -> (r: i64, err: Error) {
	if x >= 9223372036854775808.0 {
		r = bgn_f2i(x - 9223372036854775808.0) or_return
		return r ~ min(i64), nil
	}
	return bgn_f2i(x)
}

@(private)
bgn_fmod :: proc(a, b: f64) -> f64 {
	return bgn_math.mod(a, b)
}

// the float of its bits, and the bits of a float
@(private)
bgn_f16 :: proc(bits: i64) -> f64 {
	sign := (bits & 0x8000) << 48
	exponent := (bits >> 10) & 0x1f
	fraction := bits & 0x3ff
	if exponent == 0 {
		value := f64(fraction) / 16777216.0
		return sign == 0 ? value : -value
	}
	return bgn_f64(sign | ((exponent == 0x1f ? 0x7ff : exponent + 1008) << 52) | (fraction << 42))
}

@(private)
bgn_f32 :: proc(bits: i64) -> f32 {
	return transmute(f32)u32(bits & 0xffffffff)
}

@(private)
bgn_f64 :: proc(bits: i64) -> f64 {
	return transmute(f64)bits
}

@(private)
bgn_f32bits :: proc(v: f32) -> i64 {
	return i64(transmute(u32)v)
}

@(private)
bgn_f64bits :: proc(v: f64) -> i64 {
	return transmute(i64)v
}

// rounds to the nearest, and to even in the middle
@(private)
bgn_f16bits :: proc(v: f64) -> i64 {
	bits := bgn_f64bits(v)
	sign := (bits >> 48) & 0x8000
	rest := bits & max(i64)
	if rest > 0x7ff0000000000000 {
		fraction := (rest >> 42) & 0x3ff
		return sign | 0x7c00 | (fraction == 0 ? 0x200 : fraction)
	}
	if rest >= 0x40effe0000000000 {
		return sign | 0x7c00
	}
	if rest <= 0x3e60000000000000 {
		return sign
	}
	shift: u64 = 42
	if rest >= 0x3f10000000000000 {
		rest -= 0x3f00000000000000
	} else {
		shift = u64(1051 - (rest >> 52))
		rest = (rest & 0xfffffffffffff) | 0x10000000000000
	}
	odd := (rest >> shift) & 1
	return sign | ((rest + (i64(1) << (shift - 1)) - 1 + odd) >> shift)
}

@(private)
bgn_toF16 :: proc(v: f64) -> f64 {
	return bgn_f16(bgn_f16bits(v))
}

// the f32 nearest to v, and to an integer
@(private)
bgn_toF32 :: proc(v: f64) -> f64 {
	return f64(f32(v))
}

@(private)
bgn_i2f32 :: proc(v: i64) -> f64 {
	return f64(f32(v))
}

@(private)
bgn_u2f32 :: proc(v: i64) -> f64 {
	return f64(f32(u64(v)))
}

// the float of a u64
@(private)
bgn_u2f :: proc(v: i64) -> f64 {
	return f64(u64(v))
}
)ODIN";

}  // namespace CODEGEN_NAMESPACE
