/*license*/
#pragma once
#include "../common/error.h"
#include <core/ast/ast.h>
#include <memory>

namespace brgen::middle {

    // Expand every GenericType instance under `program` into a concrete Format
    // clone (placed right after its template, where the same `input.endian` is in
    // effect) and rewrite each GenericType in the tree into a plain IdentType
    // referring to the clone. Runs after typing and before size analysis.
    // The clone is named like Foo_u8 or Foo_4_u8 (for [4]u8). A name that is
    // written in the source is not taken: the clone gets a number, Foo_u8_2.
    //
    // Unexpected states (unresolved target, arity mismatch, missing body) are
    // reported through `warnings` rather than silently skipped.
    void monomorphize(const std::shared_ptr<ast::Program>& program, LocationError* warnings);

}  // namespace brgen::middle
