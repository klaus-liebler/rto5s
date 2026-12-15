// SPDX-License-Identifier: MIT
//
// rtos::update: the update file (update_file.hpp), the slots (slots.hpp) and the streaming
// receiver (receiver.hpp) on a simulated NOR flash with power losses (nor_flash.hpp).
#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "nor_flash.hpp"
#include "rtos/update/receiver.hpp"
#include "rtos/update/sha256.hpp"
#include "rtos/update/slots.hpp"
#include "rtos/update/update_file.hpp"

namespace {

using namespace rtos::update;

using RecordFlash = test::Nor<4096, 2, 4>;
using SlotFlash = test::Nor<4096, 2 * 9, 4>;      // two slots of 8 blocks image + 1 descriptor
using PackageFlash = test::Nor<4096, 2 * 5, 4>;   // two slots of 1 header + 4 data blocks
using Fw = FirmwareSlots<RecordFlash, SlotFlash>;
using Pkg = PackageSlots<PackageFlash>;

constexpr Identity identity{.product = "webmanager", .chip = "esp32s3"};

CompatId compat(std::uint8_t v) {
    CompatId c{};
    c.fill(v);
    return c;
}

std::vector<std::byte> pattern(std::size_t n, std::uint8_t seed) {
    std::vector<std::byte> v(n);
    std::uint32_t x = seed * 2654435761u + 1;
    for (auto& b : v) {
        x = x * 1103515245u + 12345u;
        b = static_cast<std::byte>(x >> 16);
    }
    return v;
}

Digest sha(std::span<const std::byte> d) {
    Sha256 s;
    s.update(d);
    return s.finish().value();
}

struct Part {
    std::uint16_t type;
    std::vector<std::byte> data;
};

FirmwareInfo info(std::string_view product = "webmanager", std::string_view chip = "esp32s3", std::string_view version = "2.0") {
    FirmwareInfo i;
    set_text(i.product, product);
    set_text(i.chip, chip);
    set_text(i.version, version);
    set_text(i.date, "2026-12-15");
    return i;
}

Part info_part(const FirmwareInfo& i) {
    Part p{section::firmware_info, std::vector<std::byte>(sizeof i)};
    std::memcpy(p.data.data(), &i, sizeof i);
    return p;
}

/// An update file as the builder writes it.
std::vector<std::byte> make_file(const std::vector<Part>& parts, const CompatId& c, std::string_view target = "",
                                 Magic magic = rto5s_magic) {
    Header h{.magic = magic, .version = format_version, .section_count = static_cast<std::uint16_t>(parts.size()),
             .header_size = static_cast<std::uint32_t>(header_bytes + parts.size() * section_bytes), .compat = c,
             .created_unix = 1'765'800'000};
    set_text(h.target, target);
    set_text(h.label, "test");
    std::vector<std::byte> file(h.header_size);
    std::memcpy(file.data(), &h, sizeof h);
    for (std::size_t i = 0; i < parts.size(); ++i) {
        Section s{.type = parts[i].type, .offset = static_cast<std::uint32_t>(file.size()),
                  .size = static_cast<std::uint32_t>(parts[i].data.size()), .sha256 = sha(parts[i].data)};
        std::memcpy(file.data() + header_bytes + i * section_bytes, &s, sizeof s);
        file.insert(file.end(), parts[i].data.begin(), parts[i].data.end());
    }
    return file;
}

struct Device {
    RecordFlash records;
    SlotFlash slots;
    PackageFlash packages;
    std::uint8_t running = 0;
    CompatId running_compat = compat(1);

    ReceiveResult upload(const std::vector<std::byte>& file, std::size_t chunk = 1000) {
        Fw fw{records, slots, running};
        Pkg pkg{packages};
        pkg.mount(running_compat);
        Receiver<Fw, Pkg> rx{&fw, &pkg, identity};
        Expectation e{.target = "node1", .compat = running_compat};
        if (rx.begin(file.size(), e) != Check::ok) {
            return ReceiveResult{.check = rx.status()};
        }
        for (std::size_t at = 0; at < file.size(); at += chunk) {
            if (rx.write(std::span(file).subspan(at, std::min(chunk, file.size() - at))) != Check::ok) {
                return ReceiveResult{.check = rx.status()};
            }
        }
        return rx.finish();
    }

    /// The boot stage, then the firmware's start: which slot runs, with which compat id.
    void boot(const std::vector<CompatId>& compat_of_slot) {
        Fw fw{records, slots, running};
        const BootDecision d = select(fw.record());
        if (d.write) {
            ASSERT_TRUE(fw.write_record(*d.write));
        }
        running = d.slot;
        running_compat = compat_of_slot[running];
    }
    bool confirm() {
        Fw fw{records, slots, running};
        return fw.confirm();
    }
    std::optional<std::uint8_t> mounted_package() {
        Pkg pkg{packages};
        pkg.mount(running_compat);
        return pkg.active();
    }
};

TEST(Update, FirmwareUploadStartsAfterRestartAndConfirms) {
    Device dev;
    const auto image = pattern(20'000, 1);
    const auto r = dev.upload(make_file({info_part(info()), {section::firmware, image}}, compat(2)));
    ASSERT_EQ(r.check, Check::ok) << message(r.check);
    EXPECT_TRUE(r.firmware);
    EXPECT_FALSE(r.package);
    Fw fw{dev.records, dev.slots, 0};
    EXPECT_EQ(fw.state(1), SlotState::fresh);
    const auto d = fw.descriptor(1);
    ASSERT_TRUE(d);
    EXPECT_EQ(d->image_size, image.size());
    EXPECT_EQ(text(d->info.version), "2.0");
    std::vector<std::byte> back(image.size());
    ASSERT_TRUE(fw.read_image(1, 0, back));
    EXPECT_EQ(back, image);

    dev.boot({compat(1), compat(2)});
    EXPECT_EQ(dev.running, 1);
    Fw fw1{dev.records, dev.slots, 1};
    EXPECT_TRUE(fw1.pending_verify());
    EXPECT_TRUE(dev.confirm());
    EXPECT_FALSE(fw1.pending_verify());
    dev.boot({compat(1), compat(2)});
    EXPECT_EQ(dev.running, 1);  // stays
}

TEST(Update, UnconfirmedFirmwareRollsBack) {
    Device dev;
    ASSERT_EQ(dev.upload(make_file({info_part(info()), {section::firmware, pattern(9000, 2)}}, compat(2))).check, Check::ok);
    dev.boot({compat(1), compat(2)});
    EXPECT_EQ(dev.running, 1);
    dev.boot({compat(1), compat(2)});  // crashed before confirm()
    EXPECT_EQ(dev.running, 0);
    Fw fw{dev.records, dev.slots, 0};
    EXPECT_EQ(fw.state(1), SlotState::invalid);
    dev.boot({compat(1), compat(2)});
    EXPECT_EQ(dev.running, 0);
}

TEST(Update, PackageMountsOnlyWithItsFirmware) {
    Device dev;
    const auto webui = pattern(5000, 3);
    const auto config = pattern(700, 4);
    ASSERT_EQ(dev.upload(make_file({{0x0001, webui}, {0x0002, config}}, compat(1), "node1")).check, Check::ok);
    Pkg pkg{dev.packages};
    ASSERT_TRUE(pkg.mount(compat(1)));
    const Section* s = pkg.find(0x0002);
    ASSERT_NE(s, nullptr);
    EXPECT_EQ(s->offset, webui.size());  // compacted: right behind the first section
    std::vector<std::byte> back(config.size());
    ASSERT_TRUE(pkg.read(*s, 0, back));
    EXPECT_EQ(back, config);
    EXPECT_FALSE(pkg.mount(compat(9)));
    EXPECT_EQ(pkg.state(*dev.mounted_package()), SlotState::incompatible);

    // a package for another firmware or another device is refused before anything is written
    EXPECT_EQ(dev.upload(make_file({{0x0001, webui}}, compat(7))).check, Check::wrong_compat);
    EXPECT_EQ(dev.upload(make_file({{0x0001, webui}}, compat(1), "node2")).check, Check::wrong_target);
    EXPECT_EQ(dev.upload(make_file({{0x0001, webui}}, compat(1), "", sensact_magic)).check, Check::bad_magic);
}

TEST(Update, NewPackageReplacesTheOldOneAndKeepsItAsFallback) {
    Device dev;
    ASSERT_EQ(dev.upload(make_file({{0x0001, pattern(3000, 5)}}, compat(1))).check, Check::ok);
    EXPECT_EQ(dev.mounted_package(), 0);
    ASSERT_EQ(dev.upload(make_file({{0x0001, pattern(3000, 6)}}, compat(1))).check, Check::ok);
    EXPECT_EQ(dev.mounted_package(), 1);
    ASSERT_EQ(dev.upload(make_file({{0x0001, pattern(3000, 7)}}, compat(1))).check, Check::ok);
    EXPECT_EQ(dev.mounted_package(), 0);
}

TEST(Update, BundleSwitchesFirmwareAndPackageTogetherAndRollsBackTogether) {
    Device dev;
    ASSERT_EQ(dev.upload(make_file({{0x0001, pattern(3000, 8)}}, compat(1))).check, Check::ok);  // old package
    const auto r = dev.upload(make_file({info_part(info()), {section::firmware, pattern(15'000, 9)}, {0x0001, pattern(4000, 10)}},
                                        compat(2)));
    ASSERT_EQ(r.check, Check::ok) << message(r.check);
    EXPECT_TRUE(r.firmware && r.package);
    EXPECT_EQ(dev.mounted_package(), 0);  // the running (old) firmware keeps its package
    dev.boot({compat(1), compat(2)});
    EXPECT_EQ(dev.running, 1);
    EXPECT_EQ(dev.mounted_package(), 1);  // the new firmware gets the new one
    dev.boot({compat(1), compat(2)});     // never confirmed: back to the old firmware ...
    EXPECT_EQ(dev.running, 0);
    EXPECT_EQ(dev.mounted_package(), 0);  // ... and its package
}

TEST(Update, ChunkSizeDoesNotMatter) {
    for (const std::size_t chunk : {std::size_t{1}, std::size_t{3}, std::size_t{128}, std::size_t{4096}, std::size_t{100'000}}) {
        Device dev;
        const auto r = dev.upload(make_file({info_part(info()), {section::firmware, pattern(10'001, 11)}, {0x0003, pattern(77, 12)}},
                                            compat(2)),
                                  chunk);
        EXPECT_EQ(r.check, Check::ok) << "chunk " << chunk;
    }
}

TEST(Update, DamagedOrForeignFilesCommitNothing) {
    Device dev;
    auto file = make_file({info_part(info()), {section::firmware, pattern(9000, 13)}}, compat(2));
    file[file.size() - 10] ^= std::byte{1};
    EXPECT_EQ(dev.upload(file).check, Check::bad_digest);
    EXPECT_EQ(dev.upload(make_file({info_part(info("other")), {section::firmware, pattern(900, 14)}}, compat(2))).check,
              Check::wrong_product);
    EXPECT_EQ(dev.upload(make_file({info_part(info("webmanager", "stm32h743")), {section::firmware, pattern(900, 14)}}, compat(2))).check,
              Check::wrong_product);
    EXPECT_EQ(dev.upload(make_file({{section::firmware, pattern(900, 15)}, info_part(info())}, compat(2))).check,
              Check::bad_layout);  // the info must come first
    EXPECT_EQ(dev.upload(make_file({info_part(info()), {section::firmware, pattern(Fw::max_image + 1, 16)}}, compat(2))).check,
              Check::too_large);
    Fw fw{dev.records, dev.slots, 0};
    EXPECT_FALSE(fw.record());  // nothing committed
    EXPECT_EQ(fw.state(1), SlotState::empty);
    auto truncated = make_file({{0x0001, pattern(3000, 17)}}, compat(1));
    truncated.resize(truncated.size() - 1);
    Pkg pkg{dev.packages};
    Receiver<Fw, Pkg> rx{&fw, &pkg, identity};
    ASSERT_EQ(rx.begin(truncated.size(), {.target = "node1", .compat = compat(1)}), Check::ok);
    EXPECT_EQ(rx.write(truncated), Check::bad_layout);  // the section ends behind the file
}

TEST(Update, CheckRejectsBadTables) {
    Table t;
    t.header = Header{.magic = rto5s_magic, .version = format_version, .section_count = 1,
                      .header_size = header_bytes + section_bytes};
    t.sections[0] = Section{.type = 0x0001, .offset = header_bytes + section_bytes, .size = 10};
    Expectation e;
    e.max_package = 100;
    EXPECT_EQ(check(t, 186, e), Check::ok);
    EXPECT_EQ(check(t, 185, e), Check::bad_layout);  // beyond the file
    auto u = t;
    u.sections[0].offset = 100;  // inside the table
    EXPECT_EQ(check(u, 1000, e), Check::bad_layout);
    u = t;
    u.header.version = 2;
    EXPECT_EQ(check(u, 1000, e), Check::bad_version);
    u = t;
    u.sections[0].size = 101;
    EXPECT_EQ(check(u, 1000, e), Check::too_large);
    EXPECT_EQ(check(t, 1000, Expectation{}), Check::no_package_slots);
}

// A power loss at any flash operation of a bundle update: after the restart the device runs the
// old firmware with the old package, or (once the boot record is written) the new firmware with
// the new package - never a firmware with a package that does not fit it.
TEST(Update, PowerLossAtAnyPointKeepsFirmwareAndPackageConsistent) {
    const auto old_pkg = make_file({{0x0001, pattern(3000, 18)}}, compat(1));
    const auto bundle = make_file({info_part(info()), {section::firmware, pattern(6000, 19)}, {0x0001, pattern(2000, 20)}}, compat(2));
    Device probe;
    ASSERT_EQ(probe.upload(old_pkg).check, Check::ok);
    const std::array<long, 3> before{probe.records.ops, probe.slots.ops, probe.packages.ops};
    ASSERT_EQ(probe.upload(bundle).check, Check::ok);
    const std::array<long, 3> used{probe.records.ops - before[0], probe.slots.ops - before[1], probe.packages.ops - before[2]};
    for (int which = 0; which < 3; ++which) {
        ASSERT_GT(used[which], 0);
        for (long fail_after = 0; fail_after < used[which]; ++fail_after) {
            Device dev;
            ASSERT_EQ(dev.upload(old_pkg).check, Check::ok);
            (which == 0 ? dev.records.ops_left : which == 1 ? dev.slots.ops_left : dev.packages.ops_left) = fail_after;
            EXPECT_NE(dev.upload(bundle).check, Check::ok);
            dev.records.ops_left = dev.slots.ops_left = dev.packages.ops_left = -1;  // power is back
            dev.boot({compat(1), compat(2)});
            EXPECT_EQ(dev.running, 0) << "flash " << which << ", power lost after " << fail_after;
            const auto mounted = dev.mounted_package();
            ASSERT_TRUE(mounted.has_value()) << "flash " << which << ", power lost after " << fail_after;
            Pkg p{dev.packages};
            ASSERT_TRUE(p.mount(dev.running_compat));
            EXPECT_EQ(p.active_header()->table.header.compat, dev.running_compat);
        }
    }
}

}  // namespace
