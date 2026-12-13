// SPDX-License-Identifier: EUPL-1.2
//
// JSON: the grammar of RFC 8259, numbers, strings, walking over values, the writer; JSONTestSuite and
// cases of RapidJSON from json_suite.tsv (tools/import_json_suites.py).
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdlib>
#include <cmath>
#include <cstring>
#include <fstream>
#include <limits>
#include <map>
#include <string>
#include <vector>

#include "rtos/json/json.hpp"

namespace {

using namespace rtos::json;

// everything works at compile time
static_assert(parse(R"({"a":[1,{"b":-2}]})")->find("a")->kind() == Kind::Array);
static_assert(*parse(R"( {"x" : 12 } )")->find("x")->integer<int>() == 12);

TEST(Json, AcceptsTheGrammar) {
    for (const char* text : {"0", "-0", " 12 ", "-1.5e+10", "1E5", "0.5", "\"\"", "true", "false", "null", "[]", "{}", "[ ]", "{ }",
                             "[[[]],{}]", R"({"a":1,"b":[true,null],"":{}})", R"("\u00e4\"\\\/\b\f\n\r\t")", "\t\r\n[1 , 2]\n",
                             R"(["]","}",",",":","\\"])"}) {
        EXPECT_TRUE(parse(text)) << text;
    }
}

TEST(Json, RefusesEverythingElse) {
    for (const char* text :
         {"", " ", "1 2", "01", "-", "+1", "1.", ".5", "1e", "1e+", "0x10", "NaN", "Infinity", "tru", "truee", "nul", "TRUE", "'a'",
          "\"a", "\"\\", "\"\\x\"", "\"\\u12\"", "\"\\u12g4\"", "\"a\nb\"", "[", "]", "[1", "[1,", "[1,]", "[,1]", "[1 2]", "[1}", "{",
          "{1:2}", "{\"a\"}", "{\"a\":}", "{\"a\":1,}", "{\"a\":1]", "{\"a\" 1}", "{,}", "[]]", "{}{}", "/**/1", "[1]x", "\"a\"\"b\"",
          "{\"a\":1 \"b\":2}"}) {
        EXPECT_FALSE(parse(text)) << text;
    }
    EXPECT_FALSE(parse(std::string_view("1\0", 2)));
}

// Found by mutation: after a broken string the rest of it was still taken for a number or a literal.
TEST(Json, ABrokenStringIsNotAnotherValue) {
    for (const char* text : {"\"\\3", "\"a\n5", "[\"\\3,{}]", "\"\\true", "\"\\u12g4", "\"\\xtrue"}) {
        EXPECT_FALSE(parse(text)) << text;
    }
}

TEST(Json, NestingIsLimited) {
    const auto nested = [](std::size_t n) { return std::string(n, '[') + std::string(n, ']'); };
    EXPECT_TRUE(parse(nested(max_depth)));
    EXPECT_FALSE(parse(nested(max_depth + 1)));
    EXPECT_FALSE(parse(std::string(100'000, '[')));  // JSONTestSuite n_structure_100000_opening_arrays
    std::string open;                                // n_structure_open_array_object
    for (int i = 0; i < 50'000; ++i) {
        open += R"([{"":)";
    }
    EXPECT_FALSE(parse(open));
}

template <class T>
std::optional<T> integer(const char* text) {
    return parse(text)->integer<T>();
}

TEST(Json, IntegersAreExactInEverySpelling) {
    EXPECT_EQ(integer<int>("-0"), 0);
    EXPECT_EQ(integer<unsigned>("-0"), 0u);
    EXPECT_EQ(integer<int>("1.0"), 1);
    EXPECT_EQ(integer<int>("1e3"), 1000);
    EXPECT_EQ(integer<int>("1250e-1"), 125);
    EXPECT_EQ(integer<int>("12.5e1"), 125);
    EXPECT_EQ(integer<int>("1.5"), std::nullopt);
    EXPECT_EQ(integer<int>("1e-1"), std::nullopt);
    EXPECT_EQ(integer<int>("0e999999999999"), 0);
    EXPECT_EQ(integer<int>("1e999999999999"), std::nullopt);
    EXPECT_EQ(integer<int>("1.0000000000000000000000000000"), 1);
    EXPECT_EQ(integer<int>("1.0000000000000000000000000001"), std::nullopt);
    EXPECT_EQ(integer<std::uint16_t>("65535"), 65535);
    EXPECT_EQ(integer<std::uint16_t>("65536"), std::nullopt);
    EXPECT_EQ(integer<std::uint16_t>("-1"), std::nullopt);
    EXPECT_EQ(integer<std::int16_t>("-32768"), -32768);
    EXPECT_EQ(integer<std::int16_t>("-32769"), std::nullopt);
    EXPECT_EQ(integer<std::int16_t>("32768"), std::nullopt);
    EXPECT_EQ(integer<std::uint64_t>("18446744073709551615"), UINT64_MAX);
    EXPECT_EQ(integer<std::uint64_t>("18446744073709551616"), std::nullopt);
    EXPECT_EQ(integer<std::uint64_t>("184467440737095516150"), std::nullopt);
    EXPECT_EQ(integer<std::int64_t>("-9223372036854775808"), INT64_MIN);
    EXPECT_EQ(integer<std::int64_t>("-9223372036854775809"), std::nullopt);
    EXPECT_EQ(integer<int>("\"1\""), std::nullopt);
    EXPECT_EQ(integer<int>("true"), std::nullopt);
}

TEST(Json, Doubles) {
    const auto number = [](const char* text) { return parse(text)->number(); };
    for (const char* text : {"0", "0.1", "-273.15", "3.14159265358979", "1e22", "1.5e-7", "123456789012345"}) {
        EXPECT_EQ(number(text), std::strtod(text, nullptr)) << text;
    }
    for (const char* text : {"1e300", "1.7976931348623157e308", "2.5e-300", "123456789012345678901234567890"}) {
        const double expected = std::strtod(text, nullptr);
        ASSERT_TRUE(number(text)) << text;
        EXPECT_NEAR(*number(text) / expected, 1, 1e-14) << text;
    }
    EXPECT_EQ(number("1e400"), std::nullopt);
    EXPECT_EQ(number("1e-999999999"), 0.0);
    EXPECT_EQ(number("null"), std::nullopt);
}

TEST(Json, StringsAreUnescaped) {
    std::array<char, 32> out{};
    EXPECT_EQ(parse(R"("a\"\\\/\n\u0041\u00e4\u20ac\ud83d\ude00")")->string(out), "a\"\\/\nA\xC3\xA4\xE2\x82\xAC\xF0\x9F\x98\x80");
    // lone or swapped surrogates
    EXPECT_EQ(parse(R"("\ud83dx")")->string(out), "\xEF\xBF\xBDx");
    EXPECT_EQ(parse(R"("\ud83d\u0041")")->string(out), "\xEF\xBF\xBD" "A");
    EXPECT_EQ(parse(R"("\ude00\ud83d")")->string(out), "\xEF\xBF\xBD\xEF\xBF\xBD");
    EXPECT_EQ(parse(R"("\u0000")")->string(out), std::string_view("\0", 1));
    EXPECT_EQ(parse(R"("abcd")")->string(std::span(out).first(4)), "abcd");
    EXPECT_EQ(parse(R"("abcde")")->string(std::span(out).first(4)), std::nullopt);
    EXPECT_EQ(parse("12")->string(out), std::nullopt);
    EXPECT_TRUE(*parse(R"("V\u0061lve")") == "Valve");
    EXPECT_FALSE(*parse(R"("Valve")") == "Valve1");
    EXPECT_FALSE(*parse(R"("Valve1")") == "Valve");
}

TEST(Json, WalksOverContainers) {
    const std::string_view text = R"( { "a" : [ 1 , "x]" , {"b":[]} , [ ] ] , "c\u0064" : { } , "a" : 5, "e":"}" } )";
    const auto v = parse(text);
    ASSERT_TRUE(v);
    std::vector<std::string> seen;
    for (const auto [name, value] : v->members()) {
        std::array<char, 8> n{};
        seen.emplace_back(std::string(*name.string(n)) + "=" + std::string(value.text()));
    }
    EXPECT_EQ(seen, (std::vector<std::string>{R"(a=[ 1 , "x]" , {"b":[]} , [ ] ])", "cd={ }", "a=5", R"(e="}")"}));
    seen.clear();
    const auto a = v->find("a");  // the first of two
    ASSERT_TRUE(a);
    for (const Value e : a->elements()) {
        seen.emplace_back(e.text());
    }
    EXPECT_EQ(seen, (std::vector<std::string>{"1", "\"x]\"", "{\"b\":[]}", "[ ]"}));
    EXPECT_TRUE(v->find("cd"));
    EXPECT_FALSE(v->find("x"));
    for (const char* other : {"[]", "{}", "1", "\"a\"", "null"}) {
        EXPECT_TRUE(parse(other)->members().begin() == Cursor::End{}) << other;
        EXPECT_TRUE(parse(other)->elements().begin() == Cursor::End{}) << other;
    }
}

TEST(Json, FindsSeveralMembersInOnePass) {
    const auto v = parse(R"({"port":1883,"x":{"host":"no"},"host":"a","port":1})");
    const auto [host, user, port] = v->find("host", "user", "port");
    ASSERT_TRUE(host && port);
    EXPECT_TRUE(*host == "a");
    EXPECT_FALSE(user);
    EXPECT_EQ(port->integer<int>(), 1883);  // the first of two
    EXPECT_FALSE(parse("[1]")->find("a", "b")[0]);
}

TEST(Json, WriterPlacesCommasAndEscapes) {
    std::array<char, 160> buffer{};
    Writer w{buffer};
    w.begin_object().member("a", 1).member("b", "x\"\\\n:").key("c").begin_array().value(true).value(-5).value(nullptr);
    w.begin_array().end_array().begin_object().end_object().end_array();
    w.member("d", std::uint64_t{UINT64_MAX}).member("e", std::int64_t{INT64_MIN}).end_object();
    EXPECT_EQ(w.text(), R"({"a":1,"b":"x\"\\\u000a:","c":[true,-5,null,[],{}],"d":18446744073709551615,"e":-9223372036854775808})");
    EXPECT_TRUE(parse(w.text()));
}

TEST(Json, WriterReportsAFullBuffer) {
    std::array<char, 7> buffer{};
    Writer fits{buffer};
    EXPECT_EQ(fits.begin_object().member("a", 1).end_object().text(), R"({"a":1})");
    Writer full{buffer};
    full.begin_object().member("a", 12).end_object();
    EXPECT_FALSE(full.ok());
    EXPECT_EQ(full.text(), "");
}

TEST(Json, TestSuites) {
    std::ifstream file(JSON_SUITE, std::ios::binary);
    std::map<char, int> count;
    for (std::string line; std::getline(file, line);) {
        if (line.starts_with('#')) {
            continue;
        }
        const std::size_t tab = line.find('\t', 2);
        const std::string name = line.substr(2, tab - 2);
        std::vector<char> text;  // exactly as long as the text
        for (std::size_t i = tab + 1; i < line.size(); ++i) {
            if (line[i] == '\\') {
                text.push_back(static_cast<char>(std::stoi(line.substr(i + 2, 2), nullptr, 16)));
                i += 3;
            } else {
                text.push_back(line[i]);
            }
        }
        text.shrink_to_fit();
        const auto v = parse({text.data(), text.size()});
        ++count[line[0]];
        if (line[0] == 'd') {
            double expected = 0;  // not strtod: MinGW's makes 2.2e-16 of 0.99999999999999994448...
            const auto r = std::from_chars(text.data(), text.data() + text.size(), expected);
            const bool limit = std::abs(expected) == std::numeric_limits<double>::max() && !v->number();  // an ulp off
            ASSERT_TRUE(v) << name;
            if (r.ec == std::errc{} && !limit) {
                ASSERT_TRUE(v->number()) << name;
                EXPECT_NEAR(*v->number(), expected, std::max(std::abs(expected) * 1e-14, 1e-322)) << name;
                EXPECT_EQ(std::signbit(*v->number()), std::signbit(expected)) << name;
            }
        } else if (line[0] != 'i') {
            EXPECT_EQ(v.has_value(), line[0] == 'y') << name;
        }
    }
    EXPECT_EQ(count['y'], 95);
    EXPECT_GE(count['n'], 186);
    EXPECT_GE(count['d'], 60);
}

// The text ends where its buffer ends: nothing may be read beyond (ASan in the Linux build).
TEST(Json, StaysInsideTheText) {
    for (const char* text : {"12", "\"ab\"", "[1]", "{\"a\":\"\\ud83d\"}", "true", "\"\\ud83d\"", "{\"a\":[1,2]}"}) {
        const std::size_t n = std::strlen(text);
        for (std::size_t k = 0; k <= n; ++k) {
            const std::vector<char> exact(text, text + k);
            const auto v = parse({exact.data(), k});
            if (!v) {
                continue;
            }
            std::array<char, 8> out{};
            (void)v->string(out);
            (void)v->integer<int>();
            (void)v->number();
            for (const auto [name, value] : v->members()) {
                (void)value.string(out);
            }
        }
    }
}

}  // namespace
