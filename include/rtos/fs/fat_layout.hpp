// SPDX-License-Identifier: EUPL-1.2
//
// The on-disk format of FAT12/16/32 (Microsoft "FAT32 File System Specification" 1.03, the VFAT
// long-name extension), as constexpr functions over 512-byte sectors: boot sector parsing with
// every field checked (a corrupt or hostile medium yields Error::Corrupt, never an out-of-range
// access), the format plan for a new volume (type, cluster size, FAT size, alignment), short names
// (8.3, "~n" tails, the NT case bits), long-name entries and their checksum, DOS time stamps.
// No I/O: rtos::fs::Fat uses these on its sector cache; the host tests check them directly.
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

#include "rtos/fs/error.hpp"
#include "rtos/fs/path.hpp"
#include "rtos/fs/types.hpp"

namespace rtos::fs::fat {

inline constexpr std::uint32_t sector_bytes = 512;
inline constexpr std::uint32_t entry_bytes = 32;
inline constexpr std::uint32_t entries_per_sector = sector_bytes / entry_bytes;
/// A directory has at most 65536 entries (the spec's limit; the ".." walk and the tails rely on it).
inline constexpr std::uint32_t max_directory_entries = 65536;

using Sector = std::span<std::byte, sector_bytes>;
using ConstSector = std::span<const std::byte, sector_bytes>;

// ---- little-endian fields ------------------------------------------------------------------------

[[nodiscard]] constexpr std::uint16_t le16(std::span<const std::byte> s, std::size_t at) noexcept {
    return static_cast<std::uint16_t>(std::to_integer<std::uint16_t>(s[at]) | std::to_integer<std::uint16_t>(s[at + 1]) << 8);
}
[[nodiscard]] constexpr std::uint32_t le32(std::span<const std::byte> s, std::size_t at) noexcept {
    return le16(s, at) | static_cast<std::uint32_t>(le16(s, at + 2)) << 16;
}
constexpr void put16(std::span<std::byte> s, std::size_t at, std::uint16_t v) noexcept {
    s[at] = static_cast<std::byte>(v & 0xFF);
    s[at + 1] = static_cast<std::byte>(v >> 8);
}
constexpr void put32(std::span<std::byte> s, std::size_t at, std::uint32_t v) noexcept {
    put16(s, at, static_cast<std::uint16_t>(v & 0xFFFF));
    put16(s, at + 2, static_cast<std::uint16_t>(v >> 16));
}
[[nodiscard]] constexpr std::uint8_t u8(std::span<const std::byte> s, std::size_t at) noexcept {
    return std::to_integer<std::uint8_t>(s[at]);
}

// ---- volume geometry -------------------------------------------------------------------------------

enum class FatType : std::uint8_t { Fat12, Fat16, Fat32 };

/// The type by cluster count, the spec's only rule.
[[nodiscard]] constexpr FatType type_for(std::uint32_t clusters) noexcept {
    return clusters < 4085 ? FatType::Fat12 : clusters < 65525 ? FatType::Fat16 : FatType::Fat32;
}

/// Where everything of a volume is, in sectors from the volume's first sector.
struct Geometry {
    FatType type = FatType::Fat12;
    std::uint32_t total_sectors = 0;
    std::uint32_t reserved_sectors = 0;
    std::uint32_t fat_count = 0;
    std::uint32_t fat_sectors = 0;      ///< of one FAT
    std::uint32_t root_entries = 0;     ///< FAT12/16: the fixed root directory; FAT32: 0
    std::uint32_t sectors_per_cluster = 0;
    std::uint32_t cluster_count = 0;    ///< data clusters: numbers 2 .. cluster_count + 1
    std::uint32_t root_cluster = 0;     ///< FAT32: the root directory's first cluster
    std::uint32_t fsinfo_sector = 0;    ///< FAT32: 0 = none
    std::uint32_t backup_boot_sector = 0;

    [[nodiscard]] constexpr std::uint32_t fat_start() const noexcept { return reserved_sectors; }
    [[nodiscard]] constexpr std::uint32_t root_start() const noexcept { return reserved_sectors + fat_count * fat_sectors; }
    [[nodiscard]] constexpr std::uint32_t root_sectors() const noexcept {
        return (root_entries * entry_bytes + sector_bytes - 1) / sector_bytes;
    }
    [[nodiscard]] constexpr std::uint32_t data_start() const noexcept { return root_start() + root_sectors(); }
    [[nodiscard]] constexpr std::uint32_t cluster_bytes() const noexcept { return sectors_per_cluster * sector_bytes; }
    [[nodiscard]] constexpr std::uint32_t max_cluster() const noexcept { return cluster_count + 1; }
    [[nodiscard]] constexpr std::uint32_t cluster_sector(std::uint32_t cluster) const noexcept {
        return data_start() + (cluster - 2) * sectors_per_cluster;
    }
    /// Bits of a FAT entry.
    [[nodiscard]] constexpr std::uint32_t entry_bits() const noexcept {
        return type == FatType::Fat12 ? 12 : type == FatType::Fat16 ? 16 : 32;
    }
    /// The smallest end-of-chain value, the bad-cluster mark and what is written as end of chain.
    [[nodiscard]] constexpr std::uint32_t eoc_min() const noexcept {
        return type == FatType::Fat12 ? 0xFF8 : type == FatType::Fat16 ? 0xFFF8 : 0x0FFF'FFF8;
    }
    [[nodiscard]] constexpr std::uint32_t eoc() const noexcept {
        return type == FatType::Fat12 ? 0xFFF : type == FatType::Fat16 ? 0xFFFF : 0x0FFF'FFFF;
    }
    /// The sectors one FAT needs for `clusters` (+ the two reserved entries).
    [[nodiscard]] static constexpr std::uint32_t fat_sectors_for(FatType t, std::uint32_t clusters) noexcept {
        const std::uint64_t entries = static_cast<std::uint64_t>(clusters) + 2;
        const std::uint64_t bytes = t == FatType::Fat12 ? (entries * 3 + 1) / 2 : entries * (t == FatType::Fat16 ? 2 : 4);
        return static_cast<std::uint32_t>((bytes + sector_bytes - 1) / sector_bytes);
    }
};

/// The boot sector's geometry; `available` = the sectors the device has from the volume's start.
/// Corrupt for anything inconsistent, Unsupported for sector sizes other than 512.
[[nodiscard]] constexpr Result<Geometry> parse_boot_sector(ConstSector s, std::uint64_t available) noexcept {
    const std::uint8_t jump = u8(s, 0);
    if ((jump != 0xEB && jump != 0xE9) || le16(s, 510) != 0xAA55) {
        return fail(Error::Corrupt);
    }
    if (le16(s, 11) != sector_bytes) {
        return fail(le16(s, 11) == 1024 || le16(s, 11) == 2048 || le16(s, 11) == 4096 ? Error::Unsupported : Error::Corrupt);
    }
    Geometry g;
    g.sectors_per_cluster = u8(s, 13);
    if (g.sectors_per_cluster == 0 || (g.sectors_per_cluster & (g.sectors_per_cluster - 1)) != 0) {
        return fail(Error::Corrupt);
    }
    g.reserved_sectors = le16(s, 14);
    g.fat_count = u8(s, 16);
    g.root_entries = le16(s, 17);
    g.total_sectors = le16(s, 19) != 0 ? le16(s, 19) : le32(s, 32);
    const std::uint32_t fat16_size = le16(s, 22);
    g.fat_sectors = fat16_size != 0 ? fat16_size : le32(s, 36);
    if (g.reserved_sectors == 0 || g.fat_count == 0 || g.fat_count > 4 || g.fat_sectors == 0 || g.total_sectors == 0 ||
        g.total_sectors > available) {
        return fail(Error::Corrupt);
    }
    const std::uint64_t data_start = static_cast<std::uint64_t>(g.reserved_sectors) +
                                     static_cast<std::uint64_t>(g.fat_count) * g.fat_sectors + g.root_sectors();
    if (data_start >= g.total_sectors) {
        return fail(Error::Corrupt);
    }
    g.cluster_count = static_cast<std::uint32_t>((g.total_sectors - data_start) / g.sectors_per_cluster);
    if (g.cluster_count == 0 || g.cluster_count > 0x0FFF'FFF5 - 2) {
        return fail(Error::Corrupt);
    }
    g.type = type_for(g.cluster_count);
    if (g.type == FatType::Fat32) {
        if (fat16_size != 0 || g.root_entries != 0 || le16(s, 42) != 0) {  // FAT32 fields, version 0.0
            return fail(Error::Corrupt);
        }
        g.root_cluster = le32(s, 44);
        if (g.root_cluster < 2 || g.root_cluster > g.max_cluster()) {
            return fail(Error::Corrupt);
        }
        const std::uint16_t fsinfo = le16(s, 48);
        g.fsinfo_sector = fsinfo != 0 && fsinfo != 0xFFFF && fsinfo < g.reserved_sectors ? fsinfo : 0;
        const std::uint16_t backup = le16(s, 50);
        g.backup_boot_sector = backup != 0 && backup != 0xFFFF && backup < g.reserved_sectors ? backup : 0;
    } else if (g.root_entries == 0) {
        return fail(Error::Corrupt);
    }
    if (Geometry::fat_sectors_for(g.type, g.cluster_count) > g.fat_sectors) {
        return fail(Error::Corrupt);  // the FAT cannot describe every cluster
    }
    return g;
}

/// Sector 0 of a medium: a FAT boot sector itself ("superfloppy") -> 0; else a partition table
/// whose first entry is a FAT partition -> its first sector. NotFound if neither.
[[nodiscard]] constexpr Result<std::uint32_t> volume_start(ConstSector s, std::uint64_t device_sectors) noexcept {
    if (parse_boot_sector(s, device_sectors)) {
        return 0u;
    }
    if (le16(s, 510) != 0xAA55) {
        return fail(Error::NotFound);
    }
    constexpr std::array<std::uint8_t, 6> fat_types{0x01, 0x04, 0x06, 0x0B, 0x0C, 0x0E};
    const std::uint8_t type = u8(s, 446 + 4);
    const std::uint32_t start = le32(s, 446 + 8);
    const std::uint32_t size = le32(s, 446 + 12);
    if (std::ranges::find(fat_types, type) == fat_types.end() || start == 0 || size == 0 ||
        static_cast<std::uint64_t>(start) + size > device_sectors) {
        return fail(Error::NotFound);
    }
    return start;
}

// ---- formatting --------------------------------------------------------------------------------------

enum class Partitioning : std::uint8_t {
    automatic,  ///< a partition table from 64 MB on (SD cards), none below (internal flash)
    none,       ///< the volume starts at sector 0
    mbr,        ///< one primary partition, aligned to 4 MB (SD Association's recommendation)
};

struct FormatOptions {
    std::optional<FatType> type{};          ///< default: by size
    std::uint32_t sectors_per_cluster = 0;  ///< 0: by size (Microsoft's defaults)
    Partitioning partitioning = Partitioning::automatic;
    std::string_view label = "NO NAME";     ///< up to 11 characters: A-Z 0-9 space - _
    std::uint32_t volume_id = 0;            ///< 0: derived from the clock
};

/// A planned volume: its geometry and where it starts on the device (0 or the partition).
struct FormatPlan {
    Geometry geometry;
    std::uint32_t volume_start = 0;
    std::uint8_t partition_type = 0;  ///< 0: no partition table
};

namespace detail {

/// Microsoft's default cluster sizes (fatgen103), FAT12 the smallest cluster that stays below 4085.
[[nodiscard]] constexpr std::uint32_t default_cluster(FatType t, std::uint32_t sectors) noexcept {
    switch (t) {
        case FatType::Fat12: {
            std::uint32_t spc = 1;
            while (spc < 64 && sectors / spc >= 4085 - 16) {
                spc *= 2;
            }
            return spc;
        }
        case FatType::Fat16:
            return sectors <= 32'680 ? 2 : sectors <= 262'144 ? 4 : sectors <= 524'288 ? 8 : sectors <= 1'048'576 ? 16
                 : sectors <= 2'097'152 ? 32 : 64;
        case FatType::Fat32:
            return sectors <= 532'480 ? 1 : sectors <= 16'777'216 ? 8 : sectors <= 33'554'432 ? 16 : sectors <= 67'108'864 ? 32
                 : 64;
    }
    return 1;
}

}  // namespace detail

/// The layout of a new volume on a device of `device_sectors`.
[[nodiscard]] constexpr Result<FormatPlan> plan_format(std::uint64_t device_sectors, const FormatOptions& o) noexcept {
    if (device_sectors > 0xFFFF'FFFFull) {
        device_sectors = 0xFFFF'FFFFull;  // FAT32's 32-bit sector count: 2 TB
    }
    FormatPlan plan;
    const bool partition = o.partitioning == Partitioning::mbr ||
                           (o.partitioning == Partitioning::automatic && device_sectors >= 131'072);
    if (partition) {
        plan.volume_start = device_sectors >= 131'072 ? 8192 : 64;
        if (device_sectors <= plan.volume_start + 64) {
            return fail(Error::NoSpace);
        }
    }
    const auto total = static_cast<std::uint32_t>(device_sectors - plan.volume_start);
    const FatType type = o.type ? *o.type : total < 32'768 ? FatType::Fat12 : total < 1'048'576 ? FatType::Fat16 : FatType::Fat32;
    const std::uint32_t spc = o.sectors_per_cluster != 0 ? o.sectors_per_cluster : detail::default_cluster(type, total);
    if (spc == 0 || spc > 128 || (spc & (spc - 1)) != 0) {
        return fail(Error::InvalidArgument);
    }
    Geometry& g = plan.geometry;
    g.type = type;
    g.total_sectors = total;
    g.sectors_per_cluster = spc;
    g.fat_count = 2;
    g.reserved_sectors = type == FatType::Fat32 ? 32 : 1;
    g.root_entries = type == FatType::Fat32 ? 0 : 512;
    g.fat_sectors = 1;
    // grow the FAT until it covers the clusters that remain beside it, then align the data region
    // to the cluster size (and the partition's 4 MB) by padding the reserved area
    for (int round = 0; round < 64; ++round) {
        const std::uint64_t before = static_cast<std::uint64_t>(g.reserved_sectors) + g.fat_count * g.fat_sectors + g.root_sectors();
        if (before >= total) {
            return fail(Error::NoSpace);
        }
        g.cluster_count = static_cast<std::uint32_t>((total - before) / spc);
        const std::uint32_t needed = Geometry::fat_sectors_for(type, g.cluster_count);
        if (needed > g.fat_sectors) {
            g.fat_sectors = needed;
            continue;
        }
        const std::uint32_t align = std::max<std::uint32_t>(spc, partition ? 8192 : 1);
        const std::uint32_t pad = (align - (plan.volume_start + g.data_start()) % align) % align;
        if (pad == 0 || g.reserved_sectors + pad > 0xFFFF) {
            break;
        }
        g.reserved_sectors += pad;
    }
    if (type_for(g.cluster_count) != type || Geometry::fat_sectors_for(type, g.cluster_count) > g.fat_sectors) {
        return fail(Error::InvalidArgument);  // the type does not fit this size and cluster
    }
    if (type == FatType::Fat32) {
        g.root_cluster = 2;
        g.fsinfo_sector = 1;
        g.backup_boot_sector = 6;
    }
    if (partition) {
        plan.partition_type = type == FatType::Fat32 ? 0x0C : type == FatType::Fat16 ? (total < 65'536 ? 0x04 : 0x06) : 0x01;
    }
    return plan;
}

/// The volume label as 11 characters (upper case, space padded); InvalidName if not A-Z 0-9 space - _.
[[nodiscard]] constexpr Result<std::array<char, 11>> label_field(std::string_view label) noexcept {
    std::array<char, 11> f{};
    f.fill(' ');
    if (label.size() > 11) {
        return fail(Error::InvalidName);
    }
    for (std::size_t i = 0; i < label.size(); ++i) {
        char c = label[i];
        if (c >= 'a' && c <= 'z') {
            c = static_cast<char>(c - 'a' + 'A');
        }
        if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == ' ' || c == '-' || c == '_')) {
            return fail(Error::InvalidName);
        }
        f[i] = c;
    }
    return f;
}

/// The boot sector of a planned volume.
constexpr void write_boot_sector(const FormatPlan& p, const std::array<char, 11>& label, std::uint32_t volume_id,
                                 Sector s) noexcept {
    const Geometry& g = p.geometry;
    std::ranges::fill(s, std::byte{0});
    const bool fat32 = g.type == FatType::Fat32;
    s[0] = std::byte{0xEB};
    s[1] = std::byte{static_cast<std::uint8_t>(fat32 ? 0x58 : 0x3C)};
    s[2] = std::byte{0x90};
    constexpr std::string_view oem = "MSWIN4.1";  // fatgen103: the most compatible OEM name
    for (std::size_t i = 0; i < 8; ++i) {
        s[3 + i] = static_cast<std::byte>(oem[i]);
    }
    put16(s, 11, sector_bytes);
    s[13] = static_cast<std::byte>(g.sectors_per_cluster);
    put16(s, 14, static_cast<std::uint16_t>(g.reserved_sectors));
    s[16] = static_cast<std::byte>(g.fat_count);
    put16(s, 17, static_cast<std::uint16_t>(g.root_entries));
    if (!fat32 && g.total_sectors < 65'536) {
        put16(s, 19, static_cast<std::uint16_t>(g.total_sectors));
    } else {
        put32(s, 32, g.total_sectors);
    }
    s[21] = std::byte{0xF8};  // fixed disk
    put16(s, 24, 63);         // sectors per track, heads: the usual LBA translation
    put16(s, 26, 255);
    put32(s, 28, p.volume_start);  // hidden sectors
    std::size_t ext = 36;
    if (fat32) {
        put32(s, 36, g.fat_sectors);
        put32(s, 44, g.root_cluster);
        put16(s, 48, static_cast<std::uint16_t>(g.fsinfo_sector));
        put16(s, 50, static_cast<std::uint16_t>(g.backup_boot_sector));
        ext = 64;
    } else {
        put16(s, 22, static_cast<std::uint16_t>(g.fat_sectors));
    }
    s[ext] = std::byte{0x80};      // drive number
    s[ext + 2] = std::byte{0x29};  // extended boot signature: the next three fields are valid
    put32(s, ext + 3, volume_id);
    for (std::size_t i = 0; i < 11; ++i) {
        s[ext + 7 + i] = static_cast<std::byte>(label[i]);
    }
    const std::string_view fs_type = g.type == FatType::Fat12 ? "FAT12   " : g.type == FatType::Fat16 ? "FAT16   " : "FAT32   ";
    for (std::size_t i = 0; i < 8; ++i) {
        s[ext + 18 + i] = static_cast<std::byte>(fs_type[i]);
    }
    // boot code: "int 18h" (no bootable system), then halt
    const std::size_t code = ext + 26;
    s[code] = std::byte{0xCD};
    s[code + 1] = std::byte{0x18};
    s[code + 2] = std::byte{0xEB};
    s[code + 3] = std::byte{0xFE};
    put16(s, 510, 0xAA55);
}

/// The FAT32 FSInfo sector with a free count and a next-free hint (0xFFFFFFFF: unknown).
constexpr void write_fsinfo(std::uint32_t free_clusters, std::uint32_t next_free, Sector s) noexcept {
    std::ranges::fill(s, std::byte{0});
    put32(s, 0, 0x4161'5252);
    put32(s, 484, 0x6141'7272);
    put32(s, 488, free_clusters);
    put32(s, 492, next_free);
    put32(s, 508, 0xAA55'0000);
}
[[nodiscard]] constexpr bool fsinfo_valid(ConstSector s) noexcept {
    return le32(s, 0) == 0x4161'5252 && le32(s, 484) == 0x6141'7272 && le32(s, 508) == 0xAA55'0000;
}

/// A partition table with one primary partition.
constexpr void write_mbr(const FormatPlan& p, Sector s) noexcept {
    std::ranges::fill(s, std::byte{0});
    const std::size_t e = 446;
    // CHS fields: "beyond CHS", the partition is addressed by LBA only
    s[e + 1] = std::byte{0xFE};
    s[e + 2] = std::byte{0xFF};
    s[e + 3] = std::byte{0xFF};
    s[e + 4] = static_cast<std::byte>(p.partition_type);
    s[e + 5] = std::byte{0xFE};
    s[e + 6] = std::byte{0xFF};
    s[e + 7] = std::byte{0xFF};
    put32(s, e + 8, p.volume_start);
    put32(s, e + 12, p.geometry.total_sectors);
    put16(s, 510, 0xAA55);
}

// ---- directory entries ---------------------------------------------------------------------------------

namespace attr {
inline constexpr std::uint8_t read_only = 0x01, hidden = 0x02, system = 0x04, volume_id = 0x08, directory = 0x10,
                              archive = 0x20, long_name = 0x0F;
}
/// Byte 12 of a short entry (Windows NT): the base name / the extension is lower case.
inline constexpr std::uint8_t case_lower_base = 0x08, case_lower_ext = 0x10;
inline constexpr std::uint8_t deleted = 0xE5;

using RawName = std::array<char, 11>;

struct ShortName {
    RawName raw{};
    std::uint8_t case_flags = 0;
};

namespace detail {
[[nodiscard]] constexpr bool short_char(char c) noexcept {
    if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) {
        return true;
    }
    return fs::detail::find("!#$%&'()-@^_`{}~", c) != std::string_view::npos;  // not contains(): see detail::find
}
[[nodiscard]] constexpr char upper(char c) noexcept { return c >= 'a' && c <= 'z' ? static_cast<char>(c - 'a' + 'A') : c; }
[[nodiscard]] constexpr char lower(char c) noexcept { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; }
/// The case of a part: 0 no letters, 1 all upper, 2 all lower, 3 mixed.
[[nodiscard]] constexpr int case_of(std::string_view s) noexcept {
    int c = 0;
    for (const char ch : s) {
        if (ch >= 'A' && ch <= 'Z') {
            c |= 1;
        } else if (ch >= 'a' && ch <= 'z') {
            c |= 2;
        }
    }
    return c;
}
}  // namespace detail

/// `name` as a short name alone (no long-name entries): 1-8 + 0-3 valid characters, each part in
/// one case (lower case kept by the NT case bits). std::nullopt: it needs a long name.
[[nodiscard]] constexpr std::optional<ShortName> exact_short_name(std::string_view name) noexcept {
    const std::size_t dot = fs::detail::find(name, '.');  // not find(): see detail::find
    const std::string_view base = name.substr(0, dot);
    const std::string_view ext = dot == std::string_view::npos ? std::string_view{} : name.substr(dot + 1);
    if (base.empty() || base.size() > 8 || ext.size() > 3 || fs::detail::find(ext, '.') != std::string_view::npos || (dot != std::string_view::npos && ext.empty())) {
        return std::nullopt;
    }
    ShortName n;
    n.raw.fill(' ');
    for (std::size_t i = 0; i < base.size(); ++i) {
        if (!detail::short_char(detail::upper(base[i]))) {
            return std::nullopt;
        }
        n.raw[i] = detail::upper(base[i]);
    }
    for (std::size_t i = 0; i < ext.size(); ++i) {
        if (!detail::short_char(detail::upper(ext[i]))) {
            return std::nullopt;
        }
        n.raw[8 + i] = detail::upper(ext[i]);
    }
    const int cb = detail::case_of(base);
    const int ce = detail::case_of(ext);
    if (cb == 3 || ce == 3) {
        return std::nullopt;
    }
    n.case_flags = static_cast<std::uint8_t>((cb == 2 ? case_lower_base : 0) | (ce == 2 ? case_lower_ext : 0));
    return n;
}

/// The basis of a generated short name (Windows' rules: upper case, no spaces or leading dots,
/// characters a short name cannot hold become '_', the extension after the last dot).
[[nodiscard]] constexpr ShortName basis_name(std::string_view name) noexcept {
    ShortName n;
    n.raw.fill(' ');
    while (!name.empty() && name.front() == '.') {
        name.remove_prefix(1);
    }
    const std::size_t dot = name.rfind('.');
    const std::string_view base = name.substr(0, dot);
    const std::string_view ext = dot == std::string_view::npos ? std::string_view{} : name.substr(dot + 1);
    const auto copy = [](std::string_view from, std::span<char> to) {
        std::size_t k = 0;
        for (std::size_t i = 0; i < from.size() && k < to.size(); ++i) {
            const char c = detail::upper(from[i]);
            if (c == ' ' || c == '.') {
                continue;
            }
            if (static_cast<unsigned char>(c) >= 0x80) {
                // one '_' per UTF-8 sequence
                if ((static_cast<unsigned char>(c) & 0xC0) == 0x80) {
                    continue;
                }
                to[k++] = '_';
                continue;
            }
            to[k++] = detail::short_char(c) ? c : '_';
        }
        return k;
    };
    if (copy(base, std::span(n.raw).first(8)) == 0) {
        n.raw[0] = '_';
    }
    copy(ext, std::span(n.raw).subspan(8, 3));
    return n;
}

/// `basis` with the numeric tail "~n" (n >= 1), the base cut to make room.
[[nodiscard]] constexpr RawName with_tail(const RawName& basis, std::uint32_t n) noexcept {
    std::array<char, 8> digits{};
    std::size_t d = 0;
    for (std::uint32_t v = n; v != 0 || d == 0; v /= 10) {
        digits[d++] = static_cast<char>('0' + v % 10);
    }
    std::size_t base_len = 0;
    while (base_len < 8 && basis[base_len] != ' ') {
        ++base_len;
    }
    const std::size_t keep = std::min(base_len, 8 - (d + 1));
    RawName r = basis;
    std::size_t k = keep;
    r[k++] = '~';
    while (d > 0) {
        r[k++] = digits[--d];
    }
    while (k < 8) {
        r[k++] = ' ';
    }
    return r;
}

/// The checksum long-name entries carry of their short name.
[[nodiscard]] constexpr std::uint8_t name_checksum(const RawName& raw) noexcept {
    std::uint8_t sum = 0;
    for (const char c : raw) {
        sum = static_cast<std::uint8_t>(((sum & 1) << 7) + (sum >> 1) + static_cast<std::uint8_t>(c));
    }
    return sum;
}

/// A short name as text: "NAME.EXT" (case bits applied; bytes >= 0x80 as Latin-1, 0x05 as 0xE5).
/// Returns the length written into `out` (at most 24 bytes).
constexpr std::size_t short_name_text(const RawName& raw, std::uint8_t case_flags, std::span<char, 24> out) noexcept {
    std::size_t k = 0;
    const auto put = [&](char c, bool lower) {
        auto b = static_cast<std::uint8_t>(c);
        if (k == 0 && b == 0x05) {
            b = 0xE5;
        }
        if (b >= 0x80) {
            out[k++] = static_cast<char>(0xC0 | (b >> 6));
            out[k++] = static_cast<char>(0x80 | (b & 0x3F));
        } else {
            out[k++] = lower ? detail::lower(c) : c;
        }
    };
    std::size_t base_end = 8;
    while (base_end > 0 && raw[base_end - 1] == ' ') {
        --base_end;
    }
    std::size_t ext_end = 11;
    while (ext_end > 8 && raw[ext_end - 1] == ' ') {
        --ext_end;
    }
    for (std::size_t i = 0; i < base_end; ++i) {
        put(raw[i], (case_flags & case_lower_base) != 0);
    }
    if (ext_end > 8) {
        out[k++] = '.';
        for (std::size_t i = 8; i < ext_end; ++i) {
            put(raw[i], (case_flags & case_lower_ext) != 0);
        }
    }
    return k;
}

/// Names compare like Windows for ASCII (case-insensitive); other characters must match exactly.
[[nodiscard]] constexpr bool same_name(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (detail::upper(a[i]) != detail::upper(b[i])) {
            return false;
        }
    }
    return true;
}

// ---- long names ------------------------------------------------------------------------------------

/// UTF-16 code units per long-name entry and their byte offsets in it.
inline constexpr std::size_t lfn_units_per_entry = 13;
inline constexpr std::array<std::uint8_t, 13> lfn_unit_offsets{1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30};
inline constexpr std::size_t max_lfn_entries = (max_name_units + lfn_units_per_entry - 1) / lfn_units_per_entry;  // 20

using Utf16Name = std::array<char16_t, max_name_units>;

/// A valid name (rtos::fs::valid_name) in UTF-16; returns the units written.
constexpr std::size_t to_utf16(std::string_view name, Utf16Name& out) noexcept {
    std::size_t n = 0;
    for (std::size_t i = 0; i < name.size() && n < out.size();) {
        const std::int32_t cp = next_code_point(name, i);
        if (cp >= 0x10000) {
            if (n + 2 > out.size()) {
                break;
            }
            const std::int32_t v = cp - 0x10000;
            out[n++] = static_cast<char16_t>(0xD800 + (v >> 10));
            out[n++] = static_cast<char16_t>(0xDC00 + (v & 0x3FF));
        } else {
            out[n++] = static_cast<char16_t>(cp < 0 ? '_' : cp);
        }
    }
    return n;
}

/// UTF-16 units to UTF-8 into `out`; the bytes written, or std::nullopt if they do not fit or the
/// units are no valid UTF-16 (unpaired surrogates).
constexpr std::optional<std::size_t> to_utf8(std::span<const char16_t> units, std::span<char> out) noexcept {
    std::size_t k = 0;
    for (std::size_t i = 0; i < units.size(); ++i) {
        std::uint32_t cp = units[i];
        if (cp >= 0xD800 && cp <= 0xDBFF) {
            if (i + 1 >= units.size() || units[i + 1] < 0xDC00 || units[i + 1] > 0xDFFF) {
                return std::nullopt;
            }
            cp = 0x10000 + ((cp - 0xD800) << 10) + (units[++i] - 0xDC00);
        } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
            return std::nullopt;
        }
        const std::size_t len = cp < 0x80 ? 1 : cp < 0x800 ? 2 : cp < 0x10000 ? 3 : 4;
        if (k + len > out.size()) {
            return std::nullopt;
        }
        if (len == 1) {
            out[k++] = static_cast<char>(cp);
        } else if (len == 2) {
            out[k++] = static_cast<char>(0xC0 | (cp >> 6));
            out[k++] = static_cast<char>(0x80 | (cp & 0x3F));
        } else if (len == 3) {
            out[k++] = static_cast<char>(0xE0 | (cp >> 12));
            out[k++] = static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out[k++] = static_cast<char>(0x80 | (cp & 0x3F));
        } else {
            out[k++] = static_cast<char>(0xF0 | (cp >> 18));
            out[k++] = static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
            out[k++] = static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out[k++] = static_cast<char>(0x80 | (cp & 0x3F));
        }
    }
    return k;
}

// ---- time stamps -------------------------------------------------------------------------------------

[[nodiscard]] constexpr std::uint16_t dos_date(const DateTime& t) noexcept {
    const std::uint16_t y = static_cast<std::uint16_t>(std::clamp<int>(t.year, 1980, 2107) - 1980);
    return static_cast<std::uint16_t>(y << 9 | std::clamp<int>(t.month, 1, 12) << 5 | std::clamp<int>(t.day, 1, 31));
}
[[nodiscard]] constexpr std::uint16_t dos_time(const DateTime& t) noexcept {
    return static_cast<std::uint16_t>(std::min<int>(t.hour, 23) << 11 | std::min<int>(t.minute, 59) << 5 |
                                      std::min<int>(t.second, 59) / 2);
}
[[nodiscard]] constexpr DateTime from_dos(std::uint16_t date, std::uint16_t time) noexcept {
    DateTime t;
    t.year = static_cast<std::uint16_t>(1980 + (date >> 9));
    t.month = static_cast<std::uint8_t>((date >> 5) & 0x0F);
    t.day = static_cast<std::uint8_t>(date & 0x1F);
    t.hour = static_cast<std::uint8_t>(time >> 11);
    t.minute = static_cast<std::uint8_t>((time >> 5) & 0x3F);
    t.second = static_cast<std::uint8_t>((time & 0x1F) * 2);
    return t;
}

}  // namespace rtos::fs::fat
