// SPDX-License-Identifier: MIT
//
// The boot selector with A/B firmware slots (rtos/port/esp32s3/boot.hpp) in QEMU: the flash holds
// the selector at offset 0 and this firmware in both slots (tools/esp_flash_compose.py). Each start
// reads the boot record and takes the next step, then restarts the chip (the ROM's software_reset:
// the ROM loads the selector again):
//
//   start  record                 slot  this firmware
//   1      none                   0     writes "slot 1 fresh" (an update was committed)
//   2      slot 1 pending (seq 2) 1     restarts without confirming
//   3      slot 1 invalid         0     rolled back; writes "slot 1 fresh" again
//   4      slot 1 pending (seq 5) 1     confirms
//   5      slot 1 valid           1     checks: XIP from slot 1 (code and constants), the running
//                                       slot refuses erase and program, the other one does not
//
// Every start checks that the image base is the slot's and that constant data in flash reads
// right. Ends with "SELFTEST RESULT: PASS/FAIL (k/n)".
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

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

// a constant in the flash part (.flash.rodata): read through the data bus's MMU pages
constexpr std::array<std::uint32_t, 4> pattern{0x1234'5678, 0x9ABC'DEF0, 0x0F1E'2D3C, 0x4B5A'6978};

unsigned passed = 0;
unsigned failed = 0;
void report(std::string_view name, bool ok) {
    con::write(ok ? "[slots] PASS " : "[slots] FAIL ");
    con::write_dec(passed + failed + 1);
    con::write(" ");
    con::write(name);
    con::write("\n");
    (ok ? passed : failed)++;
}

[[noreturn]] void restart() {
    if (failed != 0) {  // a failed step ends the sequence here
        con::write("SELFTEST RESULT: FAIL\n");
        con::flush();
        for (;;) {
        }
    }
    con::write("[slots] restart\n");
    con::flush();
    // ROM software_reset (ESP-IDF esp_rom/esp32s3/ld/esp32s3.rom.ld): the whole chip, the ROM boots
    reinterpret_cast<void (*)()>(0x4000'06D8)();
    for (;;) {
    }
}

[[gnu::noinline]] std::uint32_t sum_pattern() {
    std::uint32_t s = 0;
    for (const std::uint32_t v : pattern) s ^= v;
    return s;
}

}  // namespace

int main() {
    const std::uint8_t slot = boot::running_slot<layout>();
    up::FirmwareSlots<Records, Slots> fw{records, slots, slot};
    const auto r = fw.record();
    con::write("\nrto5s boot slots - ESP32-S3: running slot ");
    con::write_dec(slot);
    con::write(", image base ");
    con::write_hex(boot::image_base());
    con::write(", record ");
    con::write_dec(r ? static_cast<unsigned>(r->state) : 0);
    con::write(" seq ");
    con::write_dec(r ? r->sequence : 0);
    con::write("\n");
    report("the image base is the slot's", boot::image_base() == layout.slot_base(slot));
    report("constants in flash read right", sum_pattern() == (0x1234'5678u ^ 0x9ABC'DEF0u ^ 0x0F1E'2D3Cu ^ 0x4B5A'6978u));
    if (failed != 0) {
        con::write("SELFTEST RESULT: FAIL\n");
        con::flush();
        return 0;
    }

    using S = up::BootRecord::State;
    if (!r) {
        report("start 1: an update of slot 1 is committed", slot == 0 && fw.write_record(up::make_record(1, 1, S::fresh)));
        restart();
    }
    if (r->slot == 1 && r->state == S::pending && r->sequence == 2) {
        report("start 2: slot 1 runs, pending", slot == 1 && fw.pending_verify());
        restart();  // no confirmation: the selector goes back
    }
    if (r->slot == 1 && r->state == S::invalid) {
        report("start 3: rolled back to slot 0", slot == 0 && fw.state(1) == up::SlotState::invalid);
        report("start 3: slot 1 committed again", fw.write_record(up::make_record(r->sequence + 1, 1, S::fresh)));
        restart();
    }
    if (r->slot == 1 && r->state == S::pending) {
        report("start 4: slot 1 runs again, confirms", slot == 1 && fw.confirm() && !fw.pending_verify());
        restart();
    }
    // start 5
    report("start 5: slot 1 stays after the confirmation", slot == 1 && r->slot == 1 && r->state == S::valid);
    const std::uint32_t own_first = Slots::block_count / 2;  // slot 1's first sector
    report("the running slot refuses erase", !slots.erase(own_first));
    const std::array<std::byte, 4> word{};
    report("the running slot refuses program", !slots.program(own_first + 1, 0, word));
    report("the other slot (0) can be erased", slots.erase(Slots::block_count / 2 - 2));
    con::write(failed == 0 ? "SELFTEST RESULT: PASS (" : "SELFTEST RESULT: FAIL (");
    con::write_dec(passed);
    con::write("/");
    con::write_dec(passed + failed);
    con::write(")\n");
    con::flush();
    return 0;
}
