/*license*/

#include "../../ebm2rust/visitor/pre_visitor.hpp"
// Rattle has the rules of the 2024 edition for a .rs file, where rustc reserves `gen`. Rattle
// reads `r#gen` as `gen` there.
ebm2rust::modify_keyword_identifier(ebm, std::unordered_set<std::string_view>{"gen"}, [](auto&& kw) {
    return "r#" + std::string(kw);
});
