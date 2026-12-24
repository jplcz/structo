// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#include <gtest/gtest.h>
#include <reloco/array.hpp>
#include <structo/bootldr/cmdline.hpp>

using namespace structo::bootldr;

namespace {

struct split_result {
  reloco::result<std::size_t> n{std::size_t{0}};
  reloco::array<char, 128> buf{};
  std::size_t len = 0;
  reloco::array<command_word, 8> words{};

  // Word i of the rewritten line.
  [[nodiscard]] reloco::string_view arg(std::size_t i) const {
    return words[i].in(reloco::string_view(buf.as_span().first(len)));
  }
};

void split(split_result &s, reloco::string_view text, std::size_t max_args = 8) {
  s.len = text.size();
  s.buf.as_span().first(s.len).copy_from(reloco::span<const char>(text));
  s.n = split_command_line(s.buf.as_span().first(s.len), s.words.as_span().first(max_args));
}

std::uint64_t num(reloco::string_view text) {
  auto r = parse_number(text);
  EXPECT_TRUE(r.has_value());
  return r ? *r : 0;
}

} // namespace

TEST(Cmdline, SplitsOnBlanks) {
  split_result s;
  split(s, "  load \t kernel   0x80000 ");
  ASSERT_TRUE(s.n.has_value());
  ASSERT_EQ(*s.n, 3u);
  EXPECT_EQ(s.arg(0), reloco::string_view("load"));
  EXPECT_EQ(s.arg(1), reloco::string_view("kernel"));
  EXPECT_EQ(s.arg(2), reloco::string_view("0x80000"));
}

TEST(Cmdline, EmptyAndCommentLines) {
  split_result s;
  split(s, "   ");
  ASSERT_TRUE(s.n.has_value());
  EXPECT_EQ(*s.n, 0u);
  split(s, "boot # not this");
  ASSERT_TRUE(s.n.has_value());
  EXPECT_EQ(*s.n, 1u);
  split(s, "# only a comment");
  ASSERT_TRUE(s.n.has_value());
  EXPECT_EQ(*s.n, 0u);
}

TEST(Cmdline, QuotesAndEscapes) {
  split_result s;
  split(s, "a \"b c\" 'd \\e' f\\ g \"q\\\"r\" \"\" x\"y z\"w");
  ASSERT_TRUE(s.n.has_value());
  ASSERT_EQ(*s.n, 7u);
  EXPECT_EQ(s.arg(0), reloco::string_view("a"));
  EXPECT_EQ(s.arg(1), reloco::string_view("b c"));
  EXPECT_EQ(s.arg(2), reloco::string_view("d \\e")); // single quotes are literal
  EXPECT_EQ(s.arg(3), reloco::string_view("f g"));
  EXPECT_EQ(s.arg(4), reloco::string_view("q\"r"));
  EXPECT_EQ(s.arg(5), reloco::string_view(""));
  EXPECT_EQ(s.arg(6), reloco::string_view("xy zw"));
}

TEST(Cmdline, Errors) {
  split_result s;
  split(s, "a \"unterminated");
  ASSERT_FALSE(s.n.has_value());
  EXPECT_EQ(s.n.error(), reloco::error::invalid_argument);
  split(s, "a b\\");
  ASSERT_FALSE(s.n.has_value());
  EXPECT_EQ(s.n.error(), reloco::error::invalid_argument);
  split(s, "a b c", 2);
  ASSERT_FALSE(s.n.has_value());
  EXPECT_EQ(s.n.error(), reloco::error::out_of_range);
}

TEST(Cmdline, ParseNumber) {
  EXPECT_EQ(num("0"), 0u);
  EXPECT_EQ(num("1234"), 1234u);
  EXPECT_EQ(num("0x80000"), 0x80000u);
  EXPECT_EQ(num("0XfF"), 255u);
  EXPECT_EQ(num("0b101"), 5u);
  EXPECT_EQ(num("017"), 15u);
  EXPECT_EQ(num("0xffffffffffffffff"), UINT64_MAX);
  EXPECT_EQ(parse_number("").error(), reloco::error::invalid_argument);
  EXPECT_EQ(parse_number("0x").error(), reloco::error::invalid_argument);
  EXPECT_EQ(parse_number("12a").error(), reloco::error::invalid_argument);
  EXPECT_EQ(parse_number("0b12").error(), reloco::error::invalid_argument);
  EXPECT_EQ(parse_number("089").error(), reloco::error::invalid_argument);
  EXPECT_EQ(parse_number("0x10000000000000000").error(), reloco::error::out_of_range);
}
