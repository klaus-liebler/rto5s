// SPDX-License-Identifier: EUPL-1.2
//
// rtos::fs::FlashFs in the MCU's own flash, on the Factory Control Unit: the last 256 KB of bank 2
// (32 sectors, the FCU's mission store) carry the volume. The firmware mounts it (formats it the
// first time), writes a mission file in a directory, rewrites a counter file 200 times - more
// than the volume holds, so the ring goes round and sectors get cleaned, erased and reused -
// remounts and reads both back. Ends with one line:
//
//     FLASHFS RESULT: PASS (<erases> sector erases)      or      FLASHFS RESULT: FAIL <step>
//
// apps/CMakeLists.txt runs it in Renode (flashfs_renode; own flash model: unlock, sector erase).
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

#include "board/fcu.hpp"
#include "rtos/fs/flash_fs.hpp"
#include "rtos/port/cm33/cycle_counter.hpp"
#include "rtos/port/cm33/port.hpp"
#include "rtos/port/stm32h5/flash_program.hpp"
#include "rtos/rtos.hpp"

namespace {

struct Config : rtos::DefaultConfig {
    static constexpr std::size_t max_threads = 1;
    static constexpr std::size_t notify_slots = 1;
};
using Port = rtos::port::cm33::Cm33Port;
using Kernel = rtos::Kernel<Port, Config>;

}  // namespace

Kernel kernel;
RTOS_CM33_BIND_KERNEL(kernel)

namespace {

namespace flash = rtos::port::stm32h5::flash;
using rtos::fs::Error;
using rtos::fs::OpenMode;

// FLASH_DATA_START in apps/CMakeLists.txt keeps the image out of this region
constexpr std::uintptr_t data_base = 0x081C'0000;
constexpr std::uint32_t data_bytes = 256 * 1024;
struct CountingRegion : flash::Region<data_base, data_bytes, board::sysclk_hz> {
    std::uint32_t erases = 0;
    bool erase(std::uint32_t block) noexcept {
        ++erases;
        return flash::Region<data_base, data_bytes, board::sysclk_hz>::erase(block);
    }
};
CountingRegion region;
rtos::fs::FlashFs<CountingRegion> fs{region};

Kernel::Thread check_tcb;
alignas(8) std::array<std::byte, 8192> check_stack;

[[noreturn]] void finish(const char* failed_step, Error e = Error::Corrupt) {
    if (failed_step == nullptr) {
        board::print("FLASHFS RESULT: PASS (");
        board::print_dec(region.erases);
        board::print(" sector erases)\n");
    } else {
        board::print("FLASHFS RESULT: FAIL ");
        board::print(failed_step);
        board::print(" (");
        board::print(rtos::fs::describe(e).data());  // the descriptions are string literals
        board::print(")\n");
    }
    board::flush();
    for (;;) {
        kernel.sleep(1000);
    }
}

rtos::fs::Result<> write_file(const rtos::fs::Path& path, std::span<const std::byte> content) {
    auto f = fs.open(path, rtos::fs::replace);
    if (!f) {
        return rtos::fs::fail(f.error());
    }
    if (auto n = f->write(content); !n || *n != content.size()) {
        return rtos::fs::fail(n ? Error::NoSpace : n.error());
    }
    return f->close();  // the commit: all or nothing
}

std::size_t read_file(const rtos::fs::Path& path, std::span<std::byte> out) {
    auto f = fs.open(path, OpenMode::read);
    std::size_t got = 0;
    while (f && got < out.size()) {
        const std::size_t n = f->read(out.subspan(got)).value_or(0);
        if (n == 0) {
            break;
        }
        got += n;
    }
    return got;
}

std::array<std::uint8_t, 6000> mission_out, mission_in;
std::array<std::uint32_t, 512> counter;  // 2 KB per rewrite

void check(void*) {
    if (!fs.mount()) {
        board::print("flashfs: no file system, formatting\n");
        if (auto r = fs.format(); !r) {
            finish("format", r.error());
        }
        if (auto r = fs.mount(); !r) {
            finish("mount", r.error());
        }
    }
    for (std::size_t i = 0; i < mission_out.size(); ++i) {
        mission_out[i] = static_cast<std::uint8_t>(i * 7 + 3);
    }
    if (auto r = fs.create_directory("/missions"); !r && r.error() != Error::Exists) {
        finish("mkdir", r.error());
    }
    if (auto r = write_file("/missions/pick.bin", std::as_bytes(std::span(mission_out))); !r) {
        finish("write mission", r.error());
    }
    for (std::uint32_t i = 0; i < 200; ++i) {
        counter.fill(i);
        if (auto r = write_file("/counter", std::as_bytes(std::span(counter))); !r) {
            finish("rewrite counter", r.error());
        }
    }
    if (auto r = fs.unmount(); !r) {
        finish("unmount", r.error());
    }
    if (auto r = fs.mount(); !r) {
        finish("remount", r.error());
    }
    if (read_file("/missions/pick.bin", std::as_writable_bytes(std::span(mission_in))) != sizeof mission_in ||
        mission_in != mission_out) {
        finish("read mission");
    }
    counter.fill(0);
    if (read_file("/counter", std::as_writable_bytes(std::span(counter))) != sizeof counter || counter[0] != 199 ||
        counter[511] != 199) {
        finish("read counter");
    }
    board::print("flashfs: missions/pick.bin and counter (199) read back after a remount\n");
    // the ring went round: every sector carries a block header ("RFS1") in the flash itself
    for (std::uint32_t block = 0; block < data_bytes / flash::sector_bytes; ++block) {
        if (std::memcmp(reinterpret_cast<const void*>(data_base + block * flash::sector_bytes), "RFS1", 4) != 0) {
            finish("block headers in flash");
        }
    }
    finish(nullptr);
}

}  // namespace

int main() {
    board::init();
    board::print("\nrto5s flashfs - STM32H563 / Factory Control Unit\n");
    rtos::port::cm33::CycleCounter::enable();
    Port::configure(board::sysclk_hz, 1000);
    kernel.create_thread(check_tcb, {.name = "check", .entry = &check, .stack = check_stack, .priority = 10});
    kernel.start();
}
