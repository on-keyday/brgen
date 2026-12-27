/*license*/
#pragma once
#include "../codegen.hpp"
#include <string_view>

namespace ebm2rmw {
    // Store the value on the top of the stack into the target.
    ebmgen::expected<Result> store_to_target(auto& ctx, ebm::ExpressionRef target, std::string_view value) {
        auto current_lvalue = ctx.config().is_lvalue;
        ctx.config().is_lvalue = true;
        MAYBE(ref, ctx.visit(target));
        ctx.config().is_lvalue = current_lvalue;
        // if previous is LOAD_LOCAL_REF, we can optimize to STORE_LOCAL directly
        auto& back = ctx.config().env.access_instructions().back();
        // A reference variable (`element := self.a[i]`) holds the place it refers to: load
        // that and store the value there, instead of replacing what the variable refers to.
        if (back.instr.op == ebm::OpCode::LOAD_LOCAL_REF && ctx.template get_field<"var_decl.is_reference">(back.instr.reg()->index) == true) {
            back.instr.op = ebm::OpCode::LOAD_LOCAL;
        }
        else if (back.instr.op == ebm::OpCode::LOAD_LOCAL_REF) {
            ebm::Instruction instr;
            instr.op = ebm::OpCode::STORE_LOCAL;
            auto scratch = back.scratch;
            instr.reg(*back.instr.reg());
            ctx.config().env.access_instructions().pop_back();  // remove the LOAD_LOCAL_REF instruction
            ctx.config().env.add_instruction(instr, std::format("{} = {}", ref.str_repr, value), scratch);
            return {};
        }
        ctx.config().env.add_instruction({
                                             .op = ebm::OpCode::STORE_REF,
                                         },
                                         std::format("{} = {}", ref.str_repr, value));
        return {};
    }
}  // namespace ebm2rmw
