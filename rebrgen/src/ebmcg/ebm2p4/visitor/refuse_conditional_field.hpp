/*license*/
#pragma once
#include "../codegen.hpp"

namespace CODEGEN_NAMESPACE {
    // A field under if or match is a member of a struct union: a P4 header has no field that is
    // there only for some values of another one. The error names the first field of the first arm,
    // its format and its line, so that the user sees what to change.
    inline expected<Result> refuse_conditional_field(auto&& ctx, ebm::TypeRef union_type, ebm::WeakStatementRef parent_struct) {
        std::string where;
        std::string field_name = "?";
        auto& mapping = get_visitor(ctx).module_;
        MAYBE(members, get_struct_union_members(ctx, union_type));
        for (auto& member : members) {
            MAYBE(member_struct, ctx.get(member));
            auto decl = member_struct.body.struct_decl();
            if (!decl || decl->fields.container.empty()) {
                continue;
            }
            auto first = decl->fields.container[0];
            field_name = ctx.identifier(first);
            if (auto loc = mapping.get_debug_loc(to_any_ref(first))) {
                where = std::format(" (line {}, column {})", loc->line.value(), loc->column.value());
            }
            break;
        }
        return unexpect_error("a field under if or match is not supported: field {} of format {}{}; a P4 header has no field that is there only sometimes",
                              field_name, ctx.identifier(from_weak(parent_struct)), where);
    }
}  // namespace CODEGEN_NAMESPACE
