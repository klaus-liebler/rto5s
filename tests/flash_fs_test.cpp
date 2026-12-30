// SPDX-License-Identifier: MIT
//
// rtos::fs::FlashFs on a simulated NOR flash (nor_flash.hpp: erase to 0xFF, each program unit
// programmed once, power that fails after a number of operations): files and directories across
// a remount, commit at sync/close, atomic rename, the ring's wear levelling, a full volume, a
// power loss at every single flash operation of a rewrite, a rename and a cleaning, and random
// operations against a model.
#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <vector>

#include "nor_flash.hpp"
#include "rtos/fs/flash_fs.hpp"

namespace {

using rtos::fs::Error;
using rtos::fs::FlashFs;
using rtos::fs::FlashFsConfig;
using rtos::fs::OpenMode;
using rtos::fs::Path;

/// The STM32H5's flash: 8 KB sectors, quad-words.
using H5 = test::Nor<8192, 16, 16>;
/// A small one, so that the ring turns (and the cleaner runs) after a few kilobytes.
using Small = test::Nor<2048, 8, 16>;
/// The STM32H7's flash words (32 bytes), with small blocks to keep the test fast.
using H7 = test::Nor<4096, 8, 32>;
/// The ESP32-S3's SPI flash as spi_flash::Region gives it: 4 KB sectors, 4-byte program unit.
using Esp32s3 = test::Nor<4096, 16, 4>;

constexpr FlashFsConfig small_config{.chunk_bytes = 256, .max_entries = 16, .max_chunks = 64, .max_open_files = 3};

template <class Fs>
bool write_file(Fs& fs, const Path& path, const std::string& content) {
    auto f = fs.open(path, rtos::fs::replace);
    if (!f) {
        return false;
    }
    auto n = f->write(std::span(content));
    return n && *n == content.size() && f->close();
}

template <class Fs>
std::optional<std::string> read_file(Fs& fs, const Path& path) {
    auto f = fs.open(path, OpenMode::read);
    if (!f) {
        return std::nullopt;
    }
    std::string s(f->size(), '\0');
    auto n = f->read(std::span(s));
    if (!n || *n != s.size()) {
        return std::nullopt;
    }
    return s;
}

std::string pattern(std::size_t n, unsigned seed) {
    std::string s(n, '\0');
    std::mt19937 rng(seed);
    for (char& c : s) {
        c = static_cast<char>('a' + rng() % 26);
    }
    return s;
}

Path P(const std::string& s) { return *Path::parse(s); }

// ---- basics ----------------------------------------------------------------------------------------

TEST(FlashFs, Esp32s3SectorsAndWords) {
    Esp32s3 flash;
    FlashFs<Esp32s3> fs{flash};
    ASSERT_TRUE(fs.format());
    ASSERT_TRUE(fs.mount());
    const std::string text = pattern(300, 4);
    ASSERT_TRUE(write_file(fs, "/hello.txt", text));
    ASSERT_TRUE(fs.unmount());
    ASSERT_TRUE(fs.mount());
    EXPECT_EQ(read_file(fs, "/hello.txt"), std::optional<std::string>(text));
}

TEST(FlashFs, FilesAndDirectoriesAcrossRemount) {
    H5 flash;
    FlashFs<H5> fs{flash};
    EXPECT_EQ(fs.mount().error(), Error::Corrupt);  // erased flash: no volume
    ASSERT_TRUE(fs.format());
    ASSERT_TRUE(fs.mount());
    ASSERT_TRUE(fs.create_directory("/missions"));
    ASSERT_TRUE(fs.create_directory("/missions/old"));
    const std::string big = pattern(5000, 1);  // ten chunks, the last one partial
    ASSERT_TRUE(write_file(fs, "/missions/1.msn", "pick and place"));
    ASSERT_TRUE(write_file(fs, "/missions/old/2.msn", big));
    ASSERT_TRUE(write_file(fs, "/settings.bin", ""));
    ASSERT_TRUE(fs.unmount());

    FlashFs<H5> again{flash};
    ASSERT_TRUE(again.mount());
    EXPECT_EQ(read_file(again, "/missions/1.msn"), std::optional<std::string>("pick and place"));
    EXPECT_EQ(read_file(again, "/missions/old/2.msn"), std::optional<std::string>(big));
    EXPECT_EQ(read_file(again, "/settings.bin"), std::optional<std::string>(""));
    auto st = again.status("/missions/old/2.msn");
    ASSERT_TRUE(st);
    EXPECT_EQ(st->size, 5000u);
    EXPECT_FALSE(st->directory);
    EXPECT_EQ(st->name(), "2.msn");
    EXPECT_TRUE(again.status("/missions")->directory);

    std::vector<std::string> names;
    auto d = again.open_directory("/missions");
    ASSERT_TRUE(d);
    while (auto e = d->next()) {
        if (!*e) {
            break;
        }
        names.emplace_back((*e)->name());
    }
    std::ranges::sort(names);
    EXPECT_EQ(names, (std::vector<std::string>{"1.msn", "old"}));
    EXPECT_EQ(flash.double_programs, 0);
}

TEST(FlashFs, Errors) {
    H5 flash;
    FlashFs<H5> fs{flash};
    ASSERT_TRUE(fs.format());
    ASSERT_TRUE(fs.mount());
    EXPECT_EQ(fs.format().error(), Error::Busy);
    EXPECT_EQ(fs.open("/a", OpenMode::read).error(), Error::NotFound);
    EXPECT_EQ(fs.open("/a", OpenMode::read | OpenMode::create).error(), Error::InvalidArgument);
    ASSERT_TRUE(fs.create_directory("/d"));
    EXPECT_EQ(fs.create_directory("/d").error(), Error::Exists);
    EXPECT_EQ(fs.open("/d", OpenMode::read).error(), Error::IsADirectory);
    ASSERT_TRUE(write_file(fs, "/d/f", "x"));
    EXPECT_EQ(fs.open("/d/f/g", rtos::fs::replace).error(), Error::NotADirectory);
    EXPECT_EQ(fs.open("/x/f", rtos::fs::replace).error(), Error::NotFound);
    EXPECT_EQ(fs.open_directory("/d/f").error(), Error::NotADirectory);
    EXPECT_EQ(fs.remove("/d").error(), Error::NotEmpty);
    EXPECT_EQ(fs.remove("/").error(), Error::InvalidArgument);
    EXPECT_EQ(fs.open("/d/f", rtos::fs::replace | OpenMode::exclusive).error(), Error::Exists);
    {
        auto w = fs.open("/d/f", OpenMode::write);
        ASSERT_TRUE(w);
        EXPECT_EQ(fs.open("/d/f", OpenMode::read).error(), Error::Busy);
        EXPECT_EQ(fs.remove("/d/f").error(), Error::Busy);
        EXPECT_EQ(fs.rename("/d/f", "/g").error(), Error::Busy);
        EXPECT_EQ(w->seek(2).error(), Error::InvalidArgument);
    }
    auto r1 = fs.open("/d/f", OpenMode::read);
    auto r2 = fs.open("/d/f", OpenMode::read);  // readers share
    EXPECT_TRUE(r1 && r2);
    EXPECT_EQ(fs.open("/d/f", OpenMode::write).error(), Error::Busy);
    EXPECT_EQ(fs.rename("/d", "/d/e").error(), Error::InvalidArgument);  // into itself
    ASSERT_TRUE(fs.create_directory("/e"));
    EXPECT_EQ(fs.rename("/e", "/d").error(), Error::Exists);
    ASSERT_TRUE(fs.unmount());
    std::string one(1, ' ');
    EXPECT_EQ(r1->read(std::span(one)).error(), Error::NotMounted);
    EXPECT_EQ(fs.status("/d").error(), Error::NotMounted);
}

TEST(FlashFs, SeekTruncateAppendAgainstAModel) {
    H5 flash;
    FlashFs<H5> fs{flash};
    ASSERT_TRUE(fs.format());
    ASSERT_TRUE(fs.mount());
    std::string model;
    std::mt19937 rng(7);
    auto f = fs.open("/log", OpenMode::read | OpenMode::write | OpenMode::create);
    ASSERT_TRUE(f);
    for (int step = 0; step < 400; ++step) {
        const unsigned op = rng() % 10;
        if (op < 5) {  // write somewhere up to the end
            const std::uint32_t at = model.empty() ? 0 : rng() % (model.size() + 1);
            const std::string s = pattern(rng() % 1300, step);
            ASSERT_TRUE(f->seek(at));
            ASSERT_EQ(f->write(std::span(s)).value_or(0), s.size());
            model.resize(std::max(model.size(), at + s.size()));
            model.replace(at, s.size(), s);
        } else if (op < 6) {
            const std::uint32_t at = model.empty() ? 0 : rng() % (model.size() + 1);
            ASSERT_TRUE(f->seek(at));
            ASSERT_TRUE(f->truncate());
            model.resize(at);
        } else if (op < 8) {  // read a piece
            const std::uint32_t at = model.empty() ? 0 : rng() % (model.size() + 1);
            std::string s(rng() % 1500, '\0');
            ASSERT_TRUE(f->seek(at));
            auto n = f->read(std::span(s));
            ASSERT_TRUE(n);
            s.resize(*n);
            ASSERT_EQ(s, model.substr(at, s.size()));
        } else if (op < 9) {
            ASSERT_TRUE(f->sync());
        } else {  // reopen, sometimes appending
            ASSERT_TRUE(f->close());
            EXPECT_EQ(read_file(fs, "/log"), std::optional<std::string>(model));
            {
                auto a = fs.open("/log", OpenMode::write | OpenMode::append);
                ASSERT_TRUE(a);
                const std::string s = pattern(rng() % 700, step + 1000);
                ASSERT_TRUE(a->seek(0));  // append writes at the end all the same
                ASSERT_EQ(a->write(std::span(s)).value_or(0), s.size());
                model += s;
            }
            f = fs.open("/log", OpenMode::read | OpenMode::write);
            ASSERT_TRUE(f);
        }
        ASSERT_EQ(f->size(), model.size()) << "step " << step << " op " << op << " " << f->size() << " vs " << model.size();
    }
    ASSERT_TRUE(f->close());
    ASSERT_TRUE(fs.unmount());
    FlashFs<H5> again{flash};
    ASSERT_TRUE(again.mount());
    EXPECT_EQ(read_file(again, "/log"), std::optional<std::string>(model));
    EXPECT_EQ(flash.double_programs, 0);
}

// ---- commit and atomicity ----------------------------------------------------------------------------

TEST(FlashFs, ChangesBecomeVisibleAtTheCommit) {
    H5 flash;
    {
        FlashFs<H5> fs{flash};
        ASSERT_TRUE(fs.format());
        ASSERT_TRUE(fs.mount());
        ASSERT_TRUE(write_file(fs, "/f", pattern(3000, 1)));
        auto f = fs.open("/f", OpenMode::write);
        ASSERT_TRUE(f);
        const std::string s = pattern(3000, 2);
        ASSERT_TRUE(f->write(std::span(s)));  // staged on the flash, not committed
        ASSERT_TRUE(f->seek(100));
        ASSERT_TRUE(f->truncate());
        flash.ops_left = 0;  // the power fails: the handle's close() reaches nothing
    }
    flash.ops_left = -1;
    {
        FlashFs<H5> fs{flash};
        ASSERT_TRUE(fs.mount());
        EXPECT_EQ(read_file(fs, "/f"), std::optional<std::string>(pattern(3000, 1)));
        auto f = fs.open("/f", OpenMode::write | OpenMode::truncate);
        ASSERT_TRUE(f);
        const std::string s = pattern(2000, 3);
        ASSERT_TRUE(f->write(std::span(s)));
        ASSERT_TRUE(fs.sync());
        const std::string t = pattern(2500, 4);
        ASSERT_TRUE(f->seek(0));
        ASSERT_TRUE(f->write(std::span(t)));
        flash.ops_left = 0;
    }
    flash.ops_left = -1;
    FlashFs<H5> fs{flash};
    ASSERT_TRUE(fs.mount());
    EXPECT_EQ(read_file(fs, "/f"), std::optional<std::string>(pattern(2000, 3)));
}

// Regression: staged chunks of a session cut off by a power loss must never be committed by a
// later session of the same file that does not rewrite them. The combination: the staged record
// stays in the log, the next session's commit is a Node record with the commit flag - which
// promotes every staged chunk of the file the scan has seen. The Epoch record written before the
// first record after the mount separates them.
TEST(FlashFs, AnInterruptedSessionNeverComesBack) {
    H5 flash;
    const std::string old = pattern(2048, 1);
    {
        FlashFs<H5> fs{flash};
        ASSERT_TRUE(fs.format());
        ASSERT_TRUE(fs.mount());
        ASSERT_TRUE(write_file(fs, "/f", old));
        auto f = fs.open("/f", OpenMode::write);
        ASSERT_TRUE(f);
        ASSERT_TRUE(f->seek(1536));
        const std::string x(600, 'X');
        const std::string y(1, 'Y');
        ASSERT_TRUE(f->write(std::span(x)));  // chunk 3 staged, chunk 4 buffered
        ASSERT_TRUE(f->seek(0));
        ASSERT_TRUE(f->write(std::span(y)));  // chunk 4 staged too
        flash.ops_left = 0;                                     // power loss
    }
    flash.ops_left = -1;
    for (int round = 0; round < 2; ++round) {
        FlashFs<H5> fs{flash};
        ASSERT_TRUE(fs.mount());
        ASSERT_EQ(read_file(fs, "/f"), std::optional<std::string>(old));
        auto f = fs.open("/f", OpenMode::write);  // a new session that changes only chunk 0
        ASSERT_TRUE(f);
        const std::string same = old.substr(0, 10);
        ASSERT_TRUE(f->write(std::span(same)));
        ASSERT_TRUE(f->close());
        ASSERT_TRUE(fs.unmount());
    }
    FlashFs<H5> fs{flash};
    ASSERT_TRUE(fs.mount());
    EXPECT_EQ(read_file(fs, "/f"), std::optional<std::string>(old));
}

TEST(FlashFs, RenameReplacesAndKeepsTheTimeStamp) {
    struct Fixed {
        static rtos::fs::DateTime now() noexcept { return {.year = 2026, .month = 12, .day = 8, .hour = 9, .minute = 30, .second = 12}; }
    };
    H5 flash;
    FlashFs<H5, FlashFsConfig{}, Fixed> fs{flash};
    ASSERT_TRUE(fs.format());
    ASSERT_TRUE(fs.mount());
    ASSERT_TRUE(write_file(fs, "/project.json", "old"));
    ASSERT_TRUE(fs.create_directory("/tmp"));
    ASSERT_TRUE(write_file(fs, "/tmp/project.json", "new"));
    ASSERT_TRUE(fs.rename("/tmp/project.json", "/project.json"));
    EXPECT_EQ(fs.status("/tmp/project.json").error(), Error::NotFound);
    EXPECT_EQ(read_file(fs, "/project.json"), std::optional<std::string>("new"));
    EXPECT_EQ(fs.status("/project.json")->modified, Fixed::now());
    ASSERT_TRUE(fs.rename("/tmp", "/archive"));
    ASSERT_TRUE(fs.rename("/project.json", "/archive/p.json"));
    ASSERT_TRUE(fs.unmount());
    FlashFs<H5, FlashFsConfig{}, Fixed> again{flash};
    ASSERT_TRUE(again.mount());
    EXPECT_EQ(read_file(again, "/archive/p.json"), std::optional<std::string>("new"));
    EXPECT_EQ(again.status("/project.json").error(), Error::NotFound);
    EXPECT_EQ(again.status("/tmp").error(), Error::NotFound);
}

// ---- the ring -----------------------------------------------------------------------------------

// Regression: a rename over an existing file stores the replaced id in its Node record. The
// combination: the id is free again and taken by a new file in a later block, and the cleaner
// copies the renamed file's Node record - which puts it after the new file's records. A mount that
// applied the copy's "replaced" lost the new file. Copies keep neither "replaced" nor "commit".
TEST(FlashFs, ACopiedRenameDoesNotReplaceTheIdsNextFile) {
    Small flash;
    FlashFs<Small, small_config> fs{flash};
    ASSERT_TRUE(fs.format());
    ASSERT_TRUE(fs.mount());
    ASSERT_TRUE(write_file(fs, "/old", "replaced"));        // id 1
    ASSERT_TRUE(write_file(fs, "/new", "renamed"));         // id 2
    ASSERT_TRUE(write_file(fs, "/pad", "-"));               // id 3
    ASSERT_TRUE(fs.rename("/new", "/old"));                 // id 2's record: replaced = 1
    ASSERT_TRUE(write_file(fs, "/pad", pattern(1700, 1)));  // the rest of the block
    ASSERT_TRUE(write_file(fs, "/e", "id 1 again"));        // id 1 again, in the next block
    ASSERT_EQ(fs.status("/e")->size, 10u);
    for (int i = 0; i < 40; ++i) {                        // the ring turns: id 2's record is copied
        ASSERT_TRUE(write_file(fs, "/x", pattern(300, i)));
        FlashFs<Small, small_config> probe{flash};
        ASSERT_TRUE(probe.mount());
        ASSERT_EQ(read_file(probe, "/e"), std::optional<std::string>("id 1 again")) << "round " << i;
        ASSERT_EQ(read_file(probe, "/old"), std::optional<std::string>("renamed"));
    }
}

TEST(FlashFs, WearLevellingByTheRing) {
    Small flash;
    FlashFs<Small, small_config> fs{flash};
    ASSERT_TRUE(fs.format());
    ASSERT_TRUE(fs.mount());
    ASSERT_TRUE(write_file(fs, "/static", pattern(1500, 9)));  // data that never changes moves too
    for (int i = 0; i < 2000; ++i) {
        ASSERT_TRUE(write_file(fs, "/counter", std::to_string(i)));
    }
    EXPECT_EQ(read_file(fs, "/counter"), std::optional<std::string>("1999"));
    EXPECT_EQ(read_file(fs, "/static"), std::optional<std::string>(pattern(1500, 9)));
    const auto [lo, hi] = std::ranges::minmax(flash.erases);
    EXPECT_GT(lo, 5) << lo;
    EXPECT_LE(hi - lo, 1);  // every block in turn
    EXPECT_EQ(flash.double_programs, 0);
    ASSERT_TRUE(fs.unmount());
    FlashFs<Small, small_config> again{flash};
    ASSERT_TRUE(again.mount());
    EXPECT_EQ(read_file(again, "/static"), std::optional<std::string>(pattern(1500, 9)));
}

TEST(FlashFs, AFullVolume) {
    Small flash;
    FlashFs<Small, small_config> fs{flash};
    ASSERT_TRUE(fs.format());
    ASSERT_TRUE(fs.mount());
    const auto empty = fs.space();
    ASSERT_TRUE(empty);
    EXPECT_GT(empty->capacity, 4000u);
    EXPECT_EQ(empty->free, empty->capacity);
    int files = 0;
    for (;; ++files) {
        auto f = fs.open(P("/f" + std::to_string(files)), rtos::fs::replace);
        if (!f) {
            EXPECT_EQ(f.error(), Error::NoSpace);
            break;
        }
        const std::string s = pattern(600, files);
        auto n = f->write(std::span(s));
        auto c = f->close();
        if (!n || !c) {
            EXPECT_EQ((!n ? n.error() : c.error()), Error::NoSpace);
            break;
        }
    }
    EXPECT_GE(files, 5);
    const std::uint64_t used = fs.space()->free;
    // everything committed is still there, after a remount too, and the space adds up the same
    ASSERT_TRUE(fs.unmount());
    FlashFs<Small, small_config> again{flash};
    ASSERT_TRUE(again.mount());
    EXPECT_EQ(again.space()->free, used);
    for (int i = 0; i < files; ++i) {
        EXPECT_EQ(read_file(again, P("/f" + std::to_string(i))), std::optional<std::string>(pattern(600, i)));
    }
    // removing makes room again, also when full
    for (int i = 0; i < files; i += 2) {
        ASSERT_TRUE(again.remove(P("/f" + std::to_string(i))));
    }
    for (int round = 0; round < 50; ++round) {
        ASSERT_TRUE(write_file(again, "/f0", pattern(600, round)));
    }
    EXPECT_EQ(read_file(again, "/f1"), std::optional<std::string>(pattern(600, 1)));
    EXPECT_EQ(flash.double_programs, 0);
}

// ---- power loss ------------------------------------------------------------------------------------

/// Runs `change` with the power failing after `ops` flash operations, mounts again with power and
/// hands the volume to `check`. Returns false once `change` ran to the end.
template <class Flash, FlashFsConfig Config, class Setup, class Change, class Check>
bool cut_after(long ops, Setup setup, Change change, Check check) {
    Flash flash;
    {
        FlashFs<Flash, Config> fs{flash};
        EXPECT_TRUE(fs.format() && fs.mount());
        setup(fs);
        EXPECT_TRUE(fs.unmount());
    }
    flash.ops_left = ops;
    bool completed = false;
    {
        FlashFs<Flash, Config> fs{flash};
        if (fs.mount()) {
            completed = change(fs);
        }
        flash.ops_left = 0;  // whatever the destructors would still write: the power is gone
    }
    flash.ops_left = -1;
    FlashFs<Flash, Config> fs{flash};
    if (!fs.mount()) {
        EXPECT_TRUE(false) << "no mount after a cut after " << ops;
        return false;
    }
    check(fs, completed);
    // the volume goes on working, across another mount with the same space
    EXPECT_TRUE(write_file(fs, "/after", pattern(700, 5)));
    const auto free = fs.space()->free;
    EXPECT_TRUE(fs.unmount());
    FlashFs<Flash, Config> again{flash};
    EXPECT_TRUE(again.mount());
    EXPECT_EQ(read_file(again, "/after"), std::optional<std::string>(pattern(700, 5)));
    EXPECT_EQ(again.space()->free, free) << "cut " << ops << ": " << again.space()->free << " vs " << free;
    EXPECT_EQ(flash.double_programs, 0);
    return !completed;
}

TEST(FlashFs, PowerLossDuringARewrite) {
    const std::string old = pattern(1800, 1);
    const std::string next = pattern(2100, 2);
    long cut = 0;
    while (cut_after<H5, FlashFsConfig{}>(
        cut, [&](auto& fs) { ASSERT_TRUE(write_file(fs, "/mission", old)); },
        [&](auto& fs) { return write_file(fs, "/mission", next); },
        [&](auto& fs, bool completed) {
            const auto now = read_file(fs, "/mission");
            ASSERT_TRUE(now);
            EXPECT_TRUE(*now == old || *now == next) << "cut after " << cut;
            if (completed) {
                EXPECT_EQ(*now, next);
            }
        })) {
        ++cut;
    }
    EXPECT_GT(cut, 10);
}

TEST(FlashFs, PowerLossDuringRenameAndRemove) {
    long cut = 0;
    while (cut_after<H5, FlashFsConfig{}>(
        cut,
        [&](auto& fs) {
            ASSERT_TRUE(write_file(fs, "/a", "A"));
            ASSERT_TRUE(write_file(fs, "/b", "B"));
            ASSERT_TRUE(fs.create_directory("/d"));
        },
        [&](auto& fs) { return fs.rename("/a", "/b") && fs.remove("/d") && fs.rename("/b", "/c"); },
        [&](auto& fs, bool) {
            const auto a = read_file(fs, "/a");
            const auto b = read_file(fs, "/b");
            const auto c = read_file(fs, "/c");
            const bool d = fs.status("/d").has_value();
            const bool before = a == std::optional<std::string>("A") && b == std::optional<std::string>("B") && !c && d;
            const bool renamed = !a && b == std::optional<std::string>("A") && !c && d;
            const bool removed = !a && b == std::optional<std::string>("A") && !c && !d;
            const bool after = !a && !b && c == std::optional<std::string>("A") && !d;
            EXPECT_TRUE(before || renamed || removed || after) << "cut after " << cut;
        })) {
        ++cut;
    }
}

TEST(FlashFs, PowerLossWhileTheCleanerWorks) {
    // a small volume nearly full of files that stay, then rewrites: every rewrite cleans
    std::map<std::string, std::string> stay;
    for (int i = 0; i < 4; ++i) {
        stay["/s" + std::to_string(i)] = pattern(700, 100 + i);
    }
    long cut = 0;
    int cleanings = 0;
    while (cut_after<Small, small_config>(
        cut,
        [&](auto& fs) {
            for (const auto& [name, content] : stay) {
                ASSERT_TRUE(write_file(fs, P(name), content));
            }
            for (int i = 0; i < 12; ++i) {
                ASSERT_TRUE(write_file(fs, "/x", pattern(900, i)));
            }
        },
        [&](auto& fs) {
            for (int i = 12; i < 18; ++i) {
                if (!write_file(fs, "/x", pattern(900, i))) {
                    return false;
                }
            }
            return true;
        },
        [&](auto& fs, bool completed) {
            for (const auto& [name, content] : stay) {
                EXPECT_EQ(read_file(fs, P(name)), std::optional<std::string>(content)) << "cut after " << cut;
            }
            const auto x = read_file(fs, "/x");
            ASSERT_TRUE(x);
            bool known = false;
            for (int i = 11; i < 18; ++i) {
                known = known || *x == pattern(900, i);
            }
            EXPECT_TRUE(known) << "cut after " << cut;
            if (completed) {
                EXPECT_EQ(*x, pattern(900, 17));
            }
        })) {
        ++cut;
        ++cleanings;
    }
    EXPECT_GT(cleanings, 50);
}

// Regression: power losses again and again while the cleaner copies a tail. The combination:
// each cut-off cleaning has started a block of the reserve, the mount finds the tail not retired,
// and the writes that follow fit into the head - they used up what the next cleaning needed, until
// one started a block over the tail. After a mount the cleaner now gets its reserve back first, and
// the head never moves onto the tail.
TEST(FlashFs, PowerLossesInARowWhileCleaning) {
    Small flash;
    std::map<std::string, std::string> files;
    {
        FlashFs<Small, small_config> fs{flash};
        ASSERT_TRUE(fs.format());
        ASSERT_TRUE(fs.mount());
        for (int i = 0; i < 5; ++i) {
            files["/f" + std::to_string(i)] = pattern(900, i);
            ASSERT_TRUE(write_file(fs, P("/f" + std::to_string(i)), files["/f" + std::to_string(i)]));
        }
    }
    std::mt19937 rng(3);
    for (int round = 0; round < 200; ++round) {
        const std::string name = "/f" + std::to_string(rng() % 5);
        const std::string next = pattern(900, 100 + round);
        flash.ops_left = static_cast<long>(rng() % 8);
        {
            FlashFs<Small, small_config> fs{flash};
            if (fs.mount() && write_file(fs, P(name), next)) {
                files[name] = next;
            }
            flash.ops_left = 0;
        }
        flash.ops_left = -1;
        FlashFs<Small, small_config> fs{flash};
        ASSERT_TRUE(fs.mount()) << "round " << round;
        for (auto& [n, content] : files) {
            const auto now = read_file(fs, P(n));
            if (n == name && now == std::optional<std::string>(next)) {
                content = next;  // the commit made it before the power failed
            }
            ASSERT_EQ(now, std::optional<std::string>(content)) << "round " << round << " " << n;
        }
        const std::string small = pattern(100, round);
        ASSERT_TRUE(write_file(fs, "/small", small));
    }
    EXPECT_EQ(flash.double_programs, 0);
}

// ---- a failing flash operation -----------------------------------------------------------------------

/// One read, or one erase or program operation, fails in the middle of a series of changes, and the
/// flash works again afterwards: the call that met it reports it, what reads back is right, and the
/// volume keeps its files.
template <class Flash, FlashFsConfig Config>
void every_fault(long Flash::* countdown) {
    const std::string keep = pattern(900, 1), old = pattern(700, 2), next = pattern(1100, 3);
    long at = 0;
    for (;; ++at) {
        ASSERT_LT(at, 5'000);
        Flash flash;
        {
            FlashFs<Flash, Config> fs{flash};
            ASSERT_TRUE(fs.format() && fs.mount());
            ASSERT_TRUE(fs.create_directory("/d"));
            ASSERT_TRUE(write_file(fs, "/d/keep", keep));
            for (int i = 0; i < 8; ++i) {  // the ring has turned: the cleaner has work
                ASSERT_TRUE(write_file(fs, "/x", old));
            }
            ASSERT_TRUE(fs.unmount());
        }
        flash.*countdown = at;
        bool ok = false, wrote = false, renamed = false;
        {
            FlashFs<Flash, Config> fs{flash};
            ok = fs.mount().has_value();
            if (ok) {
                wrote = write_file(fs, "/x", next);
                ok = wrote;
                const auto x = read_file(fs, "/x");
                ok = ok && x;
                if (x) {
                    // a short write whose handle then closes commits what was taken: a prefix
                    EXPECT_TRUE(wrote ? *x == next : *x == old || next.starts_with(*x)) << "operation " << at;
                }
                ok = fs.create_directory("/new") && ok;
                renamed = fs.rename("/x", "/d/y").has_value();
                ok = ok && renamed;
                ok = fs.remove("/new") && ok;
                ok = fs.unmount() && ok;
            }
        }
        const bool reached = flash.faults != 0;
        flash.*countdown = -1;
        FlashFs<Flash, Config> fs{flash};
        ASSERT_TRUE(fs.mount()) << "operation " << at;
        EXPECT_EQ(read_file(fs, "/d/keep"), std::optional<std::string>(keep)) << "operation " << at;
        const auto x = renamed ? read_file(fs, "/d/y") : read_file(fs, "/x");
        if (wrote) {
            EXPECT_TRUE(x == std::optional(next) || (!renamed && read_file(fs, "/d/y") == std::optional(next))) << "operation " << at;
        }
        EXPECT_TRUE(write_file(fs, "/after", old)) << "operation " << at;
        EXPECT_EQ(flash.double_programs, 0) << "operation " << at;
        if (!reached) {
            EXPECT_TRUE(ok);
            break;
        }
    }
    EXPECT_GT(at, 20);
}

TEST(FlashFs, AFailingReadIsReported) { every_fault<Small, small_config>(&Small::fail_read); }
TEST(FlashFs, AFailingProgramOrEraseIsReported) { every_fault<Small, small_config>(&Small::fail_write); }

// ---- random operations against a model --------------------------------------------------------------

template <class Flash, FlashFsConfig Config>
void random_against_model(unsigned seed, int steps) {
    Flash flash;
    std::map<std::string, std::string> committed;  // what must survive a power loss
    std::mt19937 rng(seed);
    auto fs = std::make_unique<FlashFs<Flash, Config>>(flash);
    ASSERT_TRUE(fs->format());
    ASSERT_TRUE(fs->mount());
    const std::vector<std::string> names{"/a", "/b", "/c", "/dir/d", "/dir/e"};
    ASSERT_TRUE(fs->create_directory("/dir"));
    for (int step = 0; step < steps; ++step) {
        const std::string name = names[rng() % names.size()];
        const unsigned op = rng() % 12;
        if (op < 6) {
            const std::string s = pattern(rng() % 1200, step);
            if (write_file(*fs, P(name), s)) {
                committed[name] = s;
            } else if (!committed.contains(name) && read_file(*fs, P(name)) == std::optional<std::string>("")) {
                committed[name] = "";  // created (open() commits that), the content did not fit
            }
        } else if (op < 7) {
            if (fs->remove(P(name))) {
                committed.erase(name);
            }
        } else if (op < 8) {
            const std::string to = names[rng() % names.size()];
            if (fs->rename(P(name), P(to))) {
                if (name != to) {
                    committed[to] = committed[name];
                    committed.erase(name);
                }
            }
        } else if (op < 10) {  // a power loss somewhere in a rewrite
            const std::string s = pattern(rng() % 1200, step + 50'000);
            flash.ops_left = static_cast<long>(rng() % 12);
            const bool done = write_file(*fs, P(name), s);
            flash.ops_left = -1;
            auto old = committed.find(name);
            flash.ops_left = 0;  // the power is gone: what the destructors write does not reach the flash
            fs.reset();
            flash.ops_left = -1;
            fs = std::make_unique<FlashFs<Flash, Config>>(flash);
            ASSERT_TRUE(fs->mount());
            const auto now = read_file(*fs, P(name));
            if (done) {
                committed[name] = s;
                ASSERT_EQ(now, std::optional<std::string>(s));
            } else if (now && *now == s) {
                committed[name] = s;  // the commit reached the flash before the power failed
            } else if (old == committed.end() && now == std::optional<std::string>("")) {
                committed[name] = "";  // created (open() commits that), the content was not
            } else {
                ASSERT_EQ(now, old == committed.end() ? std::nullopt : std::optional<std::string>(old->second)) << "step " << step << " done=" << done << " now=" << (now ? now->size() : -1) << " s=" << s.size() << " old=" << (old == committed.end() ? -1 : (long)old->second.size());
            }
        } else {
            ASSERT_TRUE(fs->unmount());
            fs = std::make_unique<FlashFs<Flash, Config>>(flash);
            ASSERT_TRUE(fs->mount());
        }
        for (const auto& n : names) {
            const auto it = committed.find(n);
            ASSERT_EQ(read_file(*fs, P(n)), it == committed.end() ? std::nullopt : std::optional<std::string>(it->second))
                << "seed " << seed << " step " << step << " op " << op << " " << n << " got "
                << (read_file(*fs, P(n)) ? (long)read_file(*fs, P(n))->size() : -1L) << " want "
                << (it == committed.end() ? -1L : (long)it->second.size()) << " name " << name;
        }
    }
    EXPECT_EQ(flash.double_programs, 0);
}

TEST(FlashFs, RandomOperationsAndPowerLossSmallVolume) {
    for (unsigned seed = 1; seed <= 6; ++seed) {
        random_against_model<Small, small_config>(seed, 300);
    }
}

TEST(FlashFs, RandomOperationsAndPowerLossH7FlashWords) {
    random_against_model<H7, FlashFsConfig{.chunk_bytes = 512, .max_entries = 16, .max_chunks = 128, .max_open_files = 2}>(42, 400);
}

static_assert(rtos::fs::FileSystem<FlashFs<H5>>);

}  // namespace
