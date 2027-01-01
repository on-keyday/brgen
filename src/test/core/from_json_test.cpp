/*license*/
#include "ast_test_component.h"
#include "middle_test.h"
#include <gtest/gtest.h>
#include <core/ast/json.h>
#include <json/parse.h>
#include <tool/src2json/test.h>
using namespace brgen;

namespace {
    std::shared_ptr<ast::Program> parse_source(std::string_view source) {
        FileSet files;
        if (!files.add_special("input_source.bgn", source)) {
            return nullptr;
        }
        return brgen::test::src2json(files);
    }

    std::string to_json(const std::shared_ptr<ast::Program>& prog) {
        ast::JSONConverter c;
        c.encode(prog);
        return std::string(c.obj.out());
    }

    std::vector<std::shared_ptr<ast::FieldArgument>> arguments_of(const std::shared_ptr<ast::Node>& prog) {
        std::vector<std::shared_ptr<ast::FieldArgument>> args;
        for (auto& element : ast::as<ast::Format>(ast::as<ast::Program>(prog)->elements.at(0))->body->elements) {
            if (auto field = ast::as<ast::Field>(element); field && field->arguments) {
                args.push_back(field->arguments);
            }
        }
        return args;
    }
}  // namespace

// FieldArgument::sub_byte_expr is not in the JSON; the loader makes it again from the arguments
TEST(FromJson, InputSourceOfField) {
    auto prog = parse_source(
        "format A:\n"
        "    n :u8\n"
        "    data :[n]u8\n"
        "    a :u16(input = data)\n"
        "    b :u16(input = input.subrange(2))\n"
        "    c :u16(input.align = 32)\n"
        "    d :u16(input.peek = true)\n");
    auto json = futils::json::parse<ast::JSON>(to_json(prog));
    ast::JSONConverter c;
    auto loaded = c.decode(json);
    ASSERT_TRUE(loaded);
    auto before = arguments_of(prog), after = arguments_of(*loaded);
    ASSERT_EQ(before.size(), 4);
    ASSERT_EQ(after.size(), 4);
    for (size_t i = 0; i < 4; i++) {
        ASSERT_EQ(bool(before[i]->sub_byte_expr), i == 0);
        ASSERT_EQ(bool(after[i]->sub_byte_expr), i == 0);
    }
    ASSERT_EQ(after[0]->sub_byte_expr, ast::as<ast::Binary>(after[0]->raw_arguments)->right);
}

// what the loader cannot make again is an error, not a field that is read from another place
TEST(FromJson, InputSourceNotUnderstood) {
    auto refused = [](auto&& change) {
        auto prog = parse_source(
            "format A:\n"
            "    n :u8\n"
            "    data :[n]u8\n"
            "    a :u16(input = data)\n");
        change(*arguments_of(prog)[0]);
        auto json = futils::json::parse<ast::JSON>(to_json(prog));
        ast::JSONConverter c;
        return !c.decode(json);
    };
    ASSERT_FALSE(refused([](ast::FieldArgument&) {}));
    ASSERT_TRUE(refused([](ast::FieldArgument& a) { a.collected_arguments.clear(); }));
    ASSERT_TRUE(refused([](ast::FieldArgument& a) { ast::as<ast::Binary>(a.raw_arguments)->right = nullptr; }));
}

// EnumMember had a member `comment` of its own, which hid the one that is written
TEST(FromJson, CommentOfEnumMember) {
    auto prog = parse_source(
        "enum E:\n"
        "    :u8\n"
        "    # of A\n"
        "    A = 1\n"
        "    # of B\n"
        "    B = 2\n");
    auto json = futils::json::parse<ast::JSON>(to_json(prog));
    ast::JSONConverter c;
    auto loaded = c.decode(json);
    ASSERT_TRUE(loaded);
    auto& members = ast::as<ast::Enum>(ast::as<ast::Program>(*loaded)->elements.at(0))->members;
    ASSERT_EQ(members.size(), 2);
    auto text = [](const std::shared_ptr<ast::EnumMember>& m) {
        auto comment = ast::as<ast::Comment>(m->comment);
        return comment ? comment->comment : std::string("(none)");
    };
    ASSERT_EQ(text(members[0]), "# of A");
    ASSERT_EQ(text(members[1]), "# of B");
}

int main(int argc, char** argv) {
    set_test_handler([](auto a, auto in, auto fs) {
        LocationError warns;
        middle::test::apply_middle(warns, a)
            .transform_error(to_source_error(fs))
            .value();
        ast::JSONConverter m;
        m.encode(a);
        auto base = m.obj.out();
        add_result(std::move(m.obj));
        auto parsed = futils::json::parse<ast::JSON>(base);
        auto d = m.decode(parsed)
                     .transform_error(to_source_error(fs))
                     .value();
        m.encode(d);
        ASSERT_EQ(base, m.obj.out());
    });
    ::testing::InitGoogleTest(&argc, argv);
    auto res = RUN_ALL_TESTS();
    save_result("from_json_test_result.json");
    return res;
}
