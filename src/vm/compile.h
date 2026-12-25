/*license*/
#pragma once
#include <core/ast/ast.h>
#include <core/common/error.h>
#include "vm.h"

namespace brgen::vm {
    result<Code> compile(const std::shared_ptr<ast::Program>& prog);
    void print_code(futils::helper::IPushBacker<> out, const Code& code);
}  // namespace brgen::vm
