// SPDX-License-Identifier: MIT
//
// rtos::fs::Fat on a RAM disk, for FAT12, FAT16 and FAT32 alike (typed tests): format and mount,
// files across a remount, long names (mixed case, UTF-8, many of them), plain lower-case 8.3 names
// without long entries, directories (nesting, listing, removing), rename and move (replacing a
// file, a directory's ".." following it), append, seek, truncate, large files through the direct
// multi-sector path and through unaligned buffers, a full volume, open-file rules (Busy), a
// partition table, the card pulled out, and hostile media that must fail cleanly.
#include <gtest/gtest.h>

#include <cstring>
#include <map>
#include <random>
#include <string>
#include <vector>

#include "rtos/fs/fat.hpp"

namespace {

using namespace rtos::fs;
using rtos::storage::SdStatus;

/// RAM blocks; refuses unaligned buffers like the SDMMC's IDMA; counts commands.
struct RamDisk {
    std::vector<std::byte> data;
    bool present = true;
    int reads = 0;
    int writes = 0;
    int fail_at = -1;  ///< >= 0: this command (counted from now) fails, and with `stays` every later one
    bool stays = false;
    int failed = 0;

    /// Counts a command down; true: it fails.
    bool faulty() noexcept {
        if (fail_at < 0) {
            return false;
        }
        if (fail_at == 0) {
            fail_at = stays ? 0 : -1;
            ++failed;
            return true;
        }
        --fail_at;
        return false;
    }

    explicit RamDisk(std::uint64_t blocks) : data(blocks * 512) {}
    SdStatus read(std::uint64_t block, std::span<std::byte> out) noexcept {
        if (!present) {
            return SdStatus::NoCard;
        }
        if (faulty()) {
            return SdStatus::CardError;
        }
        if (reinterpret_cast<std::uintptr_t>(out.data()) % 4 != 0 || (block * 512 + out.size()) > data.size()) {
            return SdStatus::CardError;
        }
        std::memcpy(out.data(), data.data() + block * 512, out.size());
        ++reads;
        return SdStatus::Ok;
    }
    SdStatus write(std::uint64_t block, std::span<const std::byte> in) noexcept {
        if (!present) {
            return SdStatus::NoCard;
        }
        if (faulty()) {
            return SdStatus::CardError;
        }
        if (reinterpret_cast<std::uintptr_t>(in.data()) % 4 != 0 || (block * 512 + in.size()) > data.size()) {
            return SdStatus::CardError;
        }
        std::memcpy(data.data() + block * 512, in.data(), in.size());
        ++writes;
        return SdStatus::Ok;
    }
    std::uint64_t blocks() const noexcept { return data.size() / 512; }
};
static_assert(rtos::storage::BlockDevice<RamDisk>);

struct TestClock {
    static DateTime now() noexcept { return {2026, 12, 2, 13, 37, 42}; }
};

using Fs = Fat<RamDisk, FatConfig{.cache_sectors = 4, .max_open_files = 4}, TestClock>;
static_assert(FileSystem<Fs>);

std::vector<std::byte> pattern(std::size_t n, unsigned seed) {
    std::vector<std::byte> v(n);
    for (std::size_t i = 0; i < n; ++i) {
        v[i] = static_cast<std::byte>((i * 31 + seed * 7 + (i >> 9)) & 0xFF);
    }
    return v;
}

void put_file(Fs& fs, const Path& path, std::span<const std::byte> content) {
    auto f = fs.open(path, replace);
    ASSERT_TRUE(f) << path.c_str() << ": " << describe(f.error());
    auto n = f->write(content);
    ASSERT_TRUE(n) << describe(n.error());
    ASSERT_EQ(*n, content.size());
    ASSERT_TRUE(f->close());
}
void put_text(Fs& fs, const Path& path, std::string_view text) { put_file(fs, path, std::as_bytes(std::span(text))); }

std::vector<std::byte> get_file(Fs& fs, const Path& path) {
    auto f = fs.open(path, OpenMode::read);
    if (!f) {
        ADD_FAILURE() << path.c_str() << ": " << describe(f.error());
        return {};
    }
    std::vector<std::byte> v(f->size());
    auto n = f->read(std::span(v));
    EXPECT_TRUE(n);
    EXPECT_EQ(n.value_or(0), v.size());
    return v;
}
std::string get_text(Fs& fs, const Path& path) {
    const auto v = get_file(fs, path);
    return {reinterpret_cast<const char*>(v.data()), v.size()};
}

std::map<std::string, Entry> list(Fs& fs, const Path& dir) {
    std::map<std::string, Entry> out;
    auto d = fs.open_directory(dir);
    EXPECT_TRUE(d) << dir.c_str();
    if (!d) {
        return out;
    }
    for (;;) {
        auto e = d->next();
        EXPECT_TRUE(e);
        if (!e || !*e) {
            break;
        }
        out.emplace(std::string((*e)->name()), **e);
    }
    return out;
}

Path p(std::string_view s) { return Path::parse(s).value(); }

// ---- per FAT type ----------------------------------------------------------------------------------

template <fat::FatType T>
struct Kind {
    static constexpr fat::FatType type = T;
    static std::uint64_t blocks() {
        return T == fat::FatType::Fat12 ? 2048 : T == fat::FatType::Fat16 ? 65'536 : 81'920;
    }
    static fat::FormatOptions options() {
        fat::FormatOptions o;
        o.type = T;
        o.partitioning = fat::Partitioning::none;
        if (T == fat::FatType::Fat32) {
            o.sectors_per_cluster = 1;
        }
        return o;
    }
};

template <class K>
class FatTyped : public ::testing::Test {
protected:
    FatTyped() : disk(K::blocks()), fs(disk) {
        EXPECT_TRUE(fs.format(K::options()));
        EXPECT_TRUE(fs.mount());
        EXPECT_EQ(fs.type(), K::type);
    }
    void remount() {
        ASSERT_TRUE(fs.unmount());
        ASSERT_TRUE(fs.mount());
    }
    RamDisk disk;
    Fs fs;
};
using Kinds = ::testing::Types<Kind<fat::FatType::Fat12>, Kind<fat::FatType::Fat16>, Kind<fat::FatType::Fat32>>;
TYPED_TEST_SUITE(FatTyped, Kinds);

TYPED_TEST(FatTyped, FilesSurviveARemount) {
    put_text(this->fs, "/HELLO.TXT", "rto5s\n");
    const auto big = pattern(20'000, 3);
    put_file(this->fs, "/data.bin", big);
    this->remount();
    EXPECT_EQ(get_text(this->fs, "/HELLO.TXT"), "rto5s\n");
    EXPECT_EQ(get_file(this->fs, "/data.bin"), big);
    const auto e = this->fs.status("/data.bin");
    ASSERT_TRUE(e);
    EXPECT_EQ(e->size, 20'000u);
    EXPECT_EQ(e->modified, (DateTime{2026, 12, 2, 13, 37, 42}));
}

TYPED_TEST(FatTyped, LongAndShortNames) {
    put_text(this->fs, "/3.msn", "a");                    // lower-case 8.3: no long entries
    put_text(this->fs, "/project.fcuplc.json", "b");      // long
    put_text(this->fs, "/Mixed Case Name.Txt", "c");
    put_text(this->fs, "/Prüfung – Ü.txt", "d");          // UTF-8, non-Latin-1 dash
    const auto names = list(this->fs, "/");
    EXPECT_EQ(names.size(), 4u);
    EXPECT_TRUE(names.contains("3.msn"));
    EXPECT_TRUE(names.contains("project.fcuplc.json"));
    EXPECT_TRUE(names.contains("Mixed Case Name.Txt"));
    EXPECT_TRUE(names.contains("Prüfung – Ü.txt"));
    // case-insensitive lookup, and by the generated short name
    EXPECT_EQ(get_text(this->fs, "/PROJECT.FCUPLC.JSON"), "b");
    EXPECT_EQ(get_text(this->fs, "/PROJEC~1.JSO"), "b");
    EXPECT_EQ(get_text(this->fs, "/3.MSN"), "a");
    // an existing name in another case is the same file
    EXPECT_EQ(this->fs.open("/MIXED CASE NAME.TXT", OpenMode::write | OpenMode::create | OpenMode::exclusive).error(),
              Error::Exists);
}

TYPED_TEST(FatTyped, ManySimilarLongNamesGetDistinctShortNames) {
    for (int i = 0; i < 40; ++i) {
        put_text(this->fs, p("/project number " + std::to_string(i) + ".fcuplc.json"), std::to_string(i));
    }
    this->remount();
    for (int i = 0; i < 40; ++i) {
        EXPECT_EQ(get_text(this->fs, p("/project number " + std::to_string(i) + ".fcuplc.json")), std::to_string(i));
    }
    EXPECT_EQ(list(this->fs, "/").size(), 40u);
}

TYPED_TEST(FatTyped, Directories) {
    ASSERT_TRUE(this->fs.create_directory("/PLC"));
    ASSERT_TRUE(this->fs.create_directory("/PLC/PROJECTS"));
    EXPECT_EQ(this->fs.create_directory("/PLC").error(), Error::Exists);
    EXPECT_EQ(this->fs.create_directory("/none/x").error(), Error::NotFound);
    put_text(this->fs, "/PLC/PROJECTS/Line 1.fcuplc.json", "x");
    put_text(this->fs, "/PLC/project.fcuplc.json", "y");
    EXPECT_EQ(this->fs.open("/PLC/project.fcuplc.json/x", OpenMode::read).error(), Error::NotADirectory);
    EXPECT_EQ(this->fs.open("/PLC", OpenMode::read).error(), Error::IsADirectory);
    this->remount();
    auto in_plc = list(this->fs, "/PLC");
    EXPECT_EQ(in_plc.size(), 2u);
    EXPECT_TRUE(in_plc.at("PROJECTS").directory);
    EXPECT_FALSE(in_plc.at("project.fcuplc.json").directory);
    EXPECT_EQ(list(this->fs, "/PLC/PROJECTS").size(), 1u);
    EXPECT_EQ(this->fs.remove("/PLC/PROJECTS").error(), Error::NotEmpty);
    ASSERT_TRUE(this->fs.remove("/PLC/PROJECTS/Line 1.fcuplc.json"));
    ASSERT_TRUE(this->fs.remove("/PLC/PROJECTS"));
    EXPECT_EQ(this->fs.status("/PLC/PROJECTS").error(), Error::NotFound);
    EXPECT_TRUE(this->fs.status("/").value().directory);
}

TYPED_TEST(FatTyped, ADirectoryGrowsBeyondOneCluster) {
    ASSERT_TRUE(this->fs.create_directory("/MISSIONS"));
    for (int i = 0; i < 300; ++i) {
        put_text(this->fs, p("/MISSIONS/" + std::to_string(i) + ".msn"), std::to_string(i * i));
    }
    this->remount();
    EXPECT_EQ(list(this->fs, "/MISSIONS").size(), 300u);
    EXPECT_EQ(get_text(this->fs, "/MISSIONS/299.msn"), std::to_string(299 * 299));
}

TYPED_TEST(FatTyped, RenameReplacesAndMoves) {
    put_text(this->fs, "/a.tmp", "new");
    put_text(this->fs, "/a.json", "old");
    ASSERT_TRUE(this->fs.rename("/a.tmp", "/a.json"));
    EXPECT_EQ(get_text(this->fs, "/a.json"), "new");
    EXPECT_EQ(this->fs.status("/a.tmp").error(), Error::NotFound);
    // only the case changes
    ASSERT_TRUE(this->fs.rename("/a.json", "/A.Json"));
    EXPECT_TRUE(list(this->fs, "/").contains("A.Json"));
    // a directory moves with its content; its ".." follows
    ASSERT_TRUE(this->fs.create_directory("/from"));
    ASSERT_TRUE(this->fs.create_directory("/from/sub"));
    put_text(this->fs, "/from/sub/f.txt", "deep");
    ASSERT_TRUE(this->fs.create_directory("/to"));
    ASSERT_TRUE(this->fs.rename("/from/sub", "/to/moved"));
    EXPECT_EQ(get_text(this->fs, "/to/moved/f.txt"), "deep");
    EXPECT_EQ(this->fs.rename("/to", "/to/moved/inside").error(), Error::InvalidArgument);
    ASSERT_TRUE(this->fs.create_directory("/to/moved/deeper"));
    ASSERT_TRUE(this->fs.rename("/to/moved/deeper", "/deeper"));  // to the root: ".." becomes 0
    put_text(this->fs, "/deeper/x", "1");
    this->remount();
    EXPECT_EQ(get_text(this->fs, "/deeper/x"), "1");
    EXPECT_EQ(this->fs.rename("/none", "/x").error(), Error::NotFound);
    EXPECT_EQ(this->fs.rename("/A.Json", "/to").error(), Error::Exists);
}

TYPED_TEST(FatTyped, AppendSeekTruncate) {
    {
        auto f = this->fs.open("/log.txt", OpenMode::write | OpenMode::create | OpenMode::append);
        ASSERT_TRUE(f);
        for (int i = 0; i < 1000; ++i) {
            const std::string line = "line " + std::to_string(i) + "\n";
            ASSERT_EQ(f->write(std::span(line)).value(), line.size());
        }
    }
    const std::string all = get_text(this->fs, "/log.txt");
    EXPECT_TRUE(all.starts_with("line 0\nline 1\n"));
    EXPECT_TRUE(all.ends_with("line 999\n"));
    {
        auto f = this->fs.open("/log.txt", OpenMode::read | OpenMode::write);
        ASSERT_TRUE(f);
        ASSERT_TRUE(f->seek(5));
        ASSERT_EQ(f->write(std::span("X", 1)).value(), 1u);
        ASSERT_TRUE(f->seek(7));
        ASSERT_TRUE(f->truncate());
        EXPECT_EQ(f->size(), 7u);
        EXPECT_EQ(f->seek(8).error(), Error::InvalidArgument);
    }
    EXPECT_EQ(get_text(this->fs, "/log.txt"), "line X\n");
    const auto before = this->fs.space().value().free;
    {
        auto f = this->fs.open("/log.txt", OpenMode::write | OpenMode::truncate);
        ASSERT_TRUE(f);
    }
    EXPECT_EQ(get_text(this->fs, "/log.txt"), "");
    EXPECT_GE(this->fs.space().value().free, before);
}

TYPED_TEST(FatTyped, LargeFilesAlignedAndUnaligned) {
    const auto big = pattern(300'000, 9);
    put_file(this->fs, "/big.bin", big);
    this->remount();
    EXPECT_EQ(get_file(this->fs, "/big.bin"), big);
    // read in odd pieces into an unaligned buffer
    auto f = this->fs.open("/big.bin", OpenMode::read);
    ASSERT_TRUE(f);
    std::vector<std::byte> buffer(big.size() + 1);
    std::size_t at = 0;
    for (std::size_t piece = 1; at < big.size(); piece = piece * 3 % 7919 + 1) {
        auto n = f->read(std::span(buffer.data() + 1 + at, std::min(piece, big.size() - at)));
        ASSERT_TRUE(n);
        at += *n;
    }
    EXPECT_TRUE(std::equal(big.begin(), big.end(), buffer.begin() + 1));
    // overwrite a middle part through an unaligned buffer
    ASSERT_TRUE(f->close());
    auto w = this->fs.open("/big.bin", OpenMode::read | OpenMode::write);
    ASSERT_TRUE(w);
    ASSERT_TRUE(w->seek(1000));
    const auto mid = pattern(5000, 77);
    std::vector<std::byte> odd(mid.size() + 3);
    std::copy(mid.begin(), mid.end(), odd.begin() + 3);
    ASSERT_EQ(w->write(std::span(odd).subspan(3)).value(), mid.size());
    ASSERT_TRUE(w->close());
    auto expect = big;
    std::copy(mid.begin(), mid.end(), expect.begin() + 1000);
    EXPECT_EQ(get_file(this->fs, "/big.bin"), expect);
}

TYPED_TEST(FatTyped, AFullVolumeReportsNoSpaceAndRecovers) {
    const auto space = this->fs.space().value();
    auto f = this->fs.open("/fill.bin", replace);
    ASSERT_TRUE(f);
    const auto chunk = pattern(64 * 1024, 1);
    std::uint64_t written = 0;
    for (;;) {
        auto n = f->write(std::span(chunk));
        if (!n) {
            EXPECT_EQ(n.error(), Error::NoSpace);
            break;
        }
        written += *n;
        if (*n < chunk.size()) {
            continue;
        }
    }
    EXPECT_GT(written, space.free * 9 / 10);
    ASSERT_TRUE(f->close());
    EXPECT_EQ(this->fs.space().value().free, 0u);
    ASSERT_TRUE(this->fs.remove("/fill.bin"));
    EXPECT_EQ(this->fs.space().value().free, space.free);
    this->remount();  // the free count recounted (FAT12/16) or from FSInfo (FAT32)
    EXPECT_EQ(this->fs.space().value().free, space.free);
}

TYPED_TEST(FatTyped, OpenFilesAreProtected) {
    put_text(this->fs, "/f", "x");
    auto w = this->fs.open("/f", OpenMode::write);
    ASSERT_TRUE(w);
    EXPECT_EQ(this->fs.open("/f", OpenMode::read).error(), Error::Busy);
    EXPECT_EQ(this->fs.remove("/f").error(), Error::Busy);
    EXPECT_EQ(this->fs.rename("/f", "/g").error(), Error::Busy);
    ASSERT_TRUE(w->close());
    auto r1 = this->fs.open("/f", OpenMode::read);
    auto r2 = this->fs.open("/f", OpenMode::read);  // readers share
    EXPECT_TRUE(r1 && r2);
    EXPECT_EQ(this->fs.open("/f", OpenMode::write).error(), Error::Busy);
    auto r3 = this->fs.open("/g", replace);
    auto r4 = this->fs.open("/h", replace);
    EXPECT_EQ(this->fs.open("/i", replace).error(), Error::TooManyOpen);
}

TYPED_TEST(FatTyped, HandlesDieWithTheMount) {
    put_text(this->fs, "/f", "x");
    auto f = this->fs.open("/f", OpenMode::read);
    ASSERT_TRUE(f);
    this->remount();
    std::array<std::byte, 4> b{};
    EXPECT_EQ(f->read(std::span(b)).error(), Error::NotMounted);
    EXPECT_TRUE(f->close());
}

// ---- volume-level ----------------------------------------------------------------------------------

TEST(Fat, FixedRootDirectoryFillsUp) {
    RamDisk disk(2048);
    Fs fs(disk);
    ASSERT_TRUE(fs.format({.partitioning = fat::Partitioning::none}));
    ASSERT_TRUE(fs.mount());
    int created = 0;
    for (; created < 600; ++created) {
        auto f = fs.open(p("/" + std::to_string(created)), OpenMode::write | OpenMode::create);
        if (!f) {
            EXPECT_EQ(f.error(), Error::NoSpace);
            break;
        }
    }
    EXPECT_EQ(created, 512);  // FAT12/16's fixed root: 512 entries
}

TEST(Fat, PartitionTableAndLabel) {
    RamDisk disk(140'000);  // > 64 MB: partitioned by default
    Fs fs(disk);
    ASSERT_TRUE(fs.format({.label = "FCU"}));
    ASSERT_TRUE(fs.mount());
    EXPECT_EQ(fs.volume_start(), 8192u);
    EXPECT_EQ(std::to_integer<int>(disk.data[446 + 4]), 0x06);  // FAT16
    put_text(fs, "/x.txt", "y");
    ASSERT_TRUE(fs.unmount());
    ASSERT_TRUE(fs.mount());
    EXPECT_EQ(get_text(fs, "/x.txt"), "y");
    EXPECT_EQ(list(fs, "/").size(), 1u);  // the label entry is no file
}

TEST(Fat, CardPulledOut) {
    RamDisk disk(2048);
    Fs fs(disk);
    ASSERT_TRUE(fs.format());
    ASSERT_TRUE(fs.mount());
    put_text(fs, "/a", "1");
    disk.present = false;
    if (auto f = fs.open("/b", replace)) {  // the directory sector may come from the cache (write-back)
        EXPECT_EQ(f->close().error(), Error::NoMedia);  // the write-back finds the card gone
        EXPECT_EQ(fs.unmount().error(), Error::NoMedia);  // still dirty, unmounted anyway
    } else {
        EXPECT_EQ(f.error(), Error::NoMedia);
        (void)fs.unmount();
    }
    EXPECT_FALSE(fs.mounted());
    EXPECT_EQ(fs.mount().error(), Error::NoMedia);
    disk.present = true;
    ASSERT_TRUE(fs.mount());
    EXPECT_EQ(get_text(fs, "/a"), "1");
}

TEST(Fat, NoFileSystemIsCorrupt) {
    RamDisk disk(2048);
    Fs fs(disk);
    EXPECT_EQ(fs.mount().error(), Error::Corrupt);
    EXPECT_EQ(fs.open("/x", OpenMode::read).error(), Error::NotMounted);
}

TEST(Fat, MultiSectorTransfersForContiguousClusters) {
    RamDisk disk(65'536);
    Fs fs(disk);
    ASSERT_TRUE(fs.format({.type = fat::FatType::Fat16, .sectors_per_cluster = 4, .partitioning = fat::Partitioning::none}));
    ASSERT_TRUE(fs.mount());
    const auto big = pattern(256 * 1024, 5);
    put_file(fs, "/b", big);
    ASSERT_TRUE(fs.unmount());
    ASSERT_TRUE(fs.mount());
    auto f = fs.open("/b", OpenMode::read);
    ASSERT_TRUE(f);
    std::vector<std::byte> in(big.size());
    const int reads_before = disk.reads;
    ASSERT_EQ(f->read(std::span(in)).value(), big.size());
    EXPECT_EQ(in, big);
    // 512 sectors in contiguous clusters: one command for the data, a few for the FAT
    EXPECT_LT(disk.reads - reads_before, 8);
}

/// Every single command of a series of file operations fails once, or from then on: the operation says
/// so (nothing is lost silently), nothing hangs, and files the series does not touch stay intact.
TYPED_TEST(FatTyped, EveryFailingCommandIsReported) {
    const auto keep = pattern(3'000, 9);
    const auto big = pattern(6'000, 4);
    for (int i = 0; i < 20; ++i) {  // fills the first directory sector: names cross into the next
        put_text(this->fs, p("/dir entry with a long name " + std::to_string(i)), "x");
    }
    ASSERT_TRUE(this->fs.create_directory("/sub"));
    put_file(this->fs, "/sub/keep.bin", keep);
    put_file(this->fs, "/old.bin", big);
    ASSERT_TRUE(this->fs.unmount());
    // only the first 512 KB are ever used: the copies of the volume stay small
    const std::size_t used = std::min<std::size_t>(this->disk.data.size(), 2048 * 512);
    const std::vector<std::byte> image(this->disk.data.begin(), this->disk.data.begin() + static_cast<std::ptrdiff_t>(used));

    // true: every step reported success
    const auto series = [&]() -> bool {
        bool ok = this->fs.mount().has_value();
        ok = ok && this->fs.space().has_value();
        const auto step = [&](auto&& r) { ok = static_cast<bool>(r) && ok; };
        step(this->fs.create_directory("/a new directory"));
        if (auto f = this->fs.open("/a new directory/file.bin", replace)) {
            step(f->write(std::span<const std::byte>(big)));
            step(f->sync());
            step(f->seek(100));
            step(f->truncate());
            step(f->close());
        } else {
            ok = false;
        }
        if (auto f = this->fs.open("/old.bin", OpenMode::read)) {
            std::vector<std::byte> in(big.size());
            const auto n = f->read(std::span(in));
            step(n);
            if (n && *n == in.size()) {
                EXPECT_EQ(in, big);  // a read that reports success has the right data
            }
            step(f->close());
        } else {
            ok = false;
        }
        step(this->fs.rename("/a new directory", "/sub/moved"));
        step(this->fs.rename("/old.bin", "/dir entry with a long name 3"));
        step(this->fs.remove("/dir entry with a long name 7"));
        step(this->fs.status("/sub/keep.bin"));
        step(this->fs.unmount());
        return ok;
    };
    for (const bool stays : {false, true}) {
        int silent = 0;
        int at = 0;
        for (;; ++at) {
            ASSERT_LT(at, 2'000);
            std::ranges::copy(image, this->disk.data.begin());
            this->disk.stays = stays;
            this->disk.fail_at = at;
            this->disk.failed = 0;
            const bool ok = series();
            const bool reached = this->disk.failed != 0;
            this->disk.fail_at = -1;
            (void)this->fs.unmount();
            if (!reached) {
                EXPECT_TRUE(ok);
                break;  // the series needs no more commands than this
            }
            silent += ok;
            ASSERT_TRUE(this->fs.mount()) << "command " << at;
            EXPECT_EQ(get_file(this->fs, "/sub/keep.bin"), keep) << "command " << at;
            ASSERT_TRUE(this->fs.unmount());
        }
        EXPECT_GT(at, 30);
        EXPECT_EQ(silent, 0) << "stays " << stays;
    }
}

TEST(Fat, ErrorsHaveADescription) {
    for (const Error e : {Error::NotFound, Error::Exists, Error::NotEmpty, Error::NotADirectory, Error::IsADirectory, Error::NoSpace,
                          Error::TooManyOpen, Error::Busy, Error::ReadOnly, Error::InvalidName, Error::InvalidArgument,
                          Error::NoMedia, Error::Io, Error::Corrupt, Error::Unsupported, Error::NotMounted}) {
        EXPECT_NE(describe(e), "?") << static_cast<int>(e);
    }
}

TEST(Fat, WithoutAMountEverythingSaysSo) {
    RamDisk disk(2048);
    Fs fs(disk);
    EXPECT_EQ(fs.space().error(), Error::NotMounted);
    EXPECT_EQ(fs.status("/a").error(), Error::NotMounted);
    EXPECT_EQ(fs.create_directory("/a").error(), Error::NotMounted);
    EXPECT_EQ(fs.remove("/a").error(), Error::NotMounted);
    EXPECT_EQ(fs.rename("/a", "/b").error(), Error::NotMounted);
    EXPECT_EQ(fs.open_directory("/").error(), Error::NotMounted);
}

/// Random bytes, and a valid volume with random sectors overwritten: mount and walk must fail
/// cleanly or succeed - never touch memory out of bounds (ASan, linux-asan preset) or hang.
TEST(Fat, HostileMediaFailCleanly) {
    std::mt19937 rng(1234);
    for (int round = 0; round < 200; ++round) {
        RamDisk disk(2048);
        Fs fs(disk);
        ASSERT_TRUE(fs.format());
        ASSERT_TRUE(fs.mount());
        ASSERT_TRUE(fs.create_directory("/d"));
        put_text(fs, "/d/some long name.txt", "content");
        put_file(fs, "/big", pattern(30'000, 2));
        ASSERT_TRUE(fs.unmount());
        for (int k = 0; k < 4; ++k) {
            const std::size_t sector = rng() % 80;  // boot, FATs, root, first data
            for (std::size_t b = 0; b < 512; ++b) {
                if (rng() % 3 == 0) {
                    disk.data[sector * 512 + b] = static_cast<std::byte>(rng());
                }
            }
        }
        if (!fs.mount()) {
            continue;
        }
        for (const char* path : {"/d", "/"}) {
            if (auto d = fs.open_directory(Path::parse(path).value())) {
                for (int n = 0; n < 1000; ++n) {
                    auto e = d->next();
                    if (!e || !*e) {
                        break;
                    }
                }
            }
        }
        if (auto f = fs.open("/big", OpenMode::read)) {
            std::vector<std::byte> b(64 * 1024);
            (void)f->read(std::span(b));
        }
        (void)fs.space();
        (void)fs.remove("/big");
        if (auto f = fs.open("/new", replace)) {
            (void)f->write(std::span("x", 1));
        }
        (void)fs.unmount();
    }
    SUCCEED();
}

}  // namespace
