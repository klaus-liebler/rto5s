// SPDX-License-Identifier: MIT
//
// rtos::storage::FlashDisk: 512-byte disk blocks on a simulated NOR flash with the STM32H5's rules
// (erase sets an 8 KB block to 0xFF, a 16-byte unit can be programmed once per erase; a second
// program is refused, like PGSERR). Erases only where the flash needs one, a block's other disk
// blocks survive a rewrite, and FileX on it through FileXMedia: its flush reaches the flash (a
// fresh disk on the same flash sees the files), many rewrites never program a unit twice.
#include <gtest/gtest.h>

#include <cstring>
#include <string>
#include <vector>

#include "rtos/storage/filex_media.hpp"
#include "rtos/storage/flash_disk.hpp"

namespace {

using namespace rtos::storage;

template <std::uint32_t Blocks>
struct NorFlash {
    static constexpr std::uint32_t block_bytes = 8192;
    static constexpr std::uint32_t block_count = Blocks;
    static constexpr std::uint32_t program_bytes = 16;

    std::vector<std::uint8_t> cells = std::vector<std::uint8_t>(Blocks * block_bytes, 0xFF);
    std::vector<bool> programmed = std::vector<bool>(Blocks * block_bytes / program_bytes, false);
    int erases = 0;
    int programs = 0;
    int double_programs = 0;

    bool read(std::uint32_t block, std::uint32_t offset, std::span<std::byte> out) noexcept {
        std::memcpy(out.data(), &cells[block * block_bytes + offset], out.size());
        return true;
    }
    bool program(std::uint32_t block, std::uint32_t offset, std::span<const std::byte> data) noexcept {
        if (offset % program_bytes != 0 || data.size() % program_bytes != 0) {
            return false;
        }
        for (std::size_t q = 0; q < data.size(); q += program_bytes) {
            const std::size_t at = block * block_bytes + offset + q;
            if (programmed[at / program_bytes]) {
                ++double_programs;
                return false;
            }
            programmed[at / program_bytes] = true;
            std::memcpy(&cells[at], data.data() + q, program_bytes);
            ++programs;
        }
        return true;
    }
    bool erase(std::uint32_t block) noexcept {
        std::fill_n(&cells[block * block_bytes], block_bytes, std::uint8_t{0xFF});
        std::fill_n(programmed.begin() + block * (block_bytes / program_bytes), block_bytes / program_bytes, false);
        ++erases;
        return true;
    }
};
static_assert(FlashMemory<NorFlash<4>>);
static_assert(BlockDevice<FlashDisk<NorFlash<4>>>);

std::array<std::byte, sd_block_size> filled(std::uint8_t v) {
    std::array<std::byte, sd_block_size> b{};
    b.fill(std::byte{v});
    return b;
}

TEST(FlashDisk, SizeIsTheFlashInDiskBlocks) {
    NorFlash<4> flash;
    FlashDisk disk{flash};
    EXPECT_EQ(disk.blocks(), 4u * 16u);
}

TEST(FlashDisk, WritesStayInTheCacheUntilFlushed) {
    NorFlash<4> flash;
    FlashDisk disk{flash};
    ASSERT_EQ(disk.write(3, filled(0x42)), SdStatus::Ok);
    EXPECT_EQ(flash.programs, 0);
    std::array<std::byte, sd_block_size> back{};
    ASSERT_EQ(disk.read(3, back), SdStatus::Ok);
    EXPECT_EQ(back, filled(0x42));
    ASSERT_EQ(disk.flush(), SdStatus::Ok);
    EXPECT_EQ(flash.cells[3 * sd_block_size], 0x42);
}

TEST(FlashDisk, AppendingIntoErasedSpaceNeedsNoErase) {
    NorFlash<4> flash;
    FlashDisk disk{flash};
    ASSERT_EQ(disk.write(0, filled(1)), SdStatus::Ok);
    ASSERT_EQ(disk.flush(), SdStatus::Ok);
    ASSERT_EQ(disk.write(1, filled(2)), SdStatus::Ok);  // the same erase block, still erased there
    ASSERT_EQ(disk.flush(), SdStatus::Ok);
    EXPECT_EQ(flash.erases, 0);
    EXPECT_EQ(flash.double_programs, 0);
}

TEST(FlashDisk, ARewriteErasesOnceAndKeepsTheBlocksNeighbours) {
    NorFlash<4> flash;
    FlashDisk disk{flash};
    ASSERT_EQ(disk.write(0, filled(1)), SdStatus::Ok);
    ASSERT_EQ(disk.write(1, filled(2)), SdStatus::Ok);
    ASSERT_EQ(disk.flush(), SdStatus::Ok);
    ASSERT_EQ(disk.write(0, filled(3)), SdStatus::Ok);
    ASSERT_EQ(disk.flush(), SdStatus::Ok);
    EXPECT_EQ(flash.erases, 1);
    EXPECT_EQ(flash.double_programs, 0);
    FlashDisk fresh{flash};
    std::array<std::byte, sd_block_size> back{};
    ASSERT_EQ(fresh.read(0, back), SdStatus::Ok);
    EXPECT_EQ(back, filled(3));
    ASSERT_EQ(fresh.read(1, back), SdStatus::Ok);
    EXPECT_EQ(back, filled(2));
}

TEST(FlashDisk, WritingTheSameDataAgainTouchesNothing) {
    NorFlash<4> flash;
    FlashDisk disk{flash};
    ASSERT_EQ(disk.write(5, filled(7)), SdStatus::Ok);
    ASSERT_EQ(disk.flush(), SdStatus::Ok);
    const int programs = flash.programs;
    ASSERT_EQ(disk.write(5, filled(7)), SdStatus::Ok);
    ASSERT_EQ(disk.flush(), SdStatus::Ok);
    EXPECT_EQ(flash.programs, programs);
    EXPECT_EQ(flash.erases, 0);
}

TEST(FlashDisk, AWriteToAnotherEraseBlockFlushesTheCachedOne) {
    NorFlash<4> flash;
    FlashDisk disk{flash};
    ASSERT_EQ(disk.write(0, filled(9)), SdStatus::Ok);
    ASSERT_EQ(disk.write(FlashDisk<NorFlash<4>>::blocks_per_erase, filled(8)), SdStatus::Ok);
    EXPECT_EQ(flash.cells[0], 9);
}

TEST(FlashDisk, BlocksBeyondTheDiskAreRefused) {
    NorFlash<4> flash;
    FlashDisk disk{flash};
    std::array<std::byte, sd_block_size> b{};
    EXPECT_EQ(disk.read(disk.blocks(), b), SdStatus::CardError);
    EXPECT_EQ(disk.write(disk.blocks(), b), SdStatus::CardError);
}

// ---- FileX on it -------------------------------------------------------------------------------------

CHAR* name(const char* s) { return const_cast<CHAR*>(s); }

void write_file(FX_MEDIA* m, const char* path, const std::string& content) {
    (void)fx_file_delete(m, name(path));
    ASSERT_EQ(fx_file_create(m, name(path)), FX_SUCCESS);
    FX_FILE f{};
    ASSERT_EQ(fx_file_open(m, &f, name(path), FX_OPEN_FOR_WRITE), FX_SUCCESS);
    ASSERT_EQ(fx_file_write(&f, const_cast<char*>(content.data()), static_cast<ULONG>(content.size())), FX_SUCCESS);
    ASSERT_EQ(fx_file_close(&f), FX_SUCCESS);
}

std::string read_file(FX_MEDIA* m, const char* path) {
    FX_FILE f{};
    if (fx_file_open(m, &f, name(path), FX_OPEN_FOR_READ) != FX_SUCCESS) {
        return "<missing>";
    }
    std::string s(f.fx_file_current_file_size, '\0');
    ULONG got = 0;
    EXPECT_EQ(fx_file_read(&f, s.data(), static_cast<ULONG>(s.size()), &got), FX_SUCCESS);
    EXPECT_EQ(fx_file_close(&f), FX_SUCCESS);
    s.resize(got);
    return s;
}

// The FCU's test rig: 64 blocks = 512 KB, FAT12 with 1 KB clusters.
using Flash = NorFlash<64>;

TEST(FlashDiskFileX, FilesSurviveAFreshMountAfterFxMediaFlush) {
    Flash flash;
    {
        FlashDisk disk{flash};
        FileXMedia<FlashDisk<Flash>> volume{disk};
        ASSERT_NE(volume.open(), FX_SUCCESS);  // erased flash: no file system
        ASSERT_EQ(volume.format_fat("FLASH", 2), FX_SUCCESS);
        ASSERT_EQ(volume.open(), FX_SUCCESS);
        ASSERT_EQ(fx_directory_create(volume.media(), name("/PLC")), FX_SUCCESS);
        write_file(volume.media(), "/PLC/PROJECT.JSN", std::string(5000, 'p'));
        ASSERT_EQ(volume.flush(), FX_SUCCESS);  // no close: the device's cache must be out now
    }
    FlashDisk disk{flash};
    FileXMedia<FlashDisk<Flash>> volume{disk};
    ASSERT_EQ(volume.open(), FX_SUCCESS);
    EXPECT_EQ(read_file(volume.media(), "/PLC/PROJECT.JSN"), std::string(5000, 'p'));
    EXPECT_EQ(flash.double_programs, 0);
}

TEST(FlashDiskFileX, ManyRewritesNeverProgramAUnitTwice) {
    Flash flash;
    FlashDisk disk{flash};
    FileXMedia<FlashDisk<Flash>> volume{disk};
    ASSERT_EQ(volume.format_fat("FLASH", 2), FX_SUCCESS);
    ASSERT_EQ(volume.open(), FX_SUCCESS);
    for (int i = 0; i < 50; ++i) {
        write_file(volume.media(), "/MSN.TXT", std::string(static_cast<std::size_t>(100 + 37 * i), static_cast<char>('a' + i % 26)));
        ASSERT_EQ(volume.flush(), FX_SUCCESS);
    }
    ASSERT_EQ(volume.close(), FX_SUCCESS);
    EXPECT_EQ(flash.double_programs, 0);

    FlashDisk again{flash};
    FileXMedia<FlashDisk<Flash>> reopened{again};
    ASSERT_EQ(reopened.open(), FX_SUCCESS);
    EXPECT_EQ(read_file(reopened.media(), "/MSN.TXT"), std::string(100 + 37 * 49, static_cast<char>('a' + 49 % 26)));
}

}  // namespace
