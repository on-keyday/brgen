/*license*/
#pragma once
#include <vector>
#include <string>
#include <unordered_map>
#include "core/ast/line_map.h"
#include "accessor_info.hpp"

namespace ebmcodegen {
    struct Output {
        std::vector<std::string> struct_names;
        // the name of each format in the .bgn -> its name in the generated code, which may differ
        // (a name of the language, such as Int or String, gets a mark); for unictest
        std::vector<std::pair<std::string, std::string>> type_names;
        std::vector<brgen::ast::LineMap> line_maps;
        // the getters and setters of the structs, for unictest (see accessor_info.hpp); empty if the language does not tell them
        std::vector<AccessorStruct> accessors;
        // FunctionDecl id -> the name the language wrote a getter or setter with
        std::unordered_map<std::uint64_t, AccessorName> accessor_functions;
        int exit_code = 0;
    };
}  // namespace ebmcodegen
