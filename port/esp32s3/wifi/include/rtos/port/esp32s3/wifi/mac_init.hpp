// SPDX-License-Identifier: MIT
//
// The Wi-Fi MAC's set-up in rto5s's own code (docs/esp32s3-wifi-open.md, phase 3): what
// esp_wifi_init / esp_wifi_start / esp_wifi_set_promiscuous leave in the MAC, without libpp and
// libnet80211. The PHY is started before (Adapter::start_radio: libphy until phase 4).
//
// Source: the QEMU trace of the libraries' start-up (esp32s3_wifi_datapath, 2026-12-14), the
// functions named per step below, and the register state the libraries leave on the board
// (docs/esp32s3-wifi-hw/mac.md, "Own set-up"). Where the libraries read, modify and write a
// register, the step sets or clears the bits they changed; the rest stays as the reset left it.
// Not taken over: the libraries' crypto control bit 16 (it discards protected unicast frames,
// datapath.hpp), and the RX descriptor list (MAC 0x088 = 0: Datapath::take_over sets its own).
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

/// libphy: the PHY half of hal_mac_disable_low_rate (AGC 0x860/0x87C; phase 4 replaces it).
extern "C" void phy_disable_low_rate();

namespace rtos::port::esp32s3::wifi::mac_init {

inline constexpr std::uintptr_t mac = 0x6003'3000;
inline constexpr std::uintptr_t mac2 = 0x6003'4000;
inline constexpr std::uintptr_t wdev = 0x6003'5000;

enum class Op : std::uint8_t {
    write,     ///< register = set
    modify,    ///< register = (register & ~clear) | set
    wait_set,  ///< until (register & set) == set
};

struct Step {
    std::uintptr_t address;
    Op op;
    std::uint32_t clear;
    std::uint32_t set;
};
constexpr Step write(std::uintptr_t a, std::uint32_t v) noexcept { return {a, Op::write, 0, v}; }
constexpr Step modify(std::uintptr_t a, std::uint32_t clear, std::uint32_t set) noexcept {
    return {a, Op::modify, clear, set};
}
constexpr Step set(std::uintptr_t a, std::uint32_t bits) noexcept { return {a, Op::modify, 0, bits}; }
constexpr Step clear(std::uintptr_t a, std::uint32_t bits) noexcept { return {a, Op::modify, bits, 0}; }
constexpr Step wait_set(std::uintptr_t a, std::uint32_t bits) noexcept { return {a, Op::wait_set, 0, bits}; }

/// Interrupts the libraries enable (hal_init, MAC 0xC34): TX done 7, collisions 8, TX timeout 19,
/// RX 5/14/24, and the rest of their set.
inline constexpr std::uint32_t interrupt_enable = 0x19A8'79E0u;
/// MAC 0x800/0x804 as hal_crypto_init leaves them, without bit 16 (datapath.hpp)
inline constexpr std::uint32_t crypto_control = 0x0002'0000u;

/// The set-up up to the address filters, in the libraries' order. Every read-modify-write keeps
/// the bits the libraries keep: the board's reset values are not QEMU's zeros (board, 2026-12-14:
/// with plain ORs MAC 0x0D8..0x0E4 kept bits 8 and 11 and 0x118 bit 22 of their reset values,
/// and the radio heard one beacon in 13 channels instead of dozens). The masks are those of
/// the functions named, read from their machine code.
inline constexpr std::array init_steps{
    // pm_attach: hal_set_sta_tsf_wakeup (WDEV 0x028 bit 29), WDEV 0x02C bit 0
    clear(wdev + 0x028, 1u << 29),
    set(wdev + 0x02C, 1u << 0),
    // wifi_reset_mac (after the SYSCON pulse, Adapter::start_radio): reception off
    clear(mac + 0x084, 1u << 31),
    // hal_mac_init: TX blocks running
    clear(mac + 0xCA0, 0x00FF'1000u),
    // hal_init: MAC on, wait until it reports ready; interrupts off and cleared
    set(mac + 0xD14, 1u << 1),
    wait_set(mac + 0xD14, 1u << 0),
    write(mac + 0xC34, 0),
    write(mac + 0xC40, 0xFFFF'FFFFu),
    // mac_txrx_init
    set(mac + 0xC6C, 0x8080'A100u),
    modify(mac + 0x0D8, 0x20, 0x40),
    modify(mac + 0x0DC, 0x20, 0x40),
    modify(mac + 0x0E0, 0x20, 0x40),
    modify(mac + 0x0E4, 0x20, 0x40),
    set(mac + 0xC74, 0x08),
    clear(mac + 0x100, 0xFFFF'0000u),
    clear(mac + 0x104, 0xFFFF'0000u),
    clear(mac + 0x108, 0xFFFF'0000u),
    clear(mac + 0x10C, 0xFFFF'0000u),
    set(mac + 0x100, 0x0500'0000u),
    set(mac + 0x104, 0x0500'0000u),
    set(mac + 0xC6C, 0x0000'0200u),
    clear(mac + 0x114, 0xF0),
    modify(mac + 0x118, 0x0FF0'0000u, 0x81B0'0000u),
    set(mac + 0xC78, 0x03),
    modify(mac + 0xC10, 0xFFF, 0xC000'00F0u),
    modify(mac + 0xC14, 0xFFF, 0xF0),
    modify(mac + 0xC18, 0xFFF, 0xF0),
    modify(mac + 0xC94, 0xF0, 0x40),
    set(mac + 0xC54, 0xFFFF'0000u),
    clear(mac + 0xC88, 0x0F00'0000u),
    set(mac + 0x2B8, 0x02),
    clear(mac + 0x084, 1u << 31),
    // hal_init per RX queue: policy bits 0 and 2 on, bits 8 and 11 off; hal_mac_rx_set_policy:
    // the BSSID/address filter slots 0..2 off (mask word bit 16)
    modify(mac + 0x0D8, 0x900, 0x05),
    modify(mac + 0x0DC, 0x900, 0x05),
    modify(mac + 0x0E0, 0x900, 0x05),
    modify(mac + 0x0E4, 0x900, 0x05),
    clear(mac + 0x024, 1u << 16),
    clear(mac + 0x064, 1u << 16),
    clear(mac + 0x02C, 1u << 16),
    clear(mac + 0x06C, 1u << 16),
    clear(mac + 0x034, 1u << 16),
    clear(mac + 0x074, 1u << 16),
    // mac_rxbuf_init: the DMA window (MAC 0xC64) and buffer limits. No RX list yet (MAC 0x088 =
    // 0): Datapath::take_over() sets its own; whatever the register holds after the reset is no
    // list (board, 2026-12-14: a stale value made take_over() adopt descriptors at 0x1155xxxx).
    modify(mac + 0xC5C, 0x000F'FFFFu, 0x000F'8000u),
    modify(mac + 0xC60, 0x000F'FFFFu, 0x0008'4000u),
    modify(mac + 0xC64, 0xFFF0'0000u, 0x3FC0'0000u),
    clear(mac + 0x080, 0xFF),
    write(mac + 0x088, 0),
    // mac_last_rxbuf_init: the RX classification table (frame types to queues)
    write(mac + 0x120, 0x0002'3006u),
    write(mac + 0x13C, 0x0000'0608u),
    write(mac + 0x158, 0x0000'FFFFu),
    write(mac + 0x124, 0x0002'3006u),
    write(mac + 0x140, 0x0000'0808u),
    write(mac + 0x15C, 0x0000'FFFFu),
    write(mac + 0x128, 0x0002'3006u),
    write(mac + 0x144, 0x0000'8E88u),
    write(mac + 0x160, 0x0000'FFFFu),
    write(mac + 0x12C, 0x0002'301Cu),
    write(mac + 0x148, 0x4400'4300u),
    write(mac + 0x164, 0xFFFF'FFFFu),
    write(mac + 0x130, 0x0002'301Cu),
    write(mac + 0x14C, 0x4300'4400u),
    write(mac + 0x168, 0xFFFF'FFFFu),
    write(mac + 0x134, 0x0002'3011u),
    write(mac + 0x150, 0x0000'0001u),
    write(mac + 0x16C, 0x0000'00FFu),
    modify(mac + 0x11C, 0x3F7E, 0x3F7E),
    set(mac + 0x09C, 0x0800'0000u),
    // hal_mac_rate_autoack_init, hal_mac_disable_low_rate (its PHY half: start()): ACK rates
    write(mac + 0x418, 0),
    write(mac + 0x40C, 0x1919'1919u),
    write(mac + 0x410, 0x0009'0A0Bu),
    write(mac + 0x414, 0x0005'0100u),
    write(mac + 0x404, 0x0009'0A0Bu),
    write(mac + 0x408, 0x0005'0100u),
    // hal_crypto_init (bit 16 left out), key table empty
    write(mac + 0x800, crypto_control),
    write(mac + 0x804, crypto_control),
    write(mac + 0x808, 0),
    write(mac + 0x80C, 0),
    write(mac + 0x810, 0),
    set(mac + 0x840, 0x19),
    // hal_attenna_init: the eight TX queues' antenna word (MAC2 0x314 - 76q: bits 4..0 off,
    // bit 5 on) and MAC 0x2A8 (bits 2..0 off, bit 5 on)
    modify(mac2 + 0x314, 0x1F, 0x20),
    modify(mac2 + 0x2C8, 0x1F, 0x20),
    modify(mac2 + 0x27C, 0x1F, 0x20),
    modify(mac2 + 0x230, 0x1F, 0x20),
    modify(mac2 + 0x1E4, 0x1F, 0x20),
    modify(mac2 + 0x198, 0x1F, 0x20),
    modify(mac2 + 0x14C, 0x1F, 0x20),
    modify(mac2 + 0x100, 0x1F, 0x20),
    modify(mac + 0x2A8, 0x07, 0x20),
    // hal_init: interrupt enable, then the RX DMA's options
    write(mac + 0xC34, interrupt_enable),
    set(mac + 0xC6C, 0x1000'0000u),
    modify(mac + 0x09C, 0x0000'FFFFu, 0x0010'0201u),
    // hal_timer_update_by_rtc (WDEV 0x058 bits 17..0: the value the libraries computed on the
    // board and in QEMU), hal_coex_pti_init, hal_set_rx_active_pti/hal_set_rx_ack_pti (MAC 0x2AC
    // bits 7..0), hal_set_wifi_default_pti (WDEV 0x094 bits 11..8): priorities 0
    set(wdev + 0x024, 0x0200'0000u),
    modify(wdev + 0x058, 0x0003'FFFFu, 0x0002'D2D2u),
    set(wdev + 0x084, 0x02),
    clear(mac + 0x2AC, 0xFF),
    clear(wdev + 0x094, 0xF00),
};

/// After the address filters: station TSF, monitor mode (hal_sniffer_enable,
/// hal_sniffer_set_promis_misc_pkt, hal_sniffer_rx_set_promis): every frame reaches RX queue 3.
/// Reception stays off (ic_enable_rx): Datapath::take_over() turns it on with its own list.
inline constexpr std::array promiscuous_steps{
    set(wdev + 0x028, 0x9800'0000u),           // hal_enable_sta_tsf
    modify(mac + 0x0E4, 0x0F, 0x80E0),         // hal_sniffer_enable
    modify(mac + 0x0F4, 0xFF00, 0xFF),         // hal_sniffer_set_promis_misc_pkt
    modify(mac + 0x0F8, 0xFF00, 0xFF),
    clear(mac + 0x10C, 0xFFFF'0000u),          // hal_sniffer_rx_set_promis
    clear(mac + 0x100, 0x04),
    clear(mac + 0x104, 0x04),
};

/// Address filter slot n (0 station, 1 SoftAP; hal_mac_set_addr): the address in MAC 0x040 + 8n
/// (bytes 0..3) and 0x044 + 8n (bytes 4..5), all bits compared (0x060 + 8n, 0x064 + 8n), bit 16
/// of 0x064 + 8n turns the slot on. The station's slot is the BSSID filter's address as well
/// while no BSS is joined (hal_mac_set_bssid: 0x000/0x004, mask 0x020/0x024).
struct AddressWords {
    std::uint32_t low;
    std::uint32_t high;
};
[[nodiscard]] constexpr AddressWords address_words(const std::array<std::uint8_t, 6>& a) noexcept {
    return {static_cast<std::uint32_t>(a[0]) | static_cast<std::uint32_t>(a[1]) << 8 |
                static_cast<std::uint32_t>(a[2]) << 16 | static_cast<std::uint32_t>(a[3]) << 24,
            static_cast<std::uint32_t>(a[4]) | static_cast<std::uint32_t>(a[5]) << 8};
}
inline constexpr std::uint32_t slot_mask_high = 0x0000'FFFFu;
inline constexpr std::uint32_t slot_on = 1u << 16;

namespace detail {
inline std::uint32_t read(std::uintptr_t a) noexcept { return *reinterpret_cast<volatile std::uint32_t*>(a); }
inline void write(std::uintptr_t a, std::uint32_t v) noexcept { *reinterpret_cast<volatile std::uint32_t*>(a) = v; }
template <std::size_t N>
bool run(const std::array<Step, N>& steps) noexcept {
    for (const Step& s : steps) {
        switch (s.op) {
            case Op::write: write(s.address, s.set); break;
            case Op::modify: write(s.address, (read(s.address) & ~s.clear) | s.set); break;
            case Op::wait_set: {
                unsigned n = 0;
                while ((read(s.address) & s.set) != s.set) {
                    if (++n == 1'000'000) {
                        return false;
                    }
                }
                break;
            }
        }
    }
    return true;
}
}  // namespace detail

/// Sets the MAC up for a station in monitor mode with the station's and the SoftAP's address
/// (efuse MAC types 0 and 1). Call after Adapter::start_radio(), before Datapath::take_over().
/// False if the MAC does not report ready (MAC 0xD14 bit 0).
inline bool start(const std::array<std::uint8_t, 6>& station, const std::array<std::uint8_t, 6>& softap) noexcept {
    phy_disable_low_rate();  // hal_mac_disable_low_rate calls it before its MAC writes
    if (!detail::run(init_steps)) {
        return false;
    }
    const AddressWords sta = address_words(station);
    const AddressWords ap = address_words(softap);
    detail::write(mac + 0x040, sta.low);
    detail::write(mac + 0x044, sta.high);
    detail::write(mac + 0x060, 0xFFFF'FFFFu);
    detail::write(mac + 0x064, slot_mask_high | slot_on);
    detail::write(mac + 0x048, ap.low);
    detail::write(mac + 0x04C, ap.high);
    detail::write(mac + 0x068, 0xFFFF'FFFFu);
    detail::write(mac + 0x06C, slot_mask_high);  // the SoftAP slot stays off
    detail::write(mac + 0x000, sta.low);         // hal_mac_set_bssid
    detail::write(mac + 0x004, sta.high);
    detail::write(mac + 0x020, 0xFFFF'FFFFu);
    detail::write(mac + 0x024, slot_mask_high | slot_on);
    detail::write(mac + 0x814, 0);  // hal_crypto_disable: no key entry valid
    return detail::run(promiscuous_steps);
}

/// Turns the SoftAP's address filter slot (1, set by start()) on or off: on, the MAC receives
/// frames to the SoftAP's address as its own and acknowledges them (an access point of the own
/// upper MAC, rtos::wifi::Dual). start() leaves it off.
inline void softap_address_filter(bool on) noexcept {
    detail::write(mac + 0x06C, slot_mask_high | (on ? slot_on : 0));
}

}  // namespace rtos::port::esp32s3::wifi::mac_init
