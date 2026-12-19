// SPDX-License-Identifier: MIT
//
// WIZnet W5500: 10/100 Mbit/s Ethernet MAC and PHY on SPI, as a network interface of rto5s's own
// stack (net::NetDriver; docs/w5500.md). Datasheet W5500 v1.1.0.
//
// The chip's TCP/IP engine stays unused: socket 0 runs in MACRAW mode with all 16 KB + 16 KB of
// buffer memory and moves raw Ethernet frames; the other seven sockets get no memory.
//
//   struct Pins {                                   // the board's chip select, and more as wired
//       static void select(bool active) noexcept;   // SCSn low while active
//       static void delay_ms(std::uint32_t ms) noexcept;   // at least ms
//       static void reset(bool active) noexcept;    // optional: RSTn low while active
//       static bool interrupt() noexcept;           // optional: true while INTn is low
//   };
//   using Spi = stm32h5::SpiMaster<SpiId::Spi1, {.kernel_hz = board::pll1_q_hz, .max_bus_hz = 25'000'000}>;
//   net::PacketPool<32> pool;
//   rtos::devices::W5500<Spi, Pins, net::PacketPool<32>> ethernet{pool, mac};
//   ethernet.init();  stack.attach(ethernet);
//   // every 100..500 ms, in the network thread: ethernet.poll_link()
//
// The interface is the one of the MCU's own MAC (stm32/ethernet.hpp): init(), poll_link(),
// link_up(), transmit(), receive(), speed_mbps(), full_duplex(). What the hardware makes different:
//   * frames are copied over SPI in transmit() and receive(), in the network thread; a pool buffer
//     is free again when transmit() returns
//   * the interrupt handler only wakes the network thread (the registers are behind the SPI):
//     there is no irq() to call; the pin's falling edge is the event
//   * receive() returns an empty reference after rx_burst frames although more may wait; pending()
//     says so, and Stack::next_deadline() keeps the network thread from sleeping
//   * no interrupt on a link change: poll_link() reads the PHY
//
// Interrupt pin: INTn is low until every event is cleared. receive() clears and serves events until
// the pin is high again, so the edge of the next event is never missed. With interrupt() an idle
// poll costs no SPI transfer; without the pin every poll reads Sn_IR (4 bytes) and the thread has to
// poll at an interval of its own.
//
// Transmit: a SEND command transmits all bytes between TX_RD and TX_WR as one frame, so one SEND is
// in flight at a time. The frames behind it are written to the transmit memory at once and only
// their end pointers are queued; SENDOK starts the next one. The chip is not said to pad short
// frames: they are padded to 60 bytes here.
//
// Receive: the chip puts a 2-byte length (itself included) in front of each frame. A length that
// cannot be right means the pointers are out of step: the socket is closed and opened again.
//
// Addresses: the pointers count 16 bits freely and the chip maps them into the buffer, also within
// one access, so ring wrap-around needs nothing here (datasheet 4.2, Sn_TX_WR and Sn_RX_RD).
//
// Recovery: poll_link() checks VERSIONR and the socket state. A chip that lost its set-up (supply
// dip, reset line) is set up again, as after an SPI transfer that failed; a SEND that does not end
// between two polls reopens the socket. Frames in the chip are lost then, the protocols above repeat them.
//
// One thread (the network thread) makes all calls, init() included. If another device shares the
// bus, its driver has to run in that thread too.
#pragma once

#include <algorithm>
#include <array>
#include <concepts>
#include <contracts>
#include <cstddef>
#include <cstdint>
#include <span>

#include "rtos/app_config.hpp"
#include "rtos/devices/spi.hpp"
#include "rtos/net/address.hpp"
#include "rtos/net/bytes.hpp"
#include "rtos/net/packet.hpp"

namespace rtos::devices {

struct W5500Config {
    std::size_t tx_frames = rtos::config::w5500::tx_frames;
    std::size_t rx_burst = rtos::config::w5500::rx_burst;
    W5500Filter filter = rtos::config::w5500::filter;
    /// Datasheet 5.5.4: 33.3 MHz are guaranteed, 80 MHz the theoretical design speed. A board that
    /// has been measured at more raises this.
    std::uint32_t max_spi_hz = 33'333'334;
    std::uint32_t spi_timeout_us = 100'000;  ///< per transfer (1520 bytes at 1 MHz: 12 ms, plus preemption)
};

struct W5500Stats {
    std::uint32_t rx_frames = 0;
    std::uint32_t tx_frames = 0;    ///< sent (SENDOK)
    std::uint32_t tx_busy = 0;      ///< refused: transmit memory or frame queue full
    std::uint32_t rx_no_buffer = 0; ///< pool empty: the frame waited in the chip
    std::uint32_t rx_errors = 0;    ///< impossible length: socket reopened
    std::uint32_t tx_stuck = 0;     ///< SEND without SENDOK: socket reopened
    std::uint32_t recoveries = 0;   ///< chip set up again
    std::uint32_t spi_errors = 0;   ///< transfer timed out or a command was not accepted
};

namespace w5500 {

/// Register blocks (datasheet 2.2.2, BSB[4:0]): common, and the three of socket 0.
enum class Block : std::uint8_t { Common = 0, Socket = 1, Tx = 2, Rx = 3 };
inline constexpr std::uint8_t sockets = 8;
/// The register block of socket n.
[[nodiscard]] constexpr Block socket_block(std::uint8_t n) noexcept { return static_cast<Block>(4u * n + 1u); }

/// The 3-byte head of an SPI frame (2.2): offset address, BSB[7:3], RWB [2], OM[1:0] = 00 (the
/// chip select ends the data).
[[nodiscard]] constexpr std::array<std::byte, 3> head(Block block, std::uint16_t address, bool write) noexcept {
    return {static_cast<std::byte>(address >> 8), static_cast<std::byte>(address),
            static_cast<std::byte>(static_cast<unsigned>(block) << 3 | (write ? 4u : 0u))};
}

// common registers (4.1)
inline constexpr std::uint16_t mr = 0x0000, shar = 0x0009, ir = 0x0015, imr = 0x0016, simr = 0x0018, phycfgr = 0x002E,
                               versionr = 0x0039;
inline constexpr std::uint8_t mr_rst = 0x80, mr_pb = 0x10;  // reset; ping block
inline constexpr std::uint8_t phy_lnk = 0x01, phy_spd = 0x02, phy_dpx = 0x04;
inline constexpr std::uint8_t version = 0x04;
// socket registers (4.2)
inline constexpr std::uint16_t sn_mr = 0x0000, sn_cr = 0x0001, sn_ir = 0x0002, sn_sr = 0x0003, sn_rxbuf_size = 0x001E,
                               sn_tx_wr = 0x0024, sn_rx_rsr = 0x0026, sn_rx_rd = 0x0028, sn_imr = 0x002C;
inline constexpr std::uint8_t sn_mr_mfen = 0x80, sn_mr_mmb = 0x20, sn_mr_macraw = 0x04;
inline constexpr std::uint8_t cr_open = 0x01, cr_close = 0x10, cr_send = 0x20, cr_recv = 0x40;
inline constexpr std::uint8_t ir_recv = 0x04, ir_sendok = 0x10;
inline constexpr std::uint8_t sr_macraw = 0x42;

inline constexpr std::uint16_t buffer_bytes = 16 * 1024;  ///< each way, all of it for socket 0
inline constexpr std::size_t min_frame = 60;              ///< 802.3 without the FCS
inline constexpr std::size_t max_frame = 1518;            ///< with a VLAN tag, without the FCS
// 5.5.1: RSTn low for at least 500 us, the PLL locks within 1 ms after it
inline constexpr std::uint32_t reset_low_ms = 1, after_reset_ms = 2;

/// Sn_MR for a filter. MFEN passes the own address and broadcast; multicast passes it too unless
/// MMB blocks it.
[[nodiscard]] constexpr std::uint8_t socket_mode(W5500Filter f) noexcept {
    switch (f) {
        case W5500Filter::own: return sn_mr_macraw | sn_mr_mfen | sn_mr_mmb;
        case W5500Filter::multicast: return sn_mr_macraw | sn_mr_mfen;
        case W5500Filter::all: break;
    }
    return sn_mr_macraw;
}

}  // namespace w5500

template <class P>
concept W5500Pins = requires(bool active, std::uint32_t ms) {
    P::select(active);
    P::delay_ms(ms);
};

template <SpiBus Spi, W5500Pins Pins, net::PacketAllocator Pool, W5500Config C = {}>
class W5500 {
    static_assert(C.max_spi_hz <= 80'000'000, "W5500: SCLK at most 80 MHz");
    static_assert(Spi::bus_hz <= C.max_spi_hz, "W5500: SCLK above max_spi_hz (33.3 MHz are guaranteed)");
    static_assert(C.tx_frames >= 1 && C.tx_frames <= 255 && C.rx_burst >= 1);

    static constexpr bool has_reset = requires { Pins::reset(true); };
    static constexpr bool has_interrupt = requires { { Pins::interrupt() } -> std::convertible_to<bool>; };
    using Block = w5500::Block;

public:
    static constexpr W5500Config config = C;

    W5500(Pool& pool, net::MacAddress mac) noexcept : pool_(pool), mac_(mac) {}
    W5500(const W5500&) = delete;
    W5500& operator=(const W5500&) = delete;

    /// Reset (by the pin if wired, then by software), identify, set up. The SPI and the pins are
    /// ready. False: no W5500 answers or it does not open the socket; poll_link() tries again.
    [[nodiscard]] bool init() noexcept {
        configured_ = false;
        link_ = false;
        Pins::select(false);
        if constexpr (has_reset) {
            Pins::reset(true);
            Pins::delay_ms(w5500::reset_low_ms);
            Pins::reset(false);
        }
        Pins::delay_ms(w5500::after_reset_ms);
        if (!identify()) {
            return false;
        }
        if (!write8(Block::Common, w5500::mr, w5500::mr_rst)) {
            return false;
        }
        std::uint8_t mode = w5500::mr_rst;
        for (int tries = 0; (mode & w5500::mr_rst) != 0; ++tries) {  // clears itself
            if (tries == 10) {
                return false;
            }
            Pins::delay_ms(1);
            if (!read8(Block::Common, w5500::mr, mode)) {
                return false;
            }
        }
        return configure();
    }

    /// Reads the PHY's link state and checks the chip (see "Recovery" above); every 100..500 ms.
    /// Returns link_up().
    bool poll_link() noexcept {
        if (!identify()) {
            ++stats_.recoveries;
            (void)init();  // resets: the link comes back by a later poll
            return false;
        }
        std::uint8_t state = 0;
        if (!configured_ || !read8(Block::Socket, w5500::sn_sr, state) || state != w5500::sr_macraw) {
            ++stats_.recoveries;
            if (!configure()) {
                link_ = false;
                return false;
            }
        }
        service_events();
        if (queued_ != 0 && watching_ && watched_ == stats_.tx_frames) {
            ++stats_.tx_stuck;
            (void)open_socket();
        }
        watching_ = queued_ != 0;
        watched_ = stats_.tx_frames;

        std::uint8_t phy = 0;
        if (!configured_ || !read8(Block::Common, w5500::phycfgr, phy)) {
            link_ = false;
            return false;
        }
        const bool up = (phy & w5500::phy_lnk) != 0;
        if (!up && link_) {
            (void)open_socket();  // drops what was to be sent on the old link
        }
        link_ = up;
        fast_ = (phy & w5500::phy_spd) != 0;
        duplex_ = (phy & w5500::phy_dpx) != 0;
        return link_;
    }

    // ---- NetDriver ------------------------------------------------------------------------

    [[nodiscard]] net::MacAddress mac() const noexcept { return mac_; }
    [[nodiscard]] bool link_up() const noexcept { return link_; }

    /// Copies the frame into the chip. False: no link, or the transmit memory or the queue is full.
    bool transmit(net::PacketRef frame) noexcept {
        contract_assert(frame && frame->size() >= 14 && frame->size() <= w5500::max_frame);
        if (!configured_ || !link_) {
            return false;
        }
        if (queued_ != 0) {
            service_events();
        }
        const std::size_t size = frame->size();
        const std::size_t wire = std::max(size, w5500::min_frame);
        const auto used = static_cast<std::uint16_t>(tx_end_ - tx_begin_);
        if (queued_ == C.tx_frames || used + wire > w5500::buffer_bytes) {
            ++stats_.tx_busy;
            return false;
        }
        static constexpr std::array<std::byte, w5500::min_frame> zeros{};
        Pins::select(true);
        const bool written = send(w5500::head(Block::Tx, tx_end_, true)) && send(frame->bytes()) &&
                             (wire == size || send(std::span{zeros}.first(wire - size)));
        Pins::select(false);
        if (!written) {
            return failed();
        }
        tx_end_ = static_cast<std::uint16_t>(tx_end_ + wire);
        ends_[(first_ + queued_) % C.tx_frames] = tx_end_;
        ++queued_;
        return queued_ > 1 || start_send();
    }

    /// The next received frame, or empty (then also the interrupt pin is high, unless pending()).
    [[nodiscard]] net::PacketRef receive() noexcept {
        if (burst_ == C.rx_burst) {
            burst_ = 0;
            return {};
        }
        // Each pass serves what the chip reports at the moment; events that come in meanwhile need
        // another one. The limit only matters for an interrupt line stuck at low.
        for (int pass = 0; pass < 8 && configured_; ++pass) {
            if (rx_bytes_ == 0 && !fetch_received()) {
                if (interrupt_active()) {
                    continue;
                }
                break;
            }
            if (rx_bytes_ == 0) {
                continue;
            }
            net::PacketRef frame = pool_.allocate(0);
            if (!frame) {
                ++stats_.rx_no_buffer;
                break;  // the frame stays in the chip: pending()
            }
            if (read_frame(*frame)) {
                ++burst_;
                ++stats_.rx_frames;
                return frame;
            }
        }
        burst_ = 0;
        return {};
    }

    /// Received frames wait (rx_burst reached, or the pool was empty): poll again soon.
    [[nodiscard]] bool pending() const noexcept { return configured_ && (rx_more_ || interrupt_active()); }

    // ---- state ----------------------------------------------------------------------------

    [[nodiscard]] std::uint32_t speed_mbps() const noexcept { return fast_ ? 100 : 10; }
    [[nodiscard]] bool full_duplex() const noexcept { return duplex_; }
    [[nodiscard]] const W5500Stats& stats() const noexcept { return stats_; }
    /// Frames in the chip that are not on the wire yet.
    [[nodiscard]] std::size_t tx_queued() const noexcept { return queued_; }

private:
    // ---- SPI ------------------------------------------------------------------------------

    static bool send(std::span<const std::byte> bytes) noexcept { return Spi::write(bytes, C.spi_timeout_us); }

    bool failed() noexcept {
        ++stats_.spi_errors;
        configured_ = false;  // poll_link() sets the chip up again
        return false;
    }

    /// Registers: head and data in one transfer.
    template <std::size_t N>
    bool read_registers(Block block, std::uint16_t address, std::array<std::byte, N>& out) noexcept {
        std::array<std::byte, 3 + N> tx{}, rx{};
        std::ranges::copy(w5500::head(block, address, false), tx.begin());
        Pins::select(true);
        const bool ok = Spi::transfer(std::span<const std::byte>{tx}, std::span<std::byte>{rx}, C.spi_timeout_us);
        Pins::select(false);
        std::copy_n(rx.begin() + 3, N, out.begin());
        return ok || failed();
    }
    template <std::size_t N>
    bool write_registers(Block block, std::uint16_t address, const std::array<std::byte, N>& data) noexcept {
        std::array<std::byte, 3 + N> tx{};
        std::ranges::copy(w5500::head(block, address, true), tx.begin());
        std::ranges::copy(data, tx.begin() + 3);
        Pins::select(true);
        const bool ok = send(tx);
        Pins::select(false);
        return ok || failed();
    }
    bool read8(Block block, std::uint16_t address, std::uint8_t& value) noexcept {
        std::array<std::byte, 1> b{};
        const bool ok = read_registers(block, address, b);
        value = std::to_integer<std::uint8_t>(b[0]);
        return ok;
    }
    bool write8(Block block, std::uint16_t address, std::uint8_t value) noexcept {
        return write_registers(block, address, std::array{std::byte{value}});
    }
    bool read16(std::uint16_t address, std::uint16_t& value) noexcept {
        std::array<std::byte, 2> b{};
        const bool ok = read_registers(Block::Socket, address, b);
        value = net::load_be16(b.data());
        return ok;
    }
    bool write16(std::uint16_t address, std::uint16_t value) noexcept {
        std::array<std::byte, 2> b{};
        net::store_be16(b.data(), value);
        return write_registers(Block::Socket, address, b);
    }
    /// Sn_CR: the chip clears the register when it has taken the command (4.2).
    bool command(std::uint8_t cmd) noexcept {
        if (!write8(Block::Socket, w5500::sn_cr, cmd)) {
            return false;
        }
        for (int tries = 0; tries < 1000; ++tries) {
            std::uint8_t busy = 0;
            if (!read8(Block::Socket, w5500::sn_cr, busy)) {
                return false;
            }
            if (busy == 0) {
                return true;
            }
        }
        return failed();
    }

    // ---- set-up ---------------------------------------------------------------------------

    /// VERSIONR; repeated, because a chip without a reset line may have just got its supply.
    bool identify() noexcept {
        for (int tries = 0; tries < 3; ++tries) {
            if (tries != 0) {
                Pins::delay_ms(1);
            }
            std::array<std::byte, 1> id{};
            if (read_registers(Block::Common, w5500::versionr, id) && id[0] == std::byte{w5500::version}) {
                return true;
            }
        }
        return false;
    }

    bool configure() noexcept {
        std::array<std::byte, 6> address{};
        mac_.store(address.data());
        // In MACRAW the chip's own protocols must stay quiet: no address, ping blocked.
        bool ok = write8(Block::Common, w5500::mr, w5500::mr_pb) &&
                  write_registers(Block::Common, w5500::shar, address) && write8(Block::Common, w5500::imr, 0);
        // Sn_RXBUF_SIZE, Sn_TXBUF_SIZE in KB; the others first, so the sum is never above 16
        for (std::uint8_t n = w5500::sockets; ok && n-- > 0;) {
            const std::byte kb{static_cast<unsigned char>(n == 0 ? w5500::buffer_bytes / 1024 : 0)};
            ok = write_registers(w5500::socket_block(n), w5500::sn_rxbuf_size, std::array{kb, kb});
        }
        return ok && write8(Block::Common, w5500::simr, 0x01) && open_socket();
    }

    /// Closes socket 0 and opens it in MACRAW: both rings empty.
    bool open_socket() noexcept {
        configured_ = false;
        rx_more_ = false;
        rx_bytes_ = 0;
        queued_ = 0;
        first_ = 0;
        watching_ = false;
        std::uint8_t state = 0;
        if (!command(w5500::cr_close) || !write8(Block::Socket, w5500::sn_ir, 0xFF) ||
            !write8(Block::Socket, w5500::sn_imr, w5500::ir_recv | w5500::ir_sendok) ||
            !write8(Block::Socket, w5500::sn_mr, w5500::socket_mode(C.filter)) || !command(w5500::cr_open) ||
            !read8(Block::Socket, w5500::sn_sr, state) || state != w5500::sr_macraw ||
            !read16(w5500::sn_tx_wr, tx_begin_) || !read16(w5500::sn_rx_rd, rx_rd_)) {
            return false;
        }
        tx_end_ = tx_begin_;
        configured_ = true;
        return true;
    }

    // ---- events ---------------------------------------------------------------------------

    [[nodiscard]] static bool interrupt_active() noexcept {
        if constexpr (has_interrupt) {
            return Pins::interrupt();
        } else {
            return false;
        }
    }

    /// Reads and clears Sn_IR. The bits are cleared before RX_RSR is read: a frame that arrives
    /// in between sets RECV again.
    void service_events() noexcept {
        if (!configured_ || (has_interrupt && !interrupt_active())) {
            return;
        }
        std::uint8_t events = 0;
        if (!read8(Block::Socket, w5500::sn_ir, events) || events == 0 ||
            !write8(Block::Socket, w5500::sn_ir, events)) {
            return;
        }
        if ((events & w5500::ir_recv) != 0) {
            rx_more_ = true;
        }
        if ((events & w5500::ir_sendok) != 0 && queued_ != 0) {
            tx_begin_ = ends_[first_];
            first_ = (first_ + 1) % C.tx_frames;
            --queued_;
            ++stats_.tx_frames;
            if (queued_ != 0) {
                (void)start_send();
            }
        }
    }

    /// SEND for the oldest queued frame.
    bool start_send() noexcept { return write16(w5500::sn_tx_wr, ends_[first_]) && command(w5500::cr_send); }

    // ---- receive --------------------------------------------------------------------------

    /// Sets rx_bytes_ from RX_RSR if frames have been reported; false: none.
    bool fetch_received() noexcept {
        service_events();
        if (!rx_more_ || !configured_) {
            return false;
        }
        // 16 bits that change while they are read: until two reads agree (4.2, Sn_RX_RSR)
        std::uint16_t size = 0, again = 0;
        if (!read16(w5500::sn_rx_rsr, size)) {
            return false;
        }
        while (size != 0) {
            if (!read16(w5500::sn_rx_rsr, again)) {
                return false;
            }
            if (again == size) {
                break;
            }
            size = again;
        }
        rx_bytes_ = size;
        rx_more_ = size != 0;
        return true;
    }

    bool read_frame(net::PacketBuffer& frame) noexcept {
        std::array<std::byte, 2> prefix{};
        Pins::select(true);
        bool ok = send(w5500::head(Block::Rx, rx_rd_, false)) && Spi::read(prefix, std::byte{0}, C.spi_timeout_us);
        const std::uint16_t total = net::load_be16(prefix.data());
        const bool plausible = total >= 2 + 14 && total <= 2 + w5500::max_frame && total <= rx_bytes_;
        if (ok && plausible) {
            const std::size_t size = total - 2u;
            ok = Spi::read(std::span{frame.append(size), size}, std::byte{0}, C.spi_timeout_us);
        }
        Pins::select(false);
        if (!ok) {
            return failed();
        }
        if (!plausible) {
            ++stats_.rx_errors;
            (void)open_socket();
            return false;
        }
        rx_rd_ = static_cast<std::uint16_t>(rx_rd_ + total);
        rx_bytes_ = static_cast<std::uint16_t>(rx_bytes_ - total);
        return write16(w5500::sn_rx_rd, rx_rd_) && command(w5500::cr_recv);  // the space is free again
    }

    Pool& pool_;
    net::MacAddress mac_;
    bool configured_ = false;
    bool link_ = false;
    bool fast_ = false;
    bool duplex_ = false;
    // receive: rx_bytes_ of the last RX_RSR not read yet; rx_more_: there may be more
    bool rx_more_ = false;
    std::uint16_t rx_rd_ = 0;
    std::uint16_t rx_bytes_ = 0;
    std::size_t burst_ = 0;
    // transmit: the frames between tx_begin_ and tx_end_ are in the chip's memory, ends_ their ends
    std::uint16_t tx_begin_ = 0;
    std::uint16_t tx_end_ = 0;
    std::array<std::uint16_t, C.tx_frames> ends_{};
    std::size_t first_ = 0;
    std::size_t queued_ = 0;
    // poll_link(): a frame was in flight at the last poll, and how many had been sent
    bool watching_ = false;
    std::uint32_t watched_ = 0;
    W5500Stats stats_{};
};

}  // namespace rtos::devices
