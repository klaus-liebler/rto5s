// SPDX-License-Identifier: EUPL-1.2
//
// rtos::fs::Path and the FAT on-disk helpers (fat_layout.hpp): normalization, the name rules,
// compile-time checked literals, the format plan per size, short names (exact 8.3 with the NT case
// bits, "~n" tails), the long-name checksum, UTF-8 <-> UTF-16 and DOS time stamps. Most of it is
// checked at compile time (static_assert): these functions are constexpr.
#include <gtest/gtest.h>

#include <string>
#include <string_view>
#include <vector>

#include "rtos/fs/fat_layout.hpp"
#include "rtos/fs/path.hpp"

namespace {

using namespace rtos::fs;
using namespace std::string_view_literals;

// ---- Path ------------------------------------------------------------------------------------------

static_assert(Path().str() == "/");
static_assert(Path("/").is_root());
static_assert(Path("/PLC/PROJECTS").str() == "/PLC/PROJECTS");
static_assert(Path("//a///b/").str() == "/a/b");
static_assert(Path("/a/./b/../c").str() == "/a/c");
static_assert(Path("/a/..").str() == "/");
static_assert(Path("/a/b").filename() == "b");
static_assert(Path("/a/b").parent().str() == "/a");
static_assert(Path("/a").parent().str() == "/");
static_assert(Path("/").filename().empty());
static_assert(Path("/Prüfung/Ä.txt").filename() == "Ä.txt");
static_assert(Path::parse("relative").error() == Error::InvalidName);
static_assert(Path::parse("").error() == Error::InvalidName);
static_assert(Path::parse("/..").error() == Error::InvalidName);
static_assert(Path::parse("/a/b?").error() == Error::InvalidName);
static_assert(Path::parse("/name.").error() == Error::InvalidName);
static_assert(Path::parse("/name ").error() == Error::InvalidName);
static_assert(Path::parse("/a\x01").error() == Error::InvalidName);
static_assert(Path::parse("/\xC3").error() == Error::InvalidName);          // truncated UTF-8
static_assert(Path::parse("/\xC0\x80").error() == Error::InvalidName);      // overlong
static_assert(Path::parse("/\xED\xA0\x80").error() == Error::InvalidName);  // a surrogate
static_assert(Path("/a").join("b/../c").value().str() == "/a/c");
static_assert(Path("/a").join("/b").error() == Error::InvalidName);
static_assert(valid_name(".hidden"));
static_assert(!valid_name("."));
static_assert(!valid_name("a:b"));

TEST(FsPath, ComponentsInOrder) {
    std::vector<std::string> names;
    for (const std::string_view n : Path("/MISSIONS/12.msn").components()) {
        names.emplace_back(n);
    }
    EXPECT_EQ(names, (std::vector<std::string>{"MISSIONS", "12.msn"}));
    int none = 0;
    for ([[maybe_unused]] std::string_view n : Path("/").components()) {
        ++none;
    }
    EXPECT_EQ(none, 0);
}

TEST(FsPath, LengthLimits) {
    const std::string long_name(255, 'x');
    EXPECT_TRUE(Path::parse("/" + long_name));
    EXPECT_FALSE(Path::parse("/" + long_name + "x"));  // a name of 256 units
    std::string deep;
    while (deep.size() < 250) {
        deep += "/abcd";
    }
    EXPECT_TRUE(Path::parse(deep));
    EXPECT_FALSE(Path::parse(deep + "/abcdefghij"));  // beyond max_path bytes
    // names count UTF-16 units: 128 x "é" (2 bytes each) is 128 units but 256 bytes - too long a path
    std::string accents;
    for (int i = 0; i < 127; ++i) {
        accents += "\xC3\xA9";
    }
    EXPECT_TRUE(Path::parse("/" + accents));
}

// Regression: GCC 16.2 folds these calls (constant arguments, not manifestly constant-evaluated) with
// a __builtin_memchr that counts from the start of the literal, so string_view::find on a substr of
// it returned a wrong index and parse() failed - only in this combination: static_assert, constexpr
// variables and run-time strings were fine. path.hpp avoids find() (detail::find).
TEST(FsPath, RuntimeParseMatchesLiteral) {
    const auto p = Path::parse("/PLC//PROJECTS/./x/..");
    ASSERT_TRUE(p);
    EXPECT_EQ(*p, Path("/PLC/PROJECTS"));
    EXPECT_STREQ(p->c_str(), "/PLC/PROJECTS");
    EXPECT_STREQ(p->parent().c_str(), "/PLC");
    const auto q = Path("/MISSIONS").join("a/b.msn");
    ASSERT_TRUE(q);
    EXPECT_STREQ(q->c_str(), "/MISSIONS/a/b.msn");
    const auto s = fat::exact_short_name("ab.c.d");  // a dot in the extension
    EXPECT_FALSE(s);
}

// ---- calendar ------------------------------------------------------------------------------------

static_assert(from_unix_seconds(0) == DateTime{1970, 1, 1, 0, 0, 0});
static_assert(from_unix_seconds(951'782'400) == DateTime{2000, 2, 29, 0, 0, 0});    // leap day of a century leap year
static_assert(from_unix_seconds(1'796'218'662) == DateTime{2026, 12, 2, 13, 37, 42});
static_assert(from_unix_seconds(4'107'542'399) == DateTime{2100, 2, 28, 23, 59, 59});  // 2100 is no leap year
static_assert(from_unix_seconds(4'107'542'400) == DateTime{2100, 3, 1, 0, 0, 0});
// ---- format plan -----------------------------------------------------------------------------------

using fat::FatType;
using fat::FormatOptions;
using fat::plan_format;

// the Nucleo's flash volume: 512 KB -> FAT12, one sector per cluster, no partition table
constexpr auto flash_plan = plan_format(1024, {});
static_assert(flash_plan && flash_plan->geometry.type == FatType::Fat12 && flash_plan->volume_start == 0 &&
              flash_plan->geometry.sectors_per_cluster == 1 && flash_plan->geometry.root_entries == 512);
// 32 MB: FAT16 without partition table
constexpr auto plan_32m = plan_format(65'536, {});
static_assert(plan_32m && plan_32m->geometry.type == FatType::Fat16 && plan_32m->volume_start == 0);
// an 8 GB card: FAT32, 4 KB clusters, MBR at 4 MB, data region on a 4 MB boundary
constexpr auto plan_8g = plan_format(15'523'840, {});
static_assert(plan_8g && plan_8g->geometry.type == FatType::Fat32 && plan_8g->geometry.sectors_per_cluster == 8 &&
              plan_8g->volume_start == 8192 && plan_8g->partition_type == 0x0C &&
              (plan_8g->volume_start + plan_8g->geometry.data_start()) % 8192 == 0);
// FAT32 forced on a small device (the host tests' FAT32 volume)
constexpr auto plan_fat32 = plan_format(81'920, {.type = FatType::Fat32, .sectors_per_cluster = 1, .partitioning = fat::Partitioning::none});
static_assert(plan_fat32 && plan_fat32->geometry.cluster_count >= 65'525);
static_assert(!plan_format(81'920, {.type = FatType::Fat12, .sectors_per_cluster = 1}));  // too many clusters for FAT12
static_assert(!plan_format(1024, {.sectors_per_cluster = 3}));

TEST(FatLayout, PlannedGeometryIsConsistentForManySizes) {
    for (std::uint64_t sectors = 200; sectors < 70'000'000; sectors = sectors * 3 / 2 + 7) {
        const auto plan = plan_format(sectors, {});
        if (!plan) {
            EXPECT_LT(sectors, 1000u) << sectors;
            continue;
        }
        const fat::Geometry& g = plan->geometry;
        EXPECT_EQ(fat::type_for(g.cluster_count), g.type) << sectors;
        EXPECT_GE(g.fat_sectors, fat::Geometry::fat_sectors_for(g.type, g.cluster_count)) << sectors;
        EXPECT_LE(std::uint64_t{plan->volume_start} + g.total_sectors, sectors) << sectors;
        EXPECT_LE(g.data_start() + std::uint64_t{g.cluster_count} * g.sectors_per_cluster, g.total_sectors) << sectors;
        EXPECT_EQ((plan->volume_start + g.data_start()) % g.sectors_per_cluster, 0u) << sectors;
        // the boot sector it writes parses back to the same geometry
        std::array<std::byte, 512> boot{};
        fat::write_boot_sector(*plan, {'N', 'O', ' ', 'N', 'A', 'M', 'E', ' ', ' ', ' ', ' '}, 1, boot);
        const auto back = fat::parse_boot_sector(boot, g.total_sectors);
        ASSERT_TRUE(back) << sectors;
        EXPECT_EQ(back->cluster_count, g.cluster_count) << sectors;
        EXPECT_EQ(back->data_start(), g.data_start()) << sectors;
        EXPECT_EQ(back->type, g.type) << sectors;
    }
}

TEST(FatLayout, BootSectorRejectsNonsense) {
    std::array<std::byte, 512> boot{};
    fat::write_boot_sector(*flash_plan, {'X', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' '}, 1, boot);
    ASSERT_TRUE(fat::parse_boot_sector(boot, 1024));
    EXPECT_EQ(fat::parse_boot_sector(boot, 1000).error(), Error::Corrupt);  // larger than the device
    auto broken = boot;
    broken[13] = std::byte{3};  // sectors per cluster not a power of two
    EXPECT_EQ(fat::parse_boot_sector(broken, 1024).error(), Error::Corrupt);
    broken = boot;
    broken[11] = std::byte{0};
    broken[12] = std::byte{0x10};  // 4096-byte sectors
    EXPECT_EQ(fat::parse_boot_sector(broken, 1024).error(), Error::Unsupported);
    broken = boot;
    fat::put16(broken, 22, 1);  // a FAT too small for the clusters
    EXPECT_EQ(fat::parse_boot_sector(broken, 1024).error(), Error::Corrupt);
}

TEST(FatLayout, PartitionTableLeadsToTheVolume) {
    std::array<std::byte, 512> mbr{};
    fat::write_mbr(*plan_8g, mbr);
    EXPECT_EQ(fat::volume_start(mbr, 15'523'840).value(), 8192u);
    EXPECT_FALSE(fat::volume_start(mbr, 8000));  // the partition does not fit the device
}

// ---- names ---------------------------------------------------------------------------------------------

constexpr bool raw_is(const fat::RawName& r, std::string_view s) { return std::string_view(r.data(), r.size()) == s; }

static_assert(raw_is(fat::exact_short_name("3.msn")->raw, "3       MSN"));
static_assert(fat::exact_short_name("3.msn")->case_flags == fat::case_lower_ext);  // a base without letters has no case
static_assert(fat::exact_short_name("README.TXT")->case_flags == 0);
static_assert(fat::exact_short_name("readme.TXT")->case_flags == fat::case_lower_base);
static_assert(!fat::exact_short_name("ReadMe.txt"));     // mixed case
static_assert(!fat::exact_short_name("project.fcuplc.json"));
static_assert(!fat::exact_short_name("toolongname.txt"));
static_assert(!fat::exact_short_name("a b.txt"));
static_assert(!fat::exact_short_name("x.jpeg"));
static_assert(raw_is(fat::basis_name("project.fcuplc.json").raw, "PROJECTFJSO"));  // base before the last dot
static_assert(raw_is(fat::with_tail(fat::basis_name("project.fcuplc.json").raw, 1), "PROJEC~1JSO"));
static_assert(raw_is(fat::with_tail(fat::basis_name("a.b").raw, 12), "A~12    B  "));
static_assert(raw_is(fat::basis_name(".profile").raw, "PROFILE    "));
static_assert(raw_is(fat::basis_name("Prüfung 1+2.txt").raw, "PR_FUNG1TXT"));
static_assert(fat::same_name("Project.JSON", "project.json"));
static_assert(!fat::same_name("Ä", "ä"));  // beyond ASCII: exact

TEST(FatLayout, ShortNameText) {
    std::array<char, 24> text{};
    const auto n = fat::exact_short_name("3.msn");
    EXPECT_EQ(std::string_view(text.data(), fat::short_name_text(n->raw, n->case_flags, text)), "3.msn");
    EXPECT_EQ(std::string_view(text.data(), fat::short_name_text(n->raw, 0, text)), "3.MSN");
    const fat::RawName no_ext{'M', 'I', 'S', 'S', 'I', 'O', 'N', 'S', ' ', ' ', ' '};
    EXPECT_EQ(std::string_view(text.data(), fat::short_name_text(no_ext, 0, text)), "MISSIONS");
}

TEST(FatLayout, ChecksumOfAKnownName) {
    // "FILENAME.TXT" -> checksum 0x5F (computed independently with the spec's algorithm)
    const fat::RawName raw{'F', 'I', 'L', 'E', 'N', 'A', 'M', 'E', 'T', 'X', 'T'};
    std::uint8_t sum = 0;
    for (const char c : raw) {
        sum = static_cast<std::uint8_t>(((sum & 1) ? 0x80 : 0) + (sum >> 1) + static_cast<std::uint8_t>(c));
    }
    EXPECT_EQ(fat::name_checksum(raw), sum);
}

TEST(FatLayout, Utf16RoundTrip) {
    for (const std::string_view name : {"plain.txt"sv, "Prüfung.txt"sv, "日本語.txt"sv, "emoji 😀.txt"sv}) {
        fat::Utf16Name units{};
        const std::size_t n = fat::to_utf16(name, units);
        std::array<char, 255> back{};
        const auto k = fat::to_utf8(std::span(units.data(), n), back);
        ASSERT_TRUE(k) << name;
        EXPECT_EQ(std::string_view(back.data(), *k), name);
    }
    const std::array<char16_t, 1> lone{0xD800};
    std::array<char, 8> out{};
    EXPECT_FALSE(fat::to_utf8(lone, out));
}

static_assert(fat::from_dos(fat::dos_date({2026, 12, 2, 23, 59, 58}), fat::dos_time({2026, 12, 2, 23, 59, 58})) ==
              DateTime{2026, 12, 2, 23, 59, 58});
static_assert(fat::dos_date({1970, 1, 1}) == fat::dos_date({1980, 1, 1}));  // clamped to FAT's epoch

}  // namespace
