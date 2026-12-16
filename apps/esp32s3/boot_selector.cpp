// SPDX-License-Identifier: MIT
//
// ESP32-S3 boot selector (rtos/port/esp32s3/boot.hpp): the RAM-only image at flash offset 0. The
// ROM loads it to the top of SRAM1 (esp32s3_boot.ld); it
//
//   1. reads the boot record and decides (rtos::update::select: a fresh slot becomes pending, a
//      pending one that never confirmed becomes invalid and the other slot starts), writing the
//      new record first;
//   2. checks the chosen slot's image header (0xE9, ESP32-S3) and copies its RAM segments into
//      SRAM below its own memory, in 32-bit words to their load addresses as the ROM does; a slot
//      without a valid image gives way to the other one;
//   3. leaves the slot's flash offset in the handoff and calls the image's entry point, which maps
//      its flash part from there (startup.cpp).
//
// It runs on the ROM's boot stack with interrupts off; the port's start-up has turned the watchdogs
// off. Console: "[boot] slot <n> at 0x..., record <state>".
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>

#include "rtos/port/esp32s3/boot.hpp"
#include "rtos/port/esp32s3/chip.hpp"
#include "rtos/port/esp32s3/spi_flash.hpp"
#include "rtos/update/slots.hpp"

namespace con = rtos::port::esp32s3::console;
namespace boot = rtos::port::esp32s3::boot;
namespace flash = rtos::port::esp32s3::spi_flash;
namespace up = rtos::update;

namespace {

constexpr const boot::Layout& layout = boot::layout_8mb;
using Records = flash::Region<layout.records_offset, layout.records_bytes>;
using Slots = flash::Region<layout.firmware_offset, layout.firmware_bytes()>;
Records records;
Slots slots;

// SRAM1 the selector may load into: the data bus's view, and the instruction bus's view of it
constexpr std::uint32_t dram_begin = 0x3FC8'8000;
constexpr std::uint32_t dram_end = boot::selector_ram_begin;
constexpr std::uint32_t iram_begin = dram_begin + boot::sram1_bus_offset;
constexpr std::uint32_t iram_end = dram_end + boot::sram1_bus_offset;

struct ImageHeader {
    std::uint8_t magic;
    std::uint8_t segments;
    std::uint8_t spi_mode;
    std::uint8_t spi_speed_size;
    std::uint32_t entry;
    std::array<std::uint8_t, 16> extended;  // WP pin, drive, chip id (u16 at 4), revisions, hash flag
};
static_assert(sizeof(ImageHeader) == 24);

/// The segment lies in the SRAM the selector may load into (either bus's view).
bool loadable(std::uint32_t address, std::uint32_t length) {
    if (address + length < address) {
        return false;
    }
    return (address >= dram_begin && address + length <= dram_end) || (address >= iram_begin && address + length <= iram_end);
}

up::FirmwareSlots<Records, Slots> firmware{records, slots, 0};

/// Checks slot `slot`'s image; with `load` copies its RAM segments. Returns the entry point, 0 if
/// the slot holds no loadable image.
std::uint32_t image(std::uint8_t slot, bool load) {
    ImageHeader h{};
    if (!firmware.read_image(slot, 0, std::as_writable_bytes(std::span(&h, 1))) || h.magic != 0xE9 ||
        h.segments == 0 || h.segments > 16 || (h.extended[4] | h.extended[5] << 8) != 9) {
        return 0;
    }
    std::uint32_t at = sizeof h;
    for (unsigned i = 0; i < h.segments; ++i) {
        std::array<std::uint32_t, 2> seg{};  // load address, length
        if (!firmware.read_image(slot, at, std::as_writable_bytes(std::span(seg)))) {
            return 0;
        }
        at += 8;
        if (!loadable(seg[0], seg[1]) || seg[0] % 4 != 0 || seg[1] % 4 != 0 || at + seg[1] > Slots::block_bytes * (Slots::block_count / 2)) {
            con::write("[boot] segment outside the loadable RAM: 0x");
            con::write_hex(seg[0]);
            con::write("\n");
            return 0;
        }
        // word by word to the segment's own address, as the ROM loads: the instruction bus takes
        // 32-bit stores only (and QEMU models the two views of SRAM1 as separate memories)
        for (std::uint32_t done = 0; load && done < seg[1];) {
            std::array<std::uint32_t, 64> words;
            const std::uint32_t n = std::min<std::uint32_t>(seg[1] - done, sizeof words);
            if (!firmware.read_image(slot, at + done, std::as_writable_bytes(std::span(words)).first(n))) {
                return 0;
            }
            auto* to = reinterpret_cast<volatile std::uint32_t*>(seg[0] + done);
            for (std::uint32_t i = 0; i < n / 4; ++i) to[i] = words[i];
            done += n;
        }
        at += seg[1];
    }
    return h.entry;
}

const char* name(const std::optional<up::BootRecord>& r) {
    if (!r) {
        return "none";
    }
    switch (r->state) {
        case up::BootRecord::State::fresh: return "fresh";
        case up::BootRecord::State::pending: return "pending";
        case up::BootRecord::State::valid: return "valid";
        case up::BootRecord::State::invalid: return "invalid";
    }
    return "?";
}

}  // namespace

int main() {
    const auto record = firmware.record();
    const up::BootDecision d = up::select(record);
    std::uint8_t slot = d.slot;
    if (d.write && !firmware.write_record(*d.write)) {
        con::write("[boot] the boot record could not be written\n");
    }
    if (image(slot, false) == 0) {
        con::write("[boot] no image in slot ");
        con::write_dec(slot);
        con::write("\n");
        slot = static_cast<std::uint8_t>(1 - slot);
    }
    con::write("[boot] slot ");
    con::write_dec(slot);
    con::write(" at ");
    con::write_hex(layout.slot_base(slot));
    con::write(", record ");
    con::write(name(record));
    con::write("\n");
    const std::uint32_t entry = image(slot, true);
    if (entry == 0) {
        con::write("[boot] no image to start\n");
        con::flush();
        for (;;) {
            __asm volatile("waiti 15");
        }
    }
    con::flush();
    auto* handoff = reinterpret_cast<volatile std::uint32_t*>(boot::handoff_address);
    handoff[1] = layout.slot_base(slot);
    handoff[2] = layout.slot_base(slot) ^ ~boot::handoff_magic;
    handoff[0] = boot::handoff_magic;
    // the image's start-up begins as the ROM would start it: its own vectors, stack and mapping
    reinterpret_cast<void (*)()>(entry)();
    return 0;
}
