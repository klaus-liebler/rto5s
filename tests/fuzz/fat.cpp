// SPDX-License-Identifier: EUPL-1.2
// AFL++ harness: rtos::fs::Fat on a hostile medium - the boot sector, a partition table, the FAT,
// directories with long names, cluster chains. Input: the first bytes of a 1 GB device; the rest
// reads as zeros, writes are kept. The harness mounts, lists every directory (depth and count
// bounded), reads every file, then creates, writes, renames and removes, syncs, remounts and
// lists again. Every operation may fail; a crash, UB, a contract violation or a hang (a loop in a
// cluster chain followed forever) is a finding.
//
// Seeds: fat_tool seeds tests/fuzz/corpus/fat (small FAT12, FAT16 and FAT32 volumes, trimmed after
// their last non-zero sector).
#include <array>
#include <cstring>
#include <span>
#include <unordered_map>

#include "fuzz_main.hpp"
#include "rtos/fs/fat.hpp"

namespace {

using namespace rtos::fs;
using rtos::storage::SdStatus;
using rtos::storage::sd_block_size;

struct FuzzDisk {
    std::span<const std::uint8_t> input;
    std::unordered_map<std::uint64_t, std::array<std::byte, sd_block_size>> written;

    SdStatus read(std::uint64_t block, std::span<std::byte> out) noexcept {
        for (std::size_t i = 0; i < out.size() / sd_block_size; ++i) {
            const std::span<std::byte> s = out.subspan(i * sd_block_size, sd_block_size);
            if (auto w = written.find(block + i); w != written.end()) {
                std::memcpy(s.data(), w->second.data(), sd_block_size);
                continue;
            }
            std::memset(s.data(), 0, sd_block_size);
            const std::uint64_t at = (block + i) * sd_block_size;
            if (at < input.size()) {
                std::memcpy(s.data(), input.data() + at, std::min<std::size_t>(sd_block_size, input.size() - at));
            }
        }
        return SdStatus::Ok;
    }
    SdStatus write(std::uint64_t block, std::span<const std::byte> in) noexcept {
        for (std::size_t i = 0; i < in.size() / sd_block_size; ++i) {
            std::memcpy(written[block + i].data(), in.data() + i * sd_block_size, sd_block_size);
        }
        return SdStatus::Ok;
    }
    [[nodiscard]] static constexpr std::uint64_t blocks() noexcept { return 2 * 1024 * 1024; }
};

using Fs = Fat<FuzzDisk, FatConfig{.cache_sectors = 4, .max_open_files = 3}>;

alignas(4) std::array<std::byte, 4096> buffer;
int budget = 0;  ///< entries and files visited per pass

void walk(Fs& fs, const Path& dir, int depth) {
    auto d = fs.open_directory(dir);
    if (!d) {
        return;
    }
    while (budget > 0) {
        auto e = d->next();
        if (!e || !*e) {
            return;
        }
        --budget;
        auto p = dir.join((*e)->name());
        if (!p) {
            continue;  // a name that is no valid path component (the medium's, not ours)
        }
        if ((*e)->directory) {
            if (depth < 6) {
                walk(fs, *p, depth + 1);
            }
            continue;
        }
        if (auto f = fs.open(*p, OpenMode::read)) {
            for (int k = 0; k < 64; ++k) {  // at most 256 KB per file
                auto n = f->read(std::span(buffer));
                if (!n || *n == 0) {
                    break;
                }
            }
        }
    }
}

void pass(Fs& fs) {
    budget = 400;
    walk(fs, Path{}, 0);
    (void)fs.space();
}

}  // namespace

void fuzz_one(std::span<const std::uint8_t> input) {
    static FuzzDisk disk;
    disk.input = input;
    disk.written.clear();
    static Fs fs{disk};
    (void)fs.unmount();
    if (!fs.mount()) {
        return;
    }
    pass(fs);
    buffer.fill(std::byte{0x5A});
    if (auto f = fs.open("/fuzz file.txt", replace)) {
        (void)f->write(std::span(buffer));
        (void)f->seek(100);
        (void)f->write(std::span(buffer).first(700));
        (void)f->truncate();
    }
    (void)fs.create_directory("/new dir");
    (void)fs.rename("/fuzz file.txt", "/new dir/moved.txt");
    (void)fs.rename("/new dir", "/renamed dir");
    if (auto d = fs.open_directory("/"); d) {
        if (auto e = d->next(); e && *e) {
            if (auto p = Path{}.join((*e)->name())) {
                (void)fs.remove(*p);
            }
        }
    }
    (void)fs.sync();
    (void)fs.unmount();
    if (fs.mount()) {
        pass(fs);
    }
}
