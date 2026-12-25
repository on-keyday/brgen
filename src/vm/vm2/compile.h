/*license*/
#pragma once
#include <binary/writer.h>
#include <core/ast/ast.h>
#include <core/common/error.h>

namespace brgen::vm2 {

    result<void> compile(const std::shared_ptr<ast::Program>& node, futils::binary::writer& dst);
}