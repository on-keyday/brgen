/*license*/
#pragma once
#include "util.h"
#include <escape/escape.h>
#include <concepts>
#include <ranges>
#include <functional>
#include <json/stringer.h>

namespace brgen {

#define sdebugf(name) field_(#name, name)
#define sdebugf_omit(name) field_(#name, name)
// A member that is not a part of the JSON AST, which is a public format: only a visitor that has
// internal(key, value) sees it. deep_copy.h is generated from it (src2json --dump-types-internal), so a
// member that neither this nor sdebugf names is lost in a copy of the node.
#define sdebugf_internal(name) \
    if constexpr (requires { field_.internal(#name, name); }) field_.internal(#name, name)

    using JSONWriter = futils::json::Stringer<>;
}  // namespace brgen
