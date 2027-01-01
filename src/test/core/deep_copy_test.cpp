/*license*/
#include <gtest/gtest.h>
#include <filesystem>
#include <tool/src2json/test.h>
#include <core/ast/node/deep_copy.h>
#include <unordered_map>
#include <env/env.h>
#include <env/env_sys.h>
namespace fs = std::filesystem;

std::shared_ptr<brgen::ast::Program> load(const fs::path& path) {
    brgen::FileSet fs;
    auto ok = fs.add_file(path.generic_u8string());
    if (!ok) {
        ok.throw_error();
    }
    std::shared_ptr<brgen::ast::Program> prog;
    [&] {
        ASSERT_EQ(*ok, 1);
        ASSERT_NO_THROW(prog = brgen::test::src2json(fs));
    }();
    return prog;
}

auto load_paths() {
    std::vector<fs::path> paths;
    std::map<std::string, std::string> p;
    p["BASE_PATH"] = futils::env::sys::env_getter().get_or<std::string>("BASE_PATH", ".");
    std::string base_path;
    futils::env::expand(base_path, "${BASE_PATH}/example/", futils::env::expand_map<std::string>(p));
    auto recursive = [&](auto&& recursive, const fs::path& path) -> void {
        fs::directory_iterator it, end;
        ASSERT_NO_THROW(it = fs::directory_iterator(path));
        for (; it != end; ++it) {
            if (it->is_directory()) {
                recursive(recursive, it->path());
            }
            if (it->is_regular_file()) {
                if (it->path().extension() != ".bgn") {
                    continue;
                }
                if (it->path().filename() == "fn_test.bgn" ||
                    it->path().filename() == "error_tolerant.bgn" ||
                    it->path().filename() == "partial_regex.bgn") {
                    continue;  // Skip test files
                }
                paths.push_back(it->path());
            }
        }
    };
    recursive(recursive, base_path);
    return paths;
}

struct DeepCopyTest : public ::testing::TestWithParam<fs::path> {
};

INSTANTIATE_TEST_SUITE_P(
    DeepCopyTestSuite,
    DeepCopyTest,
    ::testing::ValuesIn(load_paths()));

TEST_P(DeepCopyTest, DeepCopy) {
    auto path = GetParam();
    auto prog = load(path);
    ASSERT_NE(prog, nullptr);
    using NodeMap = std::unordered_map<std::shared_ptr<brgen::ast::Node>, std::shared_ptr<brgen::ast::Node>>;
    using ScopeMap = std::unordered_map<std::shared_ptr<brgen::ast::Scope>, std::shared_ptr<brgen::ast::Scope>>;
    ASSERT_TRUE((brgen::ast::test::test_single_deep_copy<NodeMap, ScopeMap>(prog, [](auto&& a, auto&& b, const char* which, size_t index) {
        if (index == -1) {
            fprintf(stderr, "Error at %s\n", which);
        }
        else {
            fprintf(stderr, "Error at %s[%zu]\n", which, index);
        }
    })));
}

// FieldArgument::sub_byte_expr is not in the JSON AST, but it is in the copy, and it names the field
// of the copy. A generic format is made by this copy.
TEST(DeepCopy, InputSourceOfField) {
    namespace ast = brgen::ast;
    brgen::FileSet files;
    std::string_view source =
        "format A:\n"
        "    n :u8\n"
        "    data :[n]u8\n"
        "    x :u16(input = data)\n";
    ASSERT_TRUE(files.add_special("input_source.bgn", source));
    auto prog = brgen::test::src2json(files);
    auto fields_of = [](const std::shared_ptr<ast::Program>& p) {
        std::vector<std::shared_ptr<ast::Field>> fields;
        for (auto& element : ast::as<ast::Format>(p->elements.at(0))->body->elements) {
            if (ast::as<ast::Field>(element)) {
                fields.push_back(ast::cast_to<ast::Field>(element));
            }
        }
        return fields;
    };
    using NodeMap = std::unordered_map<std::shared_ptr<ast::Node>, std::shared_ptr<ast::Node>>;
    using ScopeMap = std::unordered_map<std::shared_ptr<ast::Scope>, std::shared_ptr<ast::Scope>>;
    auto copy = ast::cast_to<ast::Program>(ast::deep_copy(std::shared_ptr<ast::Node>(prog), NodeMap{}, ScopeMap{}));
    auto before = fields_of(prog), after = fields_of(copy);
    ASSERT_EQ(before.size(), 3);
    ASSERT_EQ(after.size(), 3);
    auto& original = before[2]->arguments->sub_byte_expr;
    auto& copied = after[2]->arguments->sub_byte_expr;
    ASSERT_NE(original, nullptr);
    ASSERT_NE(copied, nullptr);
    ASSERT_NE(original, copied);
    // the same node as the right side of `input = data` in the copy
    ASSERT_EQ(copied, ast::as<ast::Binary>(after[2]->arguments->raw_arguments)->right);
    auto reference = ast::as<ast::Ident>(ast::as<ast::Ident>(copied)->base.lock());
    ASSERT_NE(reference, nullptr);
    ASSERT_EQ(reference->base.lock(), after[1]);
    ASSERT_NE(after[1], before[1]);

    // deep_equal sees the difference too
    auto ignore = [](auto&&...) {};
    ASSERT_TRUE(ast::deep_equal(std::shared_ptr<ast::Node>(prog), std::shared_ptr<ast::Node>(copy), NodeMap{}, ScopeMap{}, ignore));
    after[2]->arguments->sub_byte_expr = nullptr;
    ASSERT_FALSE(ast::deep_equal(std::shared_ptr<ast::Node>(prog), std::shared_ptr<ast::Node>(copy), NodeMap{}, ScopeMap{}, ignore));
}
