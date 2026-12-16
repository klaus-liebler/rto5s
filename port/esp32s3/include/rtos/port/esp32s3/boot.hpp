// SPDX-License-Identifier: MIT
//
// ESP32-S3 boot with A/B firmware slots (rtos/update/slots.hpp): the boot selector
// (apps/esp32s3/boot_selector.cpp) sits at flash offset 0, where the ROM loads it. It reads the
// boot record, picks a slot (rtos::update::select), copies that slot's RAM segments into SRAM and
// starts it. A firmware image is the same in every slot - the image tools/esp_image.py writes for
// offset 0 - because only the RAM part is copied and the flash part executes in place through the
// MMU: the selector hands the slot's flash offset (its image base) over in a word pair at the top
// of the DRAM (_rtos_boot_handoff in the linker scripts), and the firmware's start-up maps its XIP
// pages from base + _rtos_xip_flash_offset (startup.cpp). Without the selector (a firmware
// flashed to offset 0 and loaded by the ROM) there is no handoff and the base is 0.
//
//   0x000000  boot selector (RAM-only image, at most 64 KB)
//   0x010000  boot record, two copies of one 4 KB sector
//   0x012000  NVS (the application's settings: Wi-Fi credentials ...)
//   0x020000  firmware slot 0, 1.5 MB (its last sector: the slot descriptor)
//   0x1A0000  firmware slot 1
//   0x320000  package slots 0 and 1, 512 KB each
//   0x420000  free (file system ...)
//
// Memory: the selector runs from the top of SRAM1 (esp32s3_boot.ld: 0x3FCD8000..0x3FCE96F0 in
// the data bus's view) and loads only segments below it; it runs on the ROM's boot stack.
#pragma once

#include <cstdint>

extern "C" {
/// The flash offset of the running image (0: loaded by the ROM from offset 0), set by the start-up.
extern std::uint32_t rtos_esp32s3_image_base;
extern char _rtos_boot_handoff[];  // linker script value (its address)
}

namespace rtos::port::esp32s3::boot {

/// What the selector leaves for the firmware: magic, image base, base ^ ~magic.
inline constexpr std::uint32_t handoff_magic = 0x4C53'4252;  // "RBSL"
inline constexpr std::uintptr_t handoff_address = 0x3FCE'96F0;
inline constexpr std::uintptr_t selector_ram_begin = 0x3FCD'8000;  // data bus; SRAM1 above it is the selector's
inline constexpr std::uint32_t sram1_bus_offset = 0x6F'0000;  // instruction bus address - data bus address

/// The flash layout of a device with the boot selector.
struct Layout {
    std::uint32_t records_offset;
    std::uint32_t records_bytes;
    std::uint32_t nvs_offset;
    std::uint32_t nvs_bytes;
    std::uint32_t firmware_offset;
    std::uint32_t firmware_slot_bytes;
    std::uint32_t package_offset;
    std::uint32_t package_slot_bytes;
    std::uint32_t free_offset;

    [[nodiscard]] constexpr std::uint32_t firmware_bytes() const noexcept { return 2 * firmware_slot_bytes; }
    [[nodiscard]] constexpr std::uint32_t package_bytes() const noexcept { return 2 * package_slot_bytes; }
    [[nodiscard]] constexpr std::uint32_t slot_base(std::uint8_t slot) const noexcept {
        return firmware_offset + slot * firmware_slot_bytes;
    }
};

/// The layout above: fits an 8 MB flash (the bench board) and a 16 MB one.
inline constexpr Layout layout_8mb{
    .records_offset = 0x01'0000,
    .records_bytes = 0x2000,
    .nvs_offset = 0x01'2000,
    .nvs_bytes = 0xE000,
    .firmware_offset = 0x02'0000,
    .firmware_slot_bytes = 0x18'0000,
    .package_offset = 0x32'0000,
    .package_slot_bytes = 0x8'0000,
    .free_offset = 0x42'0000,
};
static_assert(layout_8mb.records_offset + layout_8mb.records_bytes == layout_8mb.nvs_offset);
static_assert(layout_8mb.nvs_offset + layout_8mb.nvs_bytes == layout_8mb.firmware_offset);
static_assert(layout_8mb.firmware_offset + layout_8mb.firmware_bytes() == layout_8mb.package_offset);
static_assert(layout_8mb.package_offset + layout_8mb.package_bytes() == layout_8mb.free_offset);
static_assert(layout_8mb.free_offset <= 8u * 1024 * 1024);
static_assert(layout_8mb.firmware_offset % 0x10000 == 0 && layout_8mb.firmware_slot_bytes % 0x10000 == 0,
              "slot bases on 64 KB pages: the MMU maps whole pages");

/// The flash offset the running image was started from.
[[nodiscard]] inline std::uint32_t image_base() noexcept { return rtos_esp32s3_image_base; }

/// The firmware slot the running image was started from (0 without the selector: a firmware
/// flashed to offset 0 counts as slot 0).
template <const Layout& L>
[[nodiscard]] std::uint8_t running_slot() noexcept {
    const std::uint32_t base = image_base();
    return base >= L.slot_base(1) && base < L.slot_base(1) + L.firmware_slot_bytes ? 1 : 0;
}

}  // namespace rtos::port::esp32s3::boot
