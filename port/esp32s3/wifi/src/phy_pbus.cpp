// SPDX-License-Identifier: MIT
//
// The pbus memory's contents in rto5s's own code (docs/esp32s3-wifi-open.md, phase 4; facts in
// docs/esp32s3-wifi-hw/phy.md, "pbus memory"). It replaces libphy's function of the same name
// (port/esp32s3/wifi/phy/replaced.txt).
#include <array>
#include <cstdint>
#include <initializer_list>

extern "C" void save_pbus_reg() noexcept;

namespace {
volatile std::uint32_t& reg(std::uintptr_t a) noexcept { return *reinterpret_cast<volatile std::uint32_t*>(a); }
inline constexpr std::uintptr_t fe = 0x6000'6000;

/// One sequence of pbus words: the register (FE 0x0E0..0x0F4) and half (`shift` 0 or 16) that
/// gets its first and last index in the memory, and the words.
struct Group {
    std::uint16_t reg;
    std::uint8_t shift;
    std::uint8_t count;
    std::array<std::uint32_t, 8> words;
};

/// libphy's twelve sequences, in their order: the memory is filled from index 0 up.
constexpr std::array<Group, 12> groups{{
    {0x0E0, 0, 4, {0x0007'09FF, 0x0017'13FF, 0x00F5'0000, 0x00F6'0000}},
    {0x0E0, 16, 3, {0x0004'01FF, 0x0018'01FF, 0x0014'01FF}},
    {0x0E4, 0, 8, {0x0004'03FF, 0x0014'F9FF, 0x0018'01FF, 0x0048'01FF, 0x00F0'0000, 0x00F1'0000, 0x00F2'0000, 0x00F4'0000}},
    {0x0E4, 16, 3, {0x0004'01FF, 0x0018'01FF, 0x0014'01FF}},
    {0x0E8, 0, 3, {0x0014'F9FF, 0x0044'FFFF, 0x00F3'0000}},
    {0x0E8, 16, 2, {0x0044'01FF, 0x0054'01FF}},
    {0x0EC, 0, 4, {0x0007'09FF, 0x0017'17FF, 0x00F5'0000, 0x00F6'0000}},
    {0x0EC, 16, 3, {0x0004'01FF, 0x0018'01FF, 0x0014'01FF}},
    {0x0F0, 0, 8, {0x0004'03FF, 0x0014'F9FF, 0x0018'01FF, 0x0048'31FF, 0x00F0'0000, 0x00F1'0000, 0x00F2'0000, 0x00F4'0000}},
    {0x0F0, 16, 3, {0x0004'01FF, 0x0018'01FF, 0x0014'01FF}},
    {0x0F4, 0, 3, {0x0014'FDFF, 0x0044'FFFF, 0x00F3'0000}},
    {0x0F4, 16, 2, {0x0044'01FF, 0x0054'01FF}},
}};

consteval unsigned total_words() {
    unsigned n = 0;
    for (const auto& g : groups) {
        n += g.count;
    }
    return n;
}
static_assert(total_words() == 46);  // indices 0..45: fits the 8-bit range fields
}  // namespace

extern "C" {

/// The pbus memory (index 0x200 + n): each group's words through FE 0x0CC (data) and FE 0x0C8
/// bits 8..17 (index, bits 16 and 17 cleared after each word), its range (last << 8 | first) into
/// its register half; then save_pbus_reg.
void set_pbus_mem() noexcept {
    unsigned index = 0;
    for (const auto& g : groups) {
        const unsigned range = ((index + g.count - 1) << 8 | index) & 0xFFFF;
        reg(fe + g.reg) = (reg(fe + g.reg) & ~(0xFFFFu << g.shift)) | range << g.shift;
        for (unsigned i = 0; i < g.count; ++i) {
            reg(fe + 0x0CC) = g.words[i];
            reg(fe + 0x0C8) = (reg(fe + 0x0C8) & 0xFFFC'00FFu) | ((0x200 + index + i) & 0x3FF) << 8;
            reg(fe + 0x0C8) = reg(fe + 0x0C8) & 0xFFFC'FFFFu;
        }
        index += g.count;
    }
    save_pbus_reg();
}

}  // extern "C"
