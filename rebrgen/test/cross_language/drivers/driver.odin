// Driver of the cross language test for ebm2odin. See ../README.md for the protocol.
// run.py compiles it with the generated package (./generated) and formats.odin, which it writes from
// the generated file: the table of the formats and the getters of each struct (cross_getters).
// The fields are read by reflection: a union gives the fields of the struct that it holds, as members
// of the struct that has the union.
package main

import "base:runtime"
import "core:fmt"
import "core:mem"
import "core:os"
import "core:reflect"
import "core:strconv"
import "core:strings"
import target "./generated"

Member :: struct {
	name:  string,
	value: string, // JSON
}

cross_json :: proc(s: string) -> string {
	b := strings.builder_make(context.temp_allocator)
	strings.write_byte(&b, '"')
	for c in transmute([]u8)s {
		switch {
		case c == '"' || c == '\\':
			strings.write_byte(&b, '\\')
			strings.write_byte(&b, c)
		case c < 0x20 || c >= 0x7f:
			fmt.sbprintf(&b, "\\u%04x", c)
		case:
			strings.write_byte(&b, c)
		}
	}
	strings.write_byte(&b, '"')
	return strings.to_string(b)
}

cross_hex :: proc(data: []u8) -> string {
	digits := "0123456789abcdef"
	out := make([]u8, len(data) * 2, context.temp_allocator)
	for c, i in data {
		out[i * 2] = digits[c >> 4]
		out[i * 2 + 1] = digits[c & 15]
	}
	return string(out)
}

// a field without a name in the .bgn: bgn_field<id>, as field<id>
cross_name :: proc(name: string) -> string {
	return name[4:] if strings.has_prefix(name, "bgn_field") else name
}

cross_add :: proc(res: ^[dynamic]Member, name: string, v: any) {
	append(res, Member{name, cross_dump(v)})
}

cross_members :: proc(v: any, res: ^[dynamic]Member) {
	info := runtime.type_info_base(type_info_of(v.id)).variant.(runtime.Type_Info_Struct)
	for i in 0 ..< int(info.field_count) {
		if info.types[i].id == typeid_of(target.Bgn_Reader) {
			continue
		}
		name := cross_name(info.names[i])
		x := any{rawptr(uintptr(v.data) + info.offsets[i]), info.types[i].id}
		#partial switch t in runtime.type_info_base(info.types[i]).variant {
		case runtime.Type_Info_Union:
			// the storage of a union belongs to v: the member that it holds
			arm := reflect.union_variant_typeid(x)
			if arm == nil {
				continue
			}
			union_name := info.types[i].variant.(runtime.Type_Info_Named).name
			arm_name := type_info_of(arm).variant.(runtime.Type_Info_Named).name
			_, is_value := strconv.parse_int(strings.trim_prefix(arm_name, union_name), 10)
			if is_value {
				// <union><n> :: struct {v: T}
				value := type_info_of(arm).variant.(runtime.Type_Info_Named).base.variant.(runtime.Type_Info_Struct)
				cross_add(res, name, any{x.data, value.types[0].id})
			} else {
				cross_members(any{x.data, arm}, res)
			}
		case runtime.Type_Info_Pointer:
			if (^rawptr)(x.data)^ != nil {
				cross_add(res, name, x)
			}
		case:
			cross_add(res, name, x)
		}
	}
	cross_getters(v.id, v.data, res)
}

cross_dump :: proc(v: any) -> string {
	b := strings.builder_make(context.temp_allocator)
	list :: proc(b: ^strings.Builder, data: rawptr, count: int, elem: ^runtime.Type_Info) {
		strings.write_byte(b, '[')
		for i in 0 ..< count {
			if i > 0 {
				strings.write_byte(b, ',')
			}
			if elem.id == u8 {
				strings.write_int(b, int(([^]u8)(data)[i]))
			} else {
				strings.write_string(b, cross_dump(any{rawptr(uintptr(data) + uintptr(i * elem.size)), elem.id}))
			}
		}
		strings.write_byte(b, ']')
	}
	#partial switch t in runtime.type_info_base(type_info_of(v.id)).variant {
	case runtime.Type_Info_Boolean:
		strings.write_string(&b, "1" if (^bool)(v.data)^ else "0")
	case runtime.Type_Info_Integer:
		if t.signed {
			x, _ := reflect.as_i64(v)
			strings.write_i64(&b, x)
		} else {
			x, _ := reflect.as_u64(v)
			strings.write_u64(&b, x)
		}
	case runtime.Type_Info_Enum:
		return cross_dump(any{v.data, t.base.id})
	case runtime.Type_Info_Float:
		x, _ := reflect.as_f64(v)
		return `"f:nan"` if x != x else fmt.tprintf(`"f:%016x"`, transmute(u64)x)
	case runtime.Type_Info_Array:
		list(&b, v.data, t.count, t.elem)
	case runtime.Type_Info_Dynamic_Array:
		raw := (^runtime.Raw_Dynamic_Array)(v.data)
		list(&b, raw.data, raw.len, t.elem)
	case runtime.Type_Info_Pointer:
		p := (^rawptr)(v.data)^
		return "null" if p == nil else cross_dump(any{p, t.elem.id})
	case runtime.Type_Info_Struct:
		res := make([dynamic]Member, context.temp_allocator)
		cross_members(v, &res)
		return cross_object(res[:])
	case:
		return `"unknown"`
	}
	return strings.to_string(b)
}

cross_object :: proc(members: []Member) -> string {
	b := strings.builder_make(context.temp_allocator)
	strings.write_byte(&b, '{')
	for m, i in members {
		if i > 0 {
			strings.write_byte(&b, ',')
		}
		strings.write_string(&b, cross_json(m.name))
		strings.write_byte(&b, ':')
		strings.write_string(&b, m.value)
	}
	strings.write_byte(&b, '}')
	return strings.to_string(b)
}

cross_failed :: proc(res: ^[dynamic]Member, where_: string, err: target.Error) {
	append(res, Member{"s", cross_json(where_)})
	append(res, Member{"e", cross_json(fmt.tprintf("Error: %s", target.error_text(err, context.temp_allocator)))})
	// every failure of the allocator is one of the code: the lengths are checked first
	_, is_failure := err.(target.Failure)
	append(res, Member{"c", "false" if is_failure else "true"})
}

cross_run :: proc(
	$T: typeid,
	data: []u8,
	res: ^[dynamic]Member,
	decode: proc(_: []u8, _ := context.allocator) -> (T, int, target.Error),
	encode: proc(_: ^T, _ := context.allocator) -> ([]u8, target.Error),
	destroy: proc(_: ^T, _ := context.allocator),
) {
	v, n, err := decode(data)
	// an error leaves nothing to free
	defer destroy(&v)
	if err != nil {
		cross_failed(res, "decode", err)
		return
	}
	append(res, Member{"n", fmt.tprint(n)})
	append(res, Member{"v", cross_dump(v)})
	out, encode_err := encode(&v)
	defer delete(out)
	if encode_err != nil {
		cross_failed(res, "encode", encode_err)
		return
	}
	append(res, Member{"s", `"ok"`})
	append(res, Member{"o", cross_json(cross_hex(out))})
}

main :: proc() {
	tracking: mem.Tracking_Allocator
	mem.tracking_allocator_init(&tracking, context.allocator)
	text, read_err := os.read_entire_file(os.args[1], context.allocator)
	start, _ := strconv.parse_int(os.args[2], 10)
	if read_err != nil {
		os.exit(2)
	}
	i := 0
	rest := string(text)
	for line in strings.split_lines_iterator(&rest) {
		defer i += 1
		if i < start || len(line) == 0 {
			continue
		}
		tab := strings.index_byte(line, '\t')
		hex := line[tab + 1:]
		// decode returns a new value, so EBM_CROSS_REUSE has nothing to decode into
		data := make([]u8, len(hex) / 2, context.temp_allocator)
		for &c, k in data {
			x, _ := strconv.parse_int(hex[k * 2:k * 2 + 2], 16)
			c = u8(x)
		}
		res := make([dynamic]Member, context.temp_allocator)
		{
			context.allocator = mem.tracking_allocator(&tracking)
			cross_find(line[:tab], data, &res)
		}
		append(&res, Member{"i", fmt.tprint(i)})
		os.write_string(os.stdout, strings.concatenate({cross_object(res[:]), "\n"}, context.temp_allocator))
		free_all(context.temp_allocator)
	}
	if len(tracking.allocation_map) != 0 {
		fmt.eprintln(len(tracking.allocation_map), "allocations are not freed")
		os.exit(3)
	}
}
