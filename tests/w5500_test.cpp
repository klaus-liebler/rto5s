// SPDX-License-Identifier: MIT
//
// W5500 driver (rtos/devices/w5500.hpp) on a simulated chip: an SPI bus whose bytes go through the
// register model of the datasheet (v1.1.0) - the frame head with offset address, block and access
// mode, common and socket registers, the two 16 KB rings with free-running 16-bit pointers,
// Sn_CR commands, Sn_IR and the INTn pin, the PHY's link bits. Then the same driver under the
// network stack.
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <deque>
#include <vector>

#include "net_grant.hpp"
#include "net_fixture.hpp"
#include "rtos/devices/w5500.hpp"
#include "rtos/net/dhcp.hpp"
#include "rtos/net/service.hpp"

namespace {

using namespace rtos::net;
namespace dev = rtos::devices;
namespace reg = rtos::devices::w5500;
using Bytes = std::vector<std::byte>;

std::uint8_t u8(std::byte b) { return std::to_integer<std::uint8_t>(b); }

struct Chip {
    // ---- the simulated chip ---------------------------------------------------------------
    std::array<std::uint8_t, 0x40> common{};
    std::array<std::array<std::uint8_t, 0x30>, 8> socket{};
    std::array<std::byte, 16384> tx{}, rx{};
    std::uint16_t rx_wr = 0, sending_end = 0;
    bool sending = false;

    // ---- what the test sets ---------------------------------------------------------------
    bool present = true;         // false: MISO stays high
    bool auto_send = true;       // SEND ends at once; false: complete_send() ends it
    bool spi_ok = true;          // false: transfers time out
    bool ignore_commands = false;
    std::uint16_t first_pointer = 0;  // TX_WR/RX_RD after OPEN (the datasheet does not give a value)

    // ---- what the test looks at -----------------------------------------------------------
    std::vector<Bytes> wire;
    std::vector<std::string> log;    // pin actions
    std::vector<std::uint8_t> commands;
    std::size_t selects = 0;
    std::size_t overlapped = 0;      // a SEND while another one runs: the hardware would mix them
    std::size_t dropped = 0;
    std::uint32_t delayed_ms = 0;

    Chip() { reset_registers(); }

    void reset_registers() {
        common = {};
        socket = {};
        common[reg::versionr] = 0x04;
        common[reg::phycfgr] = 0xB8;
        for (auto& s : socket) {
            s[0x1E] = s[0x1F] = 2;
        }
        sending = false;
        rx_wr = 0;
    }
    std::uint16_t get16(std::uint16_t a) const { return static_cast<std::uint16_t>(socket[0][a] << 8 | socket[0][a + 1]); }
    void set16(std::uint16_t a, std::uint16_t v) {
        socket[0][a] = static_cast<std::uint8_t>(v >> 8);
        socket[0][a + 1] = static_cast<std::uint8_t>(v);
    }
    bool open() const { return socket[0][reg::sn_sr] == 0x42; }
    bool interrupt() const { return (socket[0][reg::sn_ir] & socket[0][reg::sn_imr]) != 0 && (common[reg::simr] & 1) != 0; }
    std::uint16_t rx_used() const { return static_cast<std::uint16_t>(rx_wr - get16(0x28)); }
    void link(bool up, bool fast = true, bool full = true) {
        common[reg::phycfgr] = static_cast<std::uint8_t>(0xB8 | (up ? 1 : 0) | (up && fast ? 2 : 0) | (up && full ? 4 : 0));
    }

    /// A frame from the wire.
    void receive(const Bytes& frame) {
        if (!open() || rx_used() + frame.size() + 2 > rx.size()) {
            ++dropped;
            return;
        }
        std::array<std::byte, 2> head{};
        store_be16(head.data(), static_cast<std::uint16_t>(frame.size() + 2));
        raw(head);
        raw(frame);
        received();
    }
    void raw(std::span<const std::byte> bytes) {
        for (const std::byte b : bytes) {
            rx[rx_wr++ % rx.size()] = b;
        }
    }
    void received() {
        set16(reg::sn_rx_rsr, rx_used());
        socket[0][reg::sn_ir] |= 0x04;
    }
    void complete_send() {
        ASSERT_TRUE(sending);
        Bytes f;
        for (std::uint16_t p = get16(0x22); p != sending_end; ++p) {
            f.push_back(tx[p % tx.size()]);
        }
        wire.push_back(f);
        set16(0x22, sending_end);
        sending = false;
        socket[0][reg::sn_ir] |= 0x10;
    }
    void command(std::uint8_t cmd) {
        if (ignore_commands) {
            return;  // Sn_CR keeps its value
        }
        commands.push_back(cmd);
        auto& s = socket[0];
        s[reg::sn_cr] = 0;
        switch (cmd) {
            case 0x01:
                s[reg::sn_sr] = (s[0] & 0x0F) == 0x04 ? 0x42 : 0;
                set16(0x22, first_pointer);
                set16(0x24, first_pointer);
                set16(0x28, first_pointer);
                set16(0x26, 0);
                rx_wr = first_pointer;
                sending = false;
                break;
            case 0x10: s[reg::sn_sr] = 0; sending = false; break;
            case 0x20:
                if (sending) {
                    ++overlapped;
                }
                sending = true;
                sending_end = get16(0x24);
                if (auto_send) {
                    complete_send();
                }
                break;
            case 0x40: set16(reg::sn_rx_rsr, rx_used()); break;
            default: break;
        }
    }

    // ---- SPI slave ------------------------------------------------------------------------
    bool selected = false;
    std::size_t position = 0;
    std::uint16_t address = 0;
    std::uint8_t control = 0;

    void select(bool active) {
        if (active) {
            EXPECT_FALSE(selected) << "select() twice";
            ++selects;
            position = 0;
        }
        selected = active;
    }
    std::byte exchange(std::byte in) {
        EXPECT_TRUE(selected) << "SPI bytes without chip select";
        if (!present) {
            return std::byte{0xFF};
        }
        switch (position++) {
            case 0: address = static_cast<std::uint16_t>(u8(in) << 8); return std::byte{1};
            case 1: address |= u8(in); return std::byte{2};
            case 2:
                control = u8(in);
                EXPECT_EQ(control & 3, 0) << "variable length mode";
                return std::byte{3};
            default: break;
        }
        const std::uint16_t a = address++;
        const unsigned block = control >> 3;
        const bool write = (control & 4) != 0;
        if (block == 2 || block == 3) {
            std::byte& cell = (block == 2 ? tx : rx)[a % 16384];
            const std::byte out = cell;
            if (write) {
                cell = in;
            }
            return out;
        }
        EXPECT_TRUE(block == 0 || block % 4 == 1) << "block " << block;
        std::uint8_t* r = block == 0 ? common.data() : socket[block / 4].data();
        EXPECT_LT(a, block == 0 ? common.size() : socket[0].size());
        const std::byte out{r[a]};
        if (write) {
            const std::uint8_t v = u8(in);
            if (block == 0 && a == reg::mr && (v & 0x80) != 0) {
                reset_registers();
            } else if (block == 1 && a == reg::sn_ir) {
                r[a] &= static_cast<std::uint8_t>(~v);
            } else if (block == 1 && a == reg::sn_cr) {
                r[a] = v;
                command(v);
            } else {
                r[a] = v;
            }
        }
        return out;
    }
};
Chip* chip = nullptr;

struct Spi {
    static constexpr std::uint32_t bus_hz = 25'000'000;
    static bool run(const std::byte* tx, std::byte* rx, std::size_t n, std::byte fill) {
        if (!chip->spi_ok) {
            return false;
        }
        for (std::size_t i = 0; i < n; ++i) {
            const std::byte b = chip->exchange(tx != nullptr ? tx[i] : fill);
            if (rx != nullptr) {
                rx[i] = b;
            }
        }
        return true;
    }
    static bool write(std::span<const std::byte> tx, std::uint32_t) noexcept { return run(tx.data(), nullptr, tx.size(), {}); }
    static bool read(std::span<std::byte> rx, std::byte fill, std::uint32_t) noexcept {
        return run(nullptr, rx.data(), rx.size(), fill);
    }
    static bool transfer(std::span<const std::byte> tx, std::span<std::byte> rx, std::uint32_t) noexcept {
        EXPECT_EQ(tx.size(), rx.size());
        return run(tx.data(), rx.data(), tx.size(), {});
    }
};
static_assert(dev::SpiBus<Spi>);

struct PlainPins {
    static void select(bool active) noexcept { chip->select(active); }
    static void delay_ms(std::uint32_t ms) noexcept {
        chip->delayed_ms += ms;
        chip->log.push_back("delay " + std::to_string(ms));
    }
};
struct Pins : PlainPins {
    static void reset(bool active) noexcept {
        chip->log.push_back(active ? "reset" : "run");
        if (active) {
            chip->reset_registers();
        }
    }
    static bool interrupt() noexcept { return chip->interrupt(); }
};

template <class D>
class W5500Of : public ::testing::Test {
protected:
    Chip sim;
    test::TestPool pool;
    D eth{pool, test::device_mac};

    void SetUp() override { chip = &sim; }
    void start() {
        ASSERT_TRUE(eth.init());
        sim.link(true);
        ASSERT_TRUE(eth.poll_link());
        sim.commands.clear();
    }
    PacketRef packet(std::size_t size, std::uint8_t seed = 1) {
        PacketRef p = pool.allocate(0);
        const Bytes b = bytes(size, seed);
        p->append(b);
        return p;
    }
    static Bytes bytes(std::size_t size, std::uint8_t seed = 1) {
        Bytes b(size);
        for (std::size_t i = 0; i < size; ++i) {
            b[i] = static_cast<std::byte>(seed + i * 7 + (i >> 8));
        }
        return b;
    }
    static Bytes copy(const PacketRef& p) { return {p->data(), p->data() + p->size()}; }
};
using Device = dev::W5500<Spi, Pins, test::TestPool>;
using W5500Test = W5500Of<Device>;
static_assert(NetDriver<Device> && PendingDriver<Device>);

TEST_F(W5500Test, InitResetsIdentifiesAndOpensMacraw) {
    ASSERT_TRUE(eth.init());
    ASSERT_GE(sim.log.size(), 4u);
    EXPECT_EQ(sim.log[0], "reset");    // at least 500 us low
    EXPECT_EQ(sim.log[1], "delay 1");
    EXPECT_EQ(sim.log[2], "run");
    EXPECT_EQ(sim.log[3], "delay 2");  // the PLL needs up to 1 ms
    EXPECT_TRUE(sim.open());
    std::array<std::byte, 6> address{};
    test::device_mac.store(address.data());
    for (std::size_t i = 0; i < address.size(); ++i) {
        EXPECT_EQ(sim.common[reg::shar + i], u8(address[i]));
    }
    EXPECT_EQ(sim.common[reg::mr], 0x10);          // ping block
    EXPECT_EQ(sim.common[reg::simr], 0x01);
    EXPECT_EQ(sim.socket[0][reg::sn_mr], 0x84);    // MACRAW, MAC filter; multicast passes
    EXPECT_EQ(sim.socket[0][reg::sn_imr], 0x14);   // RECV, SENDOK
    EXPECT_EQ(sim.socket[0][0x1E], 16);
    EXPECT_EQ(sim.socket[0][0x1F], 16);
    for (int n = 1; n < 8; ++n) {
        EXPECT_EQ(sim.socket[n][0x1E], 0) << n;
        EXPECT_EQ(sim.socket[n][0x1F], 0) << n;
    }
    EXPECT_FALSE(eth.link_up());
    EXPECT_EQ(eth.mac(), test::device_mac);
}

TEST_F(W5500Test, FrameHeadAndFilters) {
    constexpr auto h = reg::head(reg::Block::Socket, 0x0024, true);
    static_assert(h[0] == std::byte{0x00} && h[1] == std::byte{0x24} && h[2] == std::byte{0x0C});
    static_assert(reg::head(reg::Block::Rx, 0xBEEF, false)[2] == std::byte{0x18});
    static_assert(reg::socket_block(1) == static_cast<reg::Block>(5) && reg::socket_block(7) == static_cast<reg::Block>(29));
    static_assert(reg::socket_mode(dev::W5500Filter::own) == 0xA4);
    static_assert(reg::socket_mode(dev::W5500Filter::multicast) == 0x84);
    static_assert(reg::socket_mode(dev::W5500Filter::all) == 0x04);
    SUCCEED();
}

TEST_F(W5500Test, WrongOrMissingChipIsRefused) {
    sim.common[reg::versionr] = 0x51;
    sim.present = false;
    EXPECT_FALSE(eth.init());
    EXPECT_FALSE(eth.poll_link());
    EXPECT_FALSE(eth.transmit(packet(100)));
    EXPECT_FALSE(eth.receive());
    EXPECT_FALSE(eth.pending());

    sim.present = true;  // plugged in later: poll_link() finds it
    sim.link(true);
    for (int i = 0; i < 3 && !eth.link_up(); ++i) {
        (void)eth.poll_link();
        sim.link(true);
    }
    EXPECT_TRUE(eth.link_up());
    EXPECT_TRUE(eth.transmit(packet(100)));
    EXPECT_EQ(sim.wire.size(), 1u);
}

TEST_F(W5500Test, VersionIsChecked) {
    sim.reset_registers();
    struct OtherVersion : PlainPins {
        static void delay_ms(std::uint32_t) noexcept { chip->common[reg::versionr] = 0x03; }
    };
    dev::W5500<Spi, OtherVersion, test::TestPool> other{pool, test::device_mac};
    EXPECT_FALSE(other.init());
    EXPECT_FALSE(sim.open());
}

TEST_F(W5500Test, LinkSpeedAndDuplex) {
    ASSERT_TRUE(eth.init());
    EXPECT_FALSE(eth.poll_link());
    EXPECT_FALSE(eth.transmit(packet(60)));
    sim.link(true, true, true);
    EXPECT_TRUE(eth.poll_link());
    EXPECT_EQ(eth.speed_mbps(), 100u);
    EXPECT_TRUE(eth.full_duplex());
    sim.link(true, false, false);
    EXPECT_TRUE(eth.poll_link());
    EXPECT_EQ(eth.speed_mbps(), 10u);
    EXPECT_FALSE(eth.full_duplex());
    sim.link(false);
    EXPECT_FALSE(eth.poll_link());
    EXPECT_FALSE(eth.link_up());
    EXPECT_FALSE(eth.transmit(packet(60)));
}

TEST_F(W5500Test, SendsAndFreesTheBufferAtOnce) {
    start();
    EXPECT_TRUE(eth.transmit(packet(1514, 3)));
    EXPECT_EQ(pool.available(), pool.capacity());
    ASSERT_EQ(sim.wire.size(), 1u);
    EXPECT_EQ(sim.wire[0], bytes(1514, 3));
    EXPECT_FALSE(eth.receive());  // takes SENDOK
    EXPECT_EQ(eth.stats().tx_frames, 1u);
    EXPECT_EQ(eth.tx_queued(), 0u);
    EXPECT_FALSE(sim.interrupt());
}

TEST_F(W5500Test, ShortFramesArePaddedWithZeros) {
    start();
    std::ranges::fill(sim.tx, std::byte{0xEE});  // old data of the ring must not leak out
    EXPECT_TRUE(eth.transmit(packet(42)));
    ASSERT_EQ(sim.wire.size(), 1u);
    Bytes expected = bytes(42);
    expected.resize(60);
    EXPECT_EQ(sim.wire[0], expected);
}

TEST_F(W5500Test, OneSendAtATimeTheOthersWaitInTheChip) {
    start();
    sim.auto_send = false;
    for (std::uint8_t i = 0; i < 5; ++i) {
        EXPECT_TRUE(eth.transmit(packet(100 + i, i)));
    }
    EXPECT_EQ(pool.available(), pool.capacity());
    EXPECT_EQ(std::ranges::count(sim.commands, 0x20), 1);
    EXPECT_EQ(eth.tx_queued(), 5u);
    for (std::uint8_t i = 0; i < 5; ++i) {
        sim.complete_send();
        EXPECT_TRUE(sim.interrupt());  // wakes the network thread
        EXPECT_FALSE(eth.receive());
        ASSERT_EQ(sim.wire.size(), i + 1u);
        EXPECT_EQ(sim.wire[i], bytes(100 + i, i));
    }
    EXPECT_EQ(eth.tx_queued(), 0u);
    EXPECT_EQ(sim.overlapped, 0u);
    EXPECT_EQ(eth.stats().tx_frames, 5u);
}

TEST_F(W5500Test, FullTransmitMemoryAndFullQueueRefuse) {
    start();
    sim.auto_send = false;
    for (int i = 0; i < 10; ++i) {
        EXPECT_TRUE(eth.transmit(packet(1514))) << i;  // 15140 of 16384 bytes
    }
    EXPECT_FALSE(eth.transmit(packet(1514)));
    EXPECT_EQ(eth.stats().tx_busy, 1u);
    EXPECT_TRUE(eth.transmit(packet(1244)));  // exactly full
    EXPECT_FALSE(eth.transmit(packet(60)));
    sim.complete_send();
    EXPECT_TRUE(eth.transmit(packet(1514, 9)));  // the space of the first one, across the ring's end
    while (sim.sending) {
        sim.complete_send();
        EXPECT_FALSE(eth.receive());
    }
    ASSERT_EQ(sim.wire.size(), 12u);
    EXPECT_EQ(sim.wire[11], bytes(1514, 9));

    std::size_t accepted = 0;
    while (accepted < 100 && eth.transmit(packet(60))) {
        ++accepted;
    }
    EXPECT_EQ(accepted, Device::config.tx_frames);
}

TEST_F(W5500Test, TransmitRingAndPointerWrap) {
    sim.first_pointer = 0xFF00;  // the 16-bit pointers overflow soon, the 16 KB ring often
    start();
    for (int i = 0; i < 300; ++i) {
        const std::size_t size = 60 + static_cast<std::size_t>(i * 97) % 1455;
        ASSERT_TRUE(eth.transmit(packet(size, static_cast<std::uint8_t>(i))));
        ASSERT_EQ(sim.wire.size(), i + 1u);
        ASSERT_EQ(sim.wire.back(), bytes(size, static_cast<std::uint8_t>(i))) << i;
    }
    EXPECT_EQ(sim.overlapped, 0u);
}

TEST_F(W5500Test, ReceivesAndFreesTheRing) {
    start();
    sim.receive(bytes(60, 1));
    sim.receive(bytes(1514, 2));
    EXPECT_TRUE(eth.pending());
    const PacketRef a = eth.receive();
    const PacketRef b = eth.receive();
    ASSERT_TRUE(a && b);
    EXPECT_EQ(copy(a), bytes(60, 1));
    EXPECT_EQ(copy(b), bytes(1514, 2));
    EXPECT_FALSE(eth.receive());
    EXPECT_EQ(sim.rx_used(), 0u);
    EXPECT_FALSE(sim.interrupt());
    EXPECT_FALSE(eth.pending());
    EXPECT_EQ(eth.stats().rx_frames, 2u);
}

TEST_F(W5500Test, ReceiveRingAndPointerWrap) {
    sim.first_pointer = 0xFFF0;
    start();
    for (int i = 0; i < 300; ++i) {
        const std::size_t size = 60 + static_cast<std::size_t>(i * 131) % 1455;
        sim.receive(bytes(size, static_cast<std::uint8_t>(i)));
        PacketRef p = eth.receive();
        if (!p) {
            p = eth.receive();  // the burst limit
        }
        ASSERT_TRUE(p) << i;
        ASSERT_EQ(copy(p), bytes(size, static_cast<std::uint8_t>(i))) << i;
    }
    EXPECT_FALSE(eth.receive());
    EXPECT_EQ(sim.dropped, 0u);
    EXPECT_EQ(eth.stats().rx_errors, 0u);
}

TEST_F(W5500Test, IdlePollsCostNoSpiWithTheInterruptPin) {
    start();
    EXPECT_FALSE(eth.receive());
    const std::size_t before = sim.selects;
    for (int i = 0; i < 100; ++i) {
        EXPECT_FALSE(eth.receive());
    }
    EXPECT_EQ(sim.selects, before);
}

TEST_F(W5500Test, BurstLimitLeavesTheRestPending) {
    start();
    const std::size_t n = Device::config.rx_burst + 3;
    for (std::size_t i = 0; i < n; ++i) {
        sim.receive(bytes(60, static_cast<std::uint8_t>(i)));
    }
    std::size_t got = 0;
    while (eth.receive()) {
        ++got;
    }
    EXPECT_EQ(got, Device::config.rx_burst);
    EXPECT_TRUE(eth.pending());
    while (eth.receive()) {
        ++got;
    }
    EXPECT_EQ(got, n);
    EXPECT_FALSE(eth.pending());
}

TEST_F(W5500Test, WithoutABufferTheFrameWaitsInTheChip) {
    start();
    std::vector<PacketRef> held;
    while (PacketRef p = pool.allocate(0)) {
        held.push_back(std::move(p));
    }
    sim.receive(bytes(99, 5));
    EXPECT_FALSE(eth.receive());
    EXPECT_TRUE(eth.pending());
    EXPECT_EQ(eth.stats().rx_no_buffer, 1u);
    held.clear();
    const PacketRef p = eth.receive();
    ASSERT_TRUE(p);
    EXPECT_EQ(copy(p), bytes(99, 5));
}

// The RECV event can be cleared by transmit() or poll_link() (they read Sn_IR for SENDOK), INTn is high
// again and no edge follows: pending() must still report the frame, or it waits for the next one.
TEST_F(W5500Test, FrameReportedDuringTransmitIsNotForgotten) {
    start();
    sim.auto_send = false;
    EXPECT_TRUE(eth.transmit(packet(60)));
    sim.receive(bytes(77));
    EXPECT_TRUE(eth.transmit(packet(60)));
    EXPECT_FALSE(sim.interrupt());
    EXPECT_TRUE(eth.pending());
    const PacketRef p = eth.receive();
    ASSERT_TRUE(p);
    EXPECT_EQ(p->size(), 77u);
}

TEST_F(W5500Test, ImpossibleLengthReopensTheSocket) {
    start();
    const std::array bad{std::byte{0x40}, std::byte{0x00}, std::byte{1}, std::byte{2}};
    sim.raw(bad);
    sim.received();
    EXPECT_FALSE(eth.receive());
    EXPECT_EQ(eth.stats().rx_errors, 1u);
    EXPECT_EQ(pool.available(), pool.capacity());
    sim.receive(bytes(64));
    EXPECT_TRUE(eth.receive());
}

TEST_F(W5500Test, LinkLossDropsWhatWaits) {
    start();
    sim.auto_send = false;
    EXPECT_TRUE(eth.transmit(packet(60, 1)));
    EXPECT_TRUE(eth.transmit(packet(60, 2)));
    sim.link(false);
    EXPECT_FALSE(eth.poll_link());
    EXPECT_EQ(eth.tx_queued(), 0u);
    sim.link(true);
    sim.auto_send = true;
    EXPECT_TRUE(eth.poll_link());
    EXPECT_TRUE(eth.transmit(packet(60, 3)));
    ASSERT_EQ(sim.wire.size(), 1u);
    EXPECT_EQ(sim.wire[0], bytes(60, 3));
}

TEST_F(W5500Test, StuckSendReopensAfterTwoPolls) {
    start();
    sim.auto_send = false;
    EXPECT_TRUE(eth.transmit(packet(60)));
    EXPECT_TRUE(eth.poll_link());
    EXPECT_EQ(eth.stats().tx_stuck, 0u);
    EXPECT_TRUE(eth.poll_link());
    EXPECT_EQ(eth.stats().tx_stuck, 1u);
    EXPECT_EQ(eth.tx_queued(), 0u);
    // a queue that moves is not stuck
    for (int i = 0; i < 4; ++i) {
        EXPECT_TRUE(eth.transmit(packet(60)));
    }
    for (int i = 0; i < 4; ++i) {
        sim.complete_send();
        EXPECT_TRUE(eth.poll_link());
    }
    EXPECT_EQ(eth.stats().tx_stuck, 1u);
}

TEST_F(W5500Test, ChipThatLostItsSetupIsSetUpAgain) {
    start();
    sim.reset_registers();  // a supply dip
    sim.link(true);
    EXPECT_TRUE(eth.poll_link());
    EXPECT_EQ(eth.stats().recoveries, 1u);
    EXPECT_TRUE(sim.open());
    EXPECT_EQ(sim.common[reg::shar + 5], 2);
    sim.receive(bytes(64));
    EXPECT_TRUE(eth.receive());
}

TEST_F(W5500Test, SpiErrorsAreCountedAndRecovered) {
    start();
    sim.spi_ok = false;
    EXPECT_FALSE(eth.transmit(packet(60)));
    EXPECT_FALSE(eth.receive());
    EXPECT_FALSE(eth.poll_link());
    EXPECT_GE(eth.stats().spi_errors, 2u);
    sim.spi_ok = true;
    sim.link(true);
    (void)eth.poll_link();
    sim.link(true);
    EXPECT_TRUE(eth.poll_link());
    EXPECT_TRUE(eth.transmit(packet(60)));
    EXPECT_EQ(sim.wire.size(), 1u);

    sim.ignore_commands = true;  // Sn_CR never clears: bounded, not a hang
    EXPECT_FALSE(eth.transmit(packet(60)));
}

using NoInterruptPin = dev::W5500<Spi, PlainPins, test::TestPool, {.filter = dev::W5500Filter::own}>;
using W5500Plain = W5500Of<NoInterruptPin>;
TEST_F(W5500Plain, WorksWithChipSelectOnly) {
    start();
    EXPECT_EQ(sim.socket[0][reg::sn_mr], 0xA4);
    sim.receive(bytes(60, 1));
    sim.receive(bytes(61, 2));
    EXPECT_TRUE(eth.receive());
    EXPECT_TRUE(eth.receive());
    EXPECT_FALSE(eth.receive());
    EXPECT_FALSE(eth.pending());
    EXPECT_TRUE(eth.transmit(packet(60)));
    EXPECT_FALSE(eth.receive());
    EXPECT_EQ(eth.stats().tx_frames, 1u);
}

// ---- under the stack ----------------------------------------------------------------------

struct W5500Stack : W5500Test {
    test::TestStack stack{pool};
    std::uint32_t now = 1000;

    static Bytes arp_request() {
        Bytes f(60);
        MacAddress::broadcast().store(f.data());
        test::peer_mac.store(f.data() + 6);
        store_be16(f.data() + 12, 0x0806);
        store_be16(f.data() + 14, 1);
        store_be16(f.data() + 16, 0x0800);
        f[18] = std::byte{6};
        f[19] = std::byte{4};
        store_be16(f.data() + 20, 1);
        test::peer_mac.store(f.data() + 22);
        test::peer_ip.store(f.data() + 28);
        test::device_ip.store(f.data() + 38);
        return f;
    }
};

TEST_F(W5500Stack, AnswersArpAndReportsTheLink) {
    start();
    sim.link(false);
    (void)eth.poll_link();
    const InterfaceId id = stack.attach(
        eth, Ipv4Config{test::device_ip, Ipv4Address::from(255, 255, 255, 0), test::peer_ip});
    std::vector<bool> links;
    const NetEventHandler handler{.context = &links, .link_changed = [](void* c, InterfaceId, bool up) noexcept {
                                      static_cast<std::vector<bool>*>(c)->push_back(up);
                                  }};
    ASSERT_TRUE(stack.subscribe(granted(EventHandlerSlot{}), handler));
    stack.poll(now);
    EXPECT_TRUE(links.empty());
    sim.link(true);
    (void)eth.poll_link();
    stack.poll(now);
    ASSERT_EQ(links, std::vector<bool>{true});
    sim.wire.clear();

    sim.receive(arp_request());
    stack.poll(++now);
    ASSERT_EQ(sim.wire.size(), 1u);
    EXPECT_EQ(MacAddress::load(sim.wire[0].data()), test::peer_mac);
    EXPECT_EQ(load_be16(sim.wire[0].data() + 20), 2);  // ARP reply
    EXPECT_EQ(MacAddress::load(sim.wire[0].data() + 22), test::device_mac);

    sim.link(false);
    (void)eth.poll_link();
    stack.poll(++now);
    EXPECT_EQ(links, (std::vector<bool>{true, false}));
    (void)id;
}

// More frames than one poll takes: the network thread must come back without an interrupt edge
// (INTn went high when the event was cleared).
TEST_F(W5500Stack, PendingFramesKeepTheThreadAwake) {
    start();
    stack.attach(eth, Ipv4Config{test::device_ip, Ipv4Address::from(255, 255, 255, 0), test::peer_ip});
    stack.poll(now);
    sim.wire.clear();
    struct Idle {
        void service() noexcept {}
        [[nodiscard]] std::uint32_t next_deadline() const noexcept { return 0; }
    } idle;
    NetRuntime runtime{stack, service<"idle">(idle)};
    EXPECT_GT(runtime.sleep_ms(runtime.run_once(now), now), 1u);
    for (std::size_t i = 0; i < Device::config.rx_burst + 2; ++i) {
        sim.receive(arp_request());
    }
    ++now;
    EXPECT_LE(runtime.sleep_ms(runtime.run_once(now), now), 1u);
    EXPECT_EQ(sim.wire.size(), Device::config.rx_burst);
    ++now;
    EXPECT_GT(runtime.sleep_ms(runtime.run_once(now), now), 1u);
    EXPECT_EQ(sim.wire.size(), Device::config.rx_burst + 2);
}

}  // namespace
