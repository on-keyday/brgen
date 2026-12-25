/*license*/
#include <core/common/util.h>
#include <core/lexer/lexer.h>
#include <gtest/gtest.h>

TEST(LexerTest, LexerTest) {
    GTEST_ASSERT_TRUE(brgen::lexer::internal::check_lexer());
}

// \x は 16 進 1 桁か 2 桁。3 桁目からは次の文字。
TEST(EscapeTest, HexDigits) {
    auto same = [](std::string_view literal, std::string_view want) {
        ASSERT_EQ(brgen::unescape(literal), std::optional<std::string>(want)) << literal;
        ASSERT_EQ(brgen::unescape_count(literal), std::optional<size_t>(want.size())) << literal;
    };
    same(R"("\x34abc")", "4abc");
    same(R"("\x00ab")", std::string_view("\0ab", 3));
    same(R"("\xffff")", "\xff" "ff");
    same(R"("\x0")", std::string_view("\0", 1));
    same(R"("\x1g")", "\x01g");
    ASSERT_EQ(brgen::unescape(R"("\x")"), std::nullopt);
    ASSERT_EQ(brgen::unescape(R"("\xg")"), std::nullopt);
}
