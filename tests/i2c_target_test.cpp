// SPDX-License-Identifier: MIT
//
// rtos/devices/i2c_target.hpp: the EEPROM emulation driven with the event sequences the chips'
// target drivers report (random read, sequential read, page write, read-ahead bytes, wrap-around).
#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "rtos/devices/i2c_target.hpp"

namespace {

using rtos::devices::EepromTarget;

struct Log {
    std::vector<std::uint16_t> pre_reads;
    std::vector<std::pair<std::uint16_t, std::size_t>> post_writes;
};
struct Hooks {
    Log* log;
    void pre_read(std::span<std::byte>, std::uint16_t a) noexcept { log->pre_reads.push_back(a); }
    void post_write(std::span<std::byte>, std::uint16_t a, std::size_t n) noexcept { log->post_writes.emplace_back(a, n); }
};
static_assert(rtos::devices::I2cTargetHandler<EepromTarget<16>>);

/// A controller's write transfer: START, the bytes, STOP
template <class T>
void write(T& t, std::initializer_list<int> bytes) {
    t.start(false);
    for (int b : bytes) t.write(std::byte(b));
    t.stop(0);
}

/// A read of `n` bytes; `ahead`: bytes the chip fetched beyond them
template <class T>
std::vector<int> read(T& t, std::size_t n, std::size_t ahead = 1) {
    std::vector<int> got;
    t.start(true);
    for (std::size_t i = 0; i < n + ahead; ++i) {
        const auto b = std::to_integer<int>(t.read());
        if (i < n) got.push_back(b);
    }
    t.stop(ahead);
    return got;
}

TEST(EepromTarget, WriteThenRandomRead) {
    Log log;
    EepromTarget<64, 1, Hooks> e{Hooks{&log}};
    write(e, {0x10, 0xA1, 0xA2, 0xA3});
    ASSERT_EQ(log.post_writes.size(), 1u);
    EXPECT_EQ(log.post_writes[0], (std::pair<std::uint16_t, std::size_t>{0x10, 3}));
    EXPECT_EQ(e.address(), 0x13);
    // random read: write the address, repeated START, read
    e.start(false);
    e.write(std::byte{0x11});
    EXPECT_EQ(read(e, 2), (std::vector<int>{0xA2, 0xA3}));
    EXPECT_EQ(log.pre_reads, (std::vector<std::uint16_t>{0x11}));
    EXPECT_EQ(log.post_writes.size(), 1u) << "setting the address is no write";
    EXPECT_EQ(e.address(), 0x13) << "the byte read ahead was given back";
}

TEST(EepromTarget, SequentialReadContinuesAndWraps) {
    EepromTarget<4> e;
    write(e, {0x00, 1, 2, 3, 4});
    EXPECT_EQ(read(e, 3, 2), (std::vector<int>{1, 2, 3})) << "the address wrapped to 0 after the write";
    EXPECT_EQ(read(e, 3, 0), (std::vector<int>{4, 1, 2})) << "current-address read continues and wraps";
}

TEST(EepromTarget, TwoAddressBytesAndWriteWrap) {
    Log log;
    EepromTarget<0x200, 2, Hooks> e{Hooks{&log}};
    write(e, {0x01, 0xFE, 7, 8, 9});
    EXPECT_EQ(std::to_integer<int>(e.memory()[0x1FE]), 7);
    EXPECT_EQ(std::to_integer<int>(e.memory()[0x1FF]), 8);
    EXPECT_EQ(std::to_integer<int>(e.memory()[0x000]), 9);
    EXPECT_EQ(log.post_writes[0], (std::pair<std::uint16_t, std::size_t>{0x1FE, 3}));
    write(e, {0x03, 0x00});  // 0x300 wraps into the 512 bytes: 0x100
    EXPECT_EQ(e.address(), 0x100);
}

TEST(EepromTarget, PreReadRefreshesTheMemory) {
    struct Live {
        std::uint8_t counter = 0;
        void pre_read(std::span<std::byte> memory, std::uint16_t) noexcept { memory[0] = std::byte{++counter}; }
        void post_write(std::span<std::byte>, std::uint16_t, std::size_t) noexcept {}
    };
    EepromTarget<8, 1, Live> e;
    write(e, {0});
    EXPECT_EQ(read(e, 1, 0), (std::vector<int>{1}));
    write(e, {0});
    EXPECT_EQ(read(e, 1, 0), (std::vector<int>{2}));
}

}  // namespace
