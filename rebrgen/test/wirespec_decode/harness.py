"""Makes the C program that reads inputs with the C that wirespec 0.4.2 wrote, from its header.

The program takes files. For each it prints `input`, then one of:
  parse <error>     the input is refused
  left <n>          n bytes are not read
  serialize <error> / different <hex>
  same              the bytes written are those of the input
and, when it was read, `v <path> <value>` for every number in the value. An array also has `v <path># <count>`.
"""

import re

RUNTIME = """#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "%s.h"
static char path[65536];
static size_t at;
static size_t down(const char *s) { size_t was = at; at += (size_t)snprintf(path + at, sizeof path - at, "%%s", s); return was; }
static size_t item(uint32_t i) { char s[16]; snprintf(s, sizeof s, "[%%" PRIu32 "]", i); return down(s); }
static void up(size_t was) { at = was; path[at] = 0; }
static void n_u(const char *s, uint64_t v) { printf("v %%s%%s %%" PRIu64 "\\n", path, s, v); }
static void n_i(const char *s, int64_t v) { printf("v %%s%%s %%" PRId64 "\\n", path, s, v); }
"""

MAIN = """
int main(int argc, char **argv) {
    %(t)s *value = malloc(sizeof *value);
    for (int i = 1; i < argc; i++) {
        puts("input");
        FILE *f = fopen(argv[i], "rb");
        fseek(f, 0, SEEK_END);
        size_t size = (size_t)ftell(f), used = 0, written = 0, room = size + 65536;
        rewind(f);
        uint8_t *in = malloc(size ? size : 1), *out = malloc(room);
        if (fread(in, 1, size, f) != size) return 9;
        fclose(f);
        memset(value, 0xa5, sizeof *value); /* a field that the parser leaves alone is seen */
        wirespec_result_t r = %(f)s_parse(in, size, value, &used);
        if (r != WIRESPEC_OK) {
            printf("parse %%s\\n", wirespec_result_str(r));
        } else if (used != size) {
            printf("left %%zu\\n", size - used);
        } else {
            %(d)s(value);
            r = %(f)s_serialize(value, out, room, &written);
            if (r != WIRESPEC_OK) {
                printf("serialize %%s\\n", wirespec_result_str(r));
            } else if (written != size || memcmp(in, out, size) != 0) {
                printf("different ");
                for (size_t k = 0; k < written; k++) printf("%%02x", out[k]);
                puts("");
            } else {
                puts("same");
            }
        }
        fflush(stdout);
        free(in);
        free(out);
    }
    free(value);
    return 0;
}
"""


def structs(header):
    """{C name: [(C type, field, array or not)]} in the order of the header, which has an inner one first"""
    out = {}
    for m in re.finditer(r"^struct (\w+) \{\n(.*?)^\};", header, re.M | re.S):
        out[m[1]] = [(f[1], f[2], bool(f[3])) for f in re.finditer(r"^\s+(\w+) (\w+)(\[\d+\])?;", m[2], re.M)]
    return out


def snake(name):
    """The spelling of the C of wirespec."""
    return "".join(("_" if i and c.isupper() and (name[i - 1].islower() or name[i - 1].isdigit()) else "") + c.lower() for i, c in enumerate(name))


def names_in_bgn(spec, stem):
    """{(C struct, field): path in the .bgn} of the comments of a .wspec, for the fields of another name there"""
    out = {}
    for m in re.finditer(r"^packet (\w+) \{\n(.*?)^\}", spec, re.M | re.S):
        for f in re.finditer(r"^    (?:@\S+ |let )?(\w+):.*  # (\S+) in the \.bgn", m[2], re.M):
            out[f"{stem}_{snake(m[1])}", f[1]] = f[2]
    return out


def number(c_type, aliases, place, expr):
    c_type = aliases.get(c_type, c_type)
    return f'n_{"i" if c_type.startswith("int") else "u"}({place}, {expr});'


def program(stem, header, packet, names_of=None):
    """The C program for <stem>.h, whose outermost packet is packet (its name in the .wspec).

    A field of names_of (see names_in_bgn) is printed as its name and, between two "~", that of the .bgn."""
    all_structs = structs(header)
    aliases = dict(reversed(m) for m in re.findall(r"^typedef (u?int\d+_t) (\w+);", header, re.M))
    text = RUNTIME % stem
    for name, fields in all_structs.items():
        names = {f[1] for f in fields}
        text += f"static void dump_{name}(const {name}_t *x) {{\n    size_t was = at;\n    (void)was;\n    (void)x;\n"
        for c_type, field, is_array in fields:
            if c_type == "bool" and field.startswith("has_") and field[4:] in names:
                continue
            if field.endswith("_count") and any(f[1] == field[:-6] and f[2] for f in fields):
                continue
            shown = f"{field}~{names_of[name, field]}~" if (name, field) in (names_of or {}) else field
            inner = c_type[:-2] if c_type[:-2] in all_structs else None
            if is_array:
                one = f"dump_{inner}(&x->{field}[i]);" if inner else number(c_type, aliases, '""', f"x->{field}[i]")
                code = f'n_u("{shown}#", x->{field}_count); for (uint32_t i = 0; i < x->{field}_count; i++) {{ down("{shown}"); item(i); {one} up(was); }}'
            elif c_type == "wirespec_bytes_t":
                code = f'n_u("{shown}#", x->{field}.len); for (size_t i = 0; i < x->{field}.len; i++) {{ down("{shown}"); item((uint32_t)i); n_u("", x->{field}.ptr[i]); up(was); }}'
            elif inner:
                code = f'down("{shown}."); dump_{inner}(&x->{field}); up(was);'
            else:
                code = number(c_type, aliases, f'"{shown}"', f"x->{field}")
            if "has_" + field in names:
                code = f"if (x->has_{field}) {{ {code} }}"
            text += f"    {code}\n"
        text += "}\n"
    # `down` of an element of structs needs the dot of a member
    text = re.sub(r"item\(i\); dump_", 'item(i); down("."); dump_', text)
    root = f"{stem}_{snake(packet)}"
    return text + MAIN % {"t": root + "_t", "f": root, "d": "dump_" + root}
