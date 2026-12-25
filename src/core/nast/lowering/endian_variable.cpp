/*license*/
#include "endian_variable.hpp"
#include "../node/build.h"
#include "../node/util.h"
#include "../parse/unparse.h"

#include <format>

namespace brgen::nast::lowering {

    LoweredEndianVariable* lower_endian_variable(Context& c, Node<SpecifyOrder> order) {
        if (!order) {
            return nullptr;
        }
        if (auto* got = c.tables.table<LoweredEndianVariable>().get(order)) {
            return got;  // 2 度目は同じ名前を返す
        }
        auto d = order.ref(c.a);
        if (d->name != "input.endian" || !d->order) {
            return nullptr;
        }
        Builder b{c.a, order.ref(c.a).loc()};
        auto name = c.a.make<Ident>(b.loc);
        name->identifier = derived_name("endian", order);

        LoweredEndianVariable lowered;
        lowered.name = name;
        lowered.value = d->order;  // 元の式をそのまま指す (複製しない)
        c.tables.table<LoweredEndianVariable>().set(order, std::move(lowered));
        return c.tables.table<LoweredEndianVariable>().get(order);
    }

    Node<Expr> is_little_value(Context& c, Node<Expr> value) {
        auto& a = c.a;
        value = strip_paren(a, value);
        if (!value) {
            return nullref;
        }
        Builder b{a, value.ref(a).loc()};
        if (auto cond = value.as_any<Cond>()) {
            auto d = cond.ref(a);
            return b.cond(d->cond, is_little_value(c, d->then), is_little_value(c, d->els), b.bool_type());
        }
        auto text = unparse_node(a, value);
        if (text == "config.endian.little") {
            return b.bool_lit(true);
        }
        if (text == "config.endian.big") {
            return b.bool_lit(false);
        }
        if (text == "config.endian.native") {
            auto n = a.make<IsLittleEndian>(b.loc);
            n->type = b.bool_type();
            return n;
        }
        auto type = value.ref(a)->type;
        return type && strip_wrappers(a, type).as_any<BoolType>() ? value : Node<Expr>{};
    }

}  // namespace brgen::nast::lowering
