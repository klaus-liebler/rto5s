// SPDX-License-Identifier: EUPL-1.2
//
// rtos::fs::Fat on a disk image file, for the PC compatibility test (tools/fat_compat.py: dosfstools
// and mtools on Linux check what this writes, this reads what they write):
//
//   fat_tool make <image> <sectors> <auto|12|16|32> [sectors per cluster]
//                                    a new image, formatted, with the fixture tree (see make_tree)
//   fat_tool list <image>            every directory ("d <path>") and file ("f <size> <crc32> <path>"),
//                                    sorted - the script lists a PC's view the same way
//   fat_tool modify <image>          renames, removes, appends, creates (see modify)
//   fat_tool modify-pc <image>       the same on the tree the script copied onto a PC's volume
//   fat_tool seeds <directory>       the fuzz harness's seed corpus (tests/fuzz/fat.cpp): small FAT12,
//                                    FAT16 and FAT32 volumes with long names, trimmed after their last
//                                    non-zero sector
//
// Exit code 0 = done, 1 = a file system error (printed).
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "rtos/fs/fat.hpp"

namespace {

using namespace rtos::fs;
using rtos::storage::SdStatus;
using rtos::storage::sd_block_size;

/// The image as a block device.
struct ImageFile {
    std::fstream file;
    std::uint64_t block_count = 0;

    SdStatus read(std::uint64_t block, std::span<std::byte> out) noexcept {
        file.seekg(static_cast<std::streamoff>(block * sd_block_size));
        file.read(reinterpret_cast<char*>(out.data()), static_cast<std::streamsize>(out.size()));
        return file ? SdStatus::Ok : SdStatus::CardError;
    }
    SdStatus write(std::uint64_t block, std::span<const std::byte> in) noexcept {
        file.seekp(static_cast<std::streamoff>(block * sd_block_size));
        file.write(reinterpret_cast<const char*>(in.data()), static_cast<std::streamsize>(in.size()));
        return file ? SdStatus::Ok : SdStatus::CardError;
    }
    [[nodiscard]] std::uint64_t blocks() const noexcept { return block_count; }
};
static_assert(rtos::storage::BlockDevice<ImageFile>);

struct FixedClock {
    static DateTime now() noexcept { return {.year = 2026, .month = 12, .day = 2, .hour = 13, .minute = 37, .second = 42}; }
};

using Fs = Fat<ImageFile, FatConfig{.cache_sectors = 8, .max_open_files = 4}, FixedClock>;

[[noreturn]] void die(const char* what, Error e) {
    std::fprintf(stderr, "fat_tool: %s: %.*s\n", what, static_cast<int>(describe(e).size()), describe(e).data());
    std::exit(1);
}

template <class T>
T check(Result<T> r, const char* what) {
    if (!r) {
        die(what, r.error());
    }
    if constexpr (!std::is_void_v<T>) {
        return std::move(*r);
    }
}

Path path(const std::string& s) { return check(Path::parse(s), s.c_str()); }

/// The fixture's file content: deterministic from the path.
std::string content(const std::string& p, std::size_t size) {
    std::string s(size, '\0');
    std::uint32_t x = 2166136261u;
    for (char c : p) {
        x = (x ^ static_cast<std::uint8_t>(c)) * 16777619u;
    }
    for (auto& c : s) {
        x = x * 1103515245u + 12345u;
        c = static_cast<char>('a' + (x >> 16) % 26);
    }
    return s;
}

void put(Fs& fs, const std::string& p, std::size_t size) {
    auto f = check(fs.open(path(p), replace), p.c_str());
    const std::string data = content(p, size);
    if (check(f.write(std::span(data)), p.c_str()) != data.size()) {
        die(p.c_str(), Error::NoSpace);
    }
    check(f.close(), p.c_str());
}

/// What the script expects (tools/fat_compat.py: FIXTURE).
void make_tree(Fs& fs) {
    put(fs, "/hello.txt", 13);
    put(fs, "/README.TXT", 100);
    put(fs, "/Long File Name With Spaces.txt", 1000);
    put(fs, "/mixedCase.Json", 10);
    put(fs, "/a.b.c.d", 5);
    put(fs, "/empty", 0);
    check(fs.create_directory("/dir"), "/dir");
    check(fs.create_directory("/dir/sub directory"), "/dir/sub directory");
    put(fs, "/dir/sub directory/\xC3\x9Cmlaut-Datei \xE2\x82\xAC.json", 4321);  // Ümlaut-Datei €.json
    check(fs.create_directory("/many"), "/many");
    for (int i = 0; i < 120; ++i) {  // more than one cluster of directory entries
        char n[64];
        std::snprintf(n, sizeof n, "/many/measurement file %03d.csv", i);
        put(fs, n, static_cast<std::size_t>(i * 7));
    }
    put(fs, "/big.bin", 300 * 1024 + 17);
}

/// What the script expects after it (tools/fat_compat.py: MODIFIED).
void modify(Fs& fs) {
    check(fs.rename("/hello.txt", "/dir/renamed hello.txt"), "rename");
    check(fs.rename("/many/measurement file 005.csv", "/many/MEASUREMENT FILE 005.CSV"), "rename case");
    for (int i = 10; i < 20; ++i) {
        char n[64];
        std::snprintf(n, sizeof n, "/many/measurement file %03d.csv", i);
        check(fs.remove(path(n)), n);
    }
    {
        auto f = check(fs.open("/big.bin", OpenMode::write | OpenMode::append), "append");
        const std::string more = content("/big.bin+", 5000);
        check(f.write(std::span(more)), "append");
    }
    check(fs.create_directory("/new dir"), "/new dir");
    put(fs, "/new dir/x.txt", 3);
    check(fs.remove("/empty"), "/empty");
    check(fs.sync(), "sync");
}

/// What the script expects after it on a PC's volume (tools/fat_compat.py: make_fixture).
void modify_pc(Fs& fs) {
    check(fs.rename("/hello.txt", "/Sub Dir/hello again.txt"), "rename");
    check(fs.remove("/UPPER.TXT"), "remove");
    {
        auto f = check(fs.open("/Sub Dir/data.bin", OpenMode::write | OpenMode::append), "append");
        const std::string more = content("/Sub Dir/data.bin+", 7000);
        check(f.write(std::span(more)), "append");
    }
    check(fs.create_directory("/from rto5s"), "/from rto5s");
    put(fs, "/from rto5s/new file.txt", 2500);
    check(fs.sync(), "sync");
}

/// A small tree for the seeds: long names, a directory beyond one cluster, a nested file.
void seed_tree(Fs& fs) {
    put(fs, "/hello.txt", 13);
    put(fs, "/Long File Name.txt", 700);
    check(fs.create_directory("/dir"), "/dir");
    check(fs.create_directory("/dir/sub"), "/dir/sub");
    put(fs, "/dir/sub/x.bin", 3000);
    for (int i = 0; i < 20; ++i) {
        char n[48];
        std::snprintf(n, sizeof n, "/dir/entry number %02d.txt", i);
        put(fs, n, static_cast<std::size_t>(i));
    }
}

int seeds(const std::string& directory) {
    std::filesystem::create_directories(directory);
    struct Seed {
        const char* name;
        std::uint64_t sectors;
        fat::FatType type;
    };
    for (const Seed& s : {Seed{"fat12", 256, fat::FatType::Fat12}, Seed{"fat16", 4400, fat::FatType::Fat16},
                          Seed{"fat32", 66'600, fat::FatType::Fat32}}) {
        const std::string image = directory + "/" + s.name + ".tmp";
        {
            ImageFile dev;
            dev.block_count = s.sectors;
            std::ofstream(image, std::ios::binary | std::ios::trunc).close();
            std::filesystem::resize_file(image, s.sectors * sd_block_size);
            dev.file.open(image, std::ios::in | std::ios::out | std::ios::binary);
            Fs fs{dev};
            check(fs.format({.type = s.type, .sectors_per_cluster = 1, .partitioning = fat::Partitioning::none, .label = "SEED"}),
                  s.name);
            check(fs.mount(), s.name);
            seed_tree(fs);
            check(fs.unmount(), s.name);
        }
        std::ifstream in(image, std::ios::binary);
        std::string data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        in.close();
        std::filesystem::remove(image);
        std::size_t end = data.find_last_not_of('\0');
        end = end == std::string::npos ? sd_block_size : (end / sd_block_size + 1) * sd_block_size;
        std::ofstream(directory + "/" + s.name, std::ios::binary).write(data.data(), static_cast<std::streamsize>(end));
        std::printf("%s: %zu bytes\n", s.name, end);
    }
    return 0;
}

std::uint32_t crc32(const std::string& s) {
    std::uint32_t c = 0xFFFF'FFFFu;
    for (char ch : s) {
        c ^= static_cast<std::uint8_t>(ch);
        for (int k = 0; k < 8; ++k) {
            c = (c >> 1) ^ (0xEDB8'8320u & (0u - (c & 1u)));
        }
    }
    return ~c;
}

void list(Fs& fs, const std::string& dir, std::vector<std::string>& out) {
    auto d = check(fs.open_directory(path(dir.empty() ? "/" : dir)), dir.c_str());
    for (;;) {
        auto e = check(d.next(), dir.c_str());
        if (!e) {
            return;
        }
        if (e->hidden || e->system) {
            continue;
        }
        const std::string p = dir + "/" + std::string(e->name());
        if (e->directory) {
            out.push_back("d " + p);
            list(fs, p, out);
            continue;
        }
        auto f = check(fs.open(path(p), OpenMode::read), p.c_str());
        std::string data(f.size(), '\0');
        std::size_t got = 0;
        while (got < data.size()) {
            const std::size_t n = check(f.read(std::span(data).subspan(got)), p.c_str());
            if (n == 0) {
                break;
            }
            got += n;
        }
        if (got != data.size()) {
            die(p.c_str(), Error::Corrupt);
        }
        char line[64];
        std::snprintf(line, sizeof line, "f %zu %08x ", data.size(), crc32(data));
        out.push_back(line + p);
    }
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 3) {
        std::fprintf(stderr, "usage: fat_tool make <image> <sectors> <auto|12|16|32> [spc] | list|modify|modify-pc <image>\n");
        return 2;
    }
    const std::string cmd = argv[1];
    const std::string image = argv[2];
    if (cmd == "seeds") {
        return seeds(image);
    }
    ImageFile dev;
    if (cmd == "make") {
        if (argc < 5) {
            return 2;
        }
        dev.block_count = std::stoull(argv[3]);
        std::ofstream(image, std::ios::binary | std::ios::trunc).close();
        std::filesystem::resize_file(image, dev.block_count * sd_block_size);
    } else {
        dev.block_count = std::filesystem::file_size(image) / sd_block_size;
    }
    dev.file.open(image, std::ios::in | std::ios::out | std::ios::binary);
    if (!dev.file) {
        std::fprintf(stderr, "fat_tool: %s does not open\n", image.c_str());
        return 1;
    }
    static Fs fs{dev};  // static: the object is large and must outlive its handles
    if (cmd == "make") {
        fat::FormatOptions o{.label = "RTOS FS"};
        const std::string type = argv[4];
        if (type != "auto") {
            o.type = type == "12" ? fat::FatType::Fat12 : type == "16" ? fat::FatType::Fat16 : fat::FatType::Fat32;
        }
        if (argc > 5) {
            o.sectors_per_cluster = static_cast<std::uint32_t>(std::stoul(argv[5]));
        }
        check(fs.format(o), "format");
        check(fs.mount(), "mount");
        make_tree(fs);
    } else {
        check(fs.mount(), "mount");
        if (cmd == "modify") {
            modify(fs);
        } else if (cmd == "modify-pc") {
            modify_pc(fs);
        } else if (cmd == "list") {
            std::vector<std::string> out;
            list(fs, "", out);
            std::ranges::sort(out);
            for (const auto& l : out) {
                std::printf("%s\n", l.c_str());
            }
        } else {
            return 2;
        }
    }
    check(fs.unmount(), "unmount");
    return 0;
}
