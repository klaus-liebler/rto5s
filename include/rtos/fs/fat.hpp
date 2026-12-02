// SPDX-License-Identifier: MIT
//
// FAT12/16/32 with long names (VFAT) on any BlockDevice: SD cards that a PC reads and writes, or a
// volume in internal flash (FlashDisk). No heap, no exFAT, one thread per volume (no locks).
//
//   rtos::fs::Fat<SdCard<Host>> fs{card};
//   if (!fs.mount()) { fs.format(); fs.mount(); }
//   if (auto f = fs.open("/LOGS/today.csv", OpenMode::write | OpenMode::create | OpenMode::append)) {
//       f->write(std::as_bytes(std::span(line)));
//   }                                                      // closed (and synced) here
//   for (auto d = fs.open_directory("/LOGS"); d;) {
//       auto e = d->next(); if (!e || !*e) break;  ...  (*e)->name(), (*e)->size
//   }
//
// Layout (fat_layout.hpp): a partition table's first FAT partition or a volume from sector 0;
// FAT12/16/32 by cluster count; long names of up to 255 UTF-16 units, short names generated with
// "~n" tails and the NT lower-case bits (a lower-case 8.3 name needs no long entries); both FAT
// copies written; FSInfo kept (FAT32). Names compare case-insensitively for ASCII.
//
// Caching: FatConfig::cache_sectors sectors (write-back, least recently used). Whole sectors of a
// file go straight between the device and the caller's buffer (several blocks per command where
// clusters are contiguous) if the buffer is word aligned and where the device's DMA reaches; the
// rest goes through the cache. Nothing reaches the medium before sync(), File::sync()/close(),
// unmount() or a cache eviction: call sync() where a power loss must not lose the data.
//
// Handles (File, Directory) refer to the Fat object, which must outlive them and stays where it is;
// after unmount() or a new mount() they fail with NotMounted. A file is open at most once for
// writing (Busy otherwise); an open file cannot be removed or renamed.
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <string_view>
#include <type_traits>
#include <utility>

#include "rtos/fs/error.hpp"
#include "rtos/fs/fat_layout.hpp"
#include "rtos/fs/path.hpp"
#include "rtos/fs/types.hpp"
#include "rtos/storage/block_device.hpp"

namespace rtos::fs {

struct FatConfig {
    std::size_t cache_sectors = 4;   ///< >= 2
    std::size_t max_open_files = 4;  ///< 1 .. 255
};

/// The element types a file reads into and writes from.
template <class T>
concept ByteLike = std::same_as<std::remove_const_t<T>, std::byte> || std::same_as<std::remove_const_t<T>, char> ||
                   std::same_as<std::remove_const_t<T>, unsigned char>;

template <storage::BlockDevice Device, FatConfig Config = FatConfig{}, Clock TimeSource = NoClock>
class Fat {
    static_assert(Config.cache_sectors >= 2, "two sectors at least: FAT12 entries span sector boundaries");
    static_assert(Config.max_open_files >= 1 && Config.max_open_files <= 255);

    using Geometry = fat::Geometry;
    static constexpr std::uint32_t sector = fat::sector_bytes;
    static constexpr std::uint32_t unknown = 0xFFFF'FFFF;

    // ---- what the handles and the directory code share ----------------------------------------------

    struct EntryPos {
        std::uint32_t lba = 0;
        std::uint16_t offset = 0;
        friend constexpr bool operator==(const EntryPos&, const EntryPos&) noexcept = default;
    };
    using RawEntry = std::array<std::byte, fat::entry_bytes>;

    /// A directory being read: its first cluster (0: the fixed root of FAT12/16) and where it is.
    struct DirCursor {
        std::uint32_t dir = 0;
        std::uint32_t index = 0;
        std::uint32_t cluster = 0;  ///< the cluster of entry `ordinal * entries per cluster`
        std::uint32_t ordinal = 0;
    };

    struct Found {
        Entry entry;
        RawEntry sfn{};
        std::uint32_t first_index = 0;  ///< the first long-name entry, or the short entry
        std::uint32_t sfn_index = 0;
        EntryPos sfn_pos{};
    };

    struct OpenFile {
        bool used = false;
        bool dirty = false;  ///< the directory entry needs size, cluster and time
        OpenMode mode{};
        EntryPos entry{};
        std::uint32_t first = 0;
        std::uint32_t size = 0;
        std::uint32_t position = 0;
        std::uint32_t cluster = 0;  ///< a cluster of the chain (0: none yet) ...
        std::uint32_t ordinal = 0;  ///< ... and its place in it
    };

public:
    using FatType = fat::FatType;
    using FormatOptions = fat::FormatOptions;

    // ---- handles ------------------------------------------------------------------------------

    class File {
    public:
        File() noexcept = default;
        File(File&& o) noexcept : fs_(std::exchange(o.fs_, nullptr)), slot_(o.slot_), generation_(o.generation_) {}
        File& operator=(File&& o) noexcept {
            if (this != &o) {
                (void)close();
                fs_ = std::exchange(o.fs_, nullptr);
                slot_ = o.slot_;
                generation_ = o.generation_;
            }
            return *this;
        }
        File(const File&) = delete;
        File& operator=(const File&) = delete;
        ~File() { (void)close(); }

        [[nodiscard]] bool is_open() const noexcept { return fs_ != nullptr; }

        /// Up to out.size() bytes from the position; 0 at the end.
        template <ByteLike T, std::size_t N>
        Result<std::size_t> read(std::span<T, N> out) noexcept {
            auto f = state();
            if (!f) {
                return fail(f.error());
            }
            return fs_->file_read(**f, std::as_writable_bytes(out));
        }
        /// All of `in` at the position (the end with OpenMode::append); fewer bytes only if the
        /// volume ran full after some were written (NoSpace if none).
        template <ByteLike T, std::size_t N>
        Result<std::size_t> write(std::span<T, N> in) noexcept {
            auto f = state();
            if (!f) {
                return fail(f.error());
            }
            return fs_->file_write(**f, std::as_bytes(in));
        }
        /// To `offset` (at most the size).
        Result<> seek(std::uint32_t offset) noexcept {
            auto f = state();
            if (!f) {
                return fail(f.error());
            }
            if (offset > (*f)->size) {
                return fail(Error::InvalidArgument);
            }
            (*f)->position = offset;
            return {};
        }
        /// Cuts the file at the position.
        Result<> truncate() noexcept {
            auto f = state();
            if (!f) {
                return fail(f.error());
            }
            return fs_->file_truncate(**f);
        }
        /// The directory entry, and everything cached, to the medium.
        Result<> sync() noexcept {
            auto f = state();
            if (!f) {
                return fail(f.error());
            }
            return fs_->sync();
        }
        /// Syncs a file opened for writing and frees its slot.
        Result<> close() noexcept {
            if (fs_ == nullptr) {
                return {};
            }
            Result<> r;
            if (generation_ == fs_->generation_) {
                OpenFile& f = fs_->files_[slot_];
                if (has(f.mode, OpenMode::write)) {
                    r = fs_->sync();
                }
                f.used = false;
            }
            fs_ = nullptr;
            return r;
        }
        [[nodiscard]] std::uint32_t size() const noexcept {
            auto f = state();
            return f ? (*f)->size : 0;
        }
        [[nodiscard]] std::uint32_t position() const noexcept {
            auto f = state();
            return f ? (*f)->position : 0;
        }

    private:
        friend class Fat;
        File(Fat* fs, std::uint8_t slot, std::uint32_t generation) noexcept : fs_(fs), slot_(slot), generation_(generation) {}
        Result<OpenFile*> state() const noexcept {
            if (fs_ == nullptr || generation_ != fs_->generation_) {
                return fail(Error::NotMounted);
            }
            return &fs_->files_[slot_];
        }
        Fat* fs_ = nullptr;
        std::uint8_t slot_ = 0;
        std::uint32_t generation_ = 0;
    };

    class Directory {
    public:
        /// The next entry ("." and ".." skipped); std::nullopt at the end.
        Result<std::optional<Entry>> next() noexcept {
            if (fs_ == nullptr || generation_ != fs_->generation_) {
                return fail(Error::NotMounted);
            }
            for (;;) {
                auto n = fs_->next_entry(cursor_);
                if (!n) {
                    return fail(n.error());
                }
                if (!*n) {
                    return std::optional<Entry>{};
                }
                if (!is_dot((*n)->sfn)) {
                    return std::optional<Entry>{(*n)->entry};
                }
            }
        }

    private:
        friend class Fat;
        Directory(Fat* fs, std::uint32_t dir, std::uint32_t generation) noexcept
            : fs_(fs), generation_(generation), cursor_{dir} {}
        Fat* fs_ = nullptr;
        std::uint32_t generation_ = 0;
        typename Fat::DirCursor cursor_;
    };


    explicit Fat(Device& device) noexcept : device_(device) {}
    Fat(const Fat&) = delete;
    Fat& operator=(const Fat&) = delete;

    // ---- volume --------------------------------------------------------------------------------

    /// Mounts the volume (the first FAT partition, or a volume from sector 0). Corrupt if there is
    /// no FAT file system.
    Result<> mount() noexcept {
        if (mounted_) {
            return {};
        }
        if (!reachable(buffers_.data(), sizeof buffers_)) {
            return fail(Error::Unsupported);  // place the Fat object where the device's DMA reaches
        }
        drop_cache();
        const std::uint64_t blocks = device_.blocks();
        auto s0 = load(0);
        if (!s0) {
            return fail(s0.error());
        }
        auto start = fat::volume_start(fat::ConstSector(*s0, sector), blocks);
        if (!start) {
            return fail(Error::Corrupt);
        }
        auto boot = load(*start);
        if (!boot) {
            return fail(boot.error());
        }
        auto g = fat::parse_boot_sector(fat::ConstSector(*boot, sector), blocks - *start);
        if (!g) {
            return fail(g.error());
        }
        g_ = *g;
        volume_start_ = *start;
        free_ = unknown;
        next_free_ = 2;
        fsinfo_dirty_ = false;
        if (g_.type == FatType::Fat32 && g_.fsinfo_sector != 0) {
            auto info = load(volume_start_ + g_.fsinfo_sector);
            if (!info) {
                return fail(info.error());
            }
            const fat::ConstSector s(*info, sector);
            if (fat::fsinfo_valid(s)) {
                const std::uint32_t free = fat::le32(s, 488);
                const std::uint32_t next = fat::le32(s, 492);
                free_ = free <= g_.cluster_count ? free : unknown;
                next_free_ = next >= 2 && next <= g_.max_cluster() ? next : 2;
            }
        }
        for (auto& f : files_) {
            f = OpenFile{};
        }
        mounted_ = true;
        ++generation_;
        return {};
    }

    /// Writes everything out and unmounts; open handles become invalid.
    Result<> unmount() noexcept {
        if (!mounted_) {
            return {};
        }
        const Result<> r = sync();
        mounted_ = false;
        ++generation_;
        drop_cache();
        return r;
    }

    [[nodiscard]] bool mounted() const noexcept { return mounted_; }

    /// Open files' directory entries, FSInfo and every cached sector to the medium.
    Result<> sync() noexcept {
        if (!mounted_) {
            return fail(Error::NotMounted);
        }
        for (auto& f : files_) {
            if (f.used && f.dirty) {
                if (auto r = write_entry(f); !r) {
                    return r;
                }
            }
        }
        if (fsinfo_dirty_ && g_.type == FatType::Fat32 && g_.fsinfo_sector != 0) {
            auto p = modify(volume_start_ + g_.fsinfo_sector);
            if (!p) {
                return fail(p.error());
            }
            const fat::Sector s(*p, sector);
            if (!fat::fsinfo_valid(s)) {
                fat::write_fsinfo(free_, next_free_, s);
            }
            fat::put32(s, 488, free_);
            fat::put32(s, 492, next_free_);
            fsinfo_dirty_ = false;
        }
        if (auto r = flush_cache(); !r) {
            return r;
        }
        if constexpr (requires { device_.flush(); }) {
            if (const auto st = device_.flush(); st != storage::SdStatus::Ok) {
                return fail(device_error(st));
            }
        }
        return {};
    }

    /// A new, empty file system on the whole device (unmounts first; Busy while files are open).
    /// Leaves the volume unmounted.
    Result<> format(const FormatOptions& options = {}) noexcept {
        for (const auto& f : files_) {
            if (mounted_ && f.used) {
                return fail(Error::Busy);
            }
        }
        (void)unmount();  // the old volume is being replaced: its write-back errors do not matter
        if (!reachable(buffers_.data(), sizeof buffers_)) {
            return fail(Error::Unsupported);
        }
        const auto plan = fat::plan_format(device_.blocks(), options);
        if (!plan) {
            return fail(plan.error());
        }
        const auto label = fat::label_field(options.label);
        if (!label) {
            return fail(label.error());
        }
        const DateTime now = TimeSource::now();
        std::uint32_t volume_id = options.volume_id;
        if (volume_id == 0) {
            volume_id = (static_cast<std::uint32_t>(fat::dos_date(now)) << 16 | fat::dos_time(now)) ^ 0x5EED'F00Du;
        }
        const Geometry& g = plan->geometry;
        const std::uint32_t v = plan->volume_start;
        drop_cache();
        // first the boot sector goes (a format cut short leaves no volume), last it is written; the
        // rest of the reserved region (up to 4 MB where it pads the data region to the card's
        // erase-block boundary) is never read: it stays as it is
        if (auto r = zero(v, 1); !r) {
            return r;
        }
        if (auto r = zero(v + g.fat_start(), g.fat_count * g.fat_sectors); !r) {
            return r;
        }
        const std::uint32_t root = g.type == FatType::Fat32 ? g.cluster_sector(g.root_cluster) : g.root_start();
        const std::uint32_t root_sectors = g.type == FatType::Fat32 ? g.sectors_per_cluster : g.root_sectors();
        if (auto r = zero(v + root, root_sectors); !r) {
            return r;
        }
        const auto buffer = fat::Sector(buffers_[0]);
        // the two reserved FAT entries (media byte, clean-shutdown bits) and FAT32's root cluster
        std::ranges::fill(buffer, std::byte{0});
        if (g.type == FatType::Fat12) {
            buffer[0] = std::byte{0xF8};
            buffer[1] = std::byte{0xFF};
            buffer[2] = std::byte{0xFF};
        } else if (g.type == FatType::Fat16) {
            fat::put32(buffer, 0, 0xFFFF'FFF8);
        } else {
            fat::put32(buffer, 0, 0x0FFF'FFF8);
            fat::put32(buffer, 4, 0x0FFF'FFFF);
            fat::put32(buffer, 8, 0x0FFF'FFFF);
        }
        for (std::uint32_t i = 0; i < g.fat_count; ++i) {
            if (auto r = put(v + g.fat_start() + i * g.fat_sectors, buffer); !r) {
                return r;
            }
        }
        if (options.label != "NO NAME" && !options.label.empty()) {
            std::ranges::fill(buffer, std::byte{0});
            for (std::size_t i = 0; i < 11; ++i) {
                buffer[i] = static_cast<std::byte>((*label)[i]);
            }
            buffer[11] = std::byte{fat::attr::volume_id};
            fat::put16(buffer, 22, fat::dos_time(now));
            fat::put16(buffer, 24, fat::dos_date(now));
            if (auto r = put(v + root, buffer); !r) {
                return r;
            }
        }
        if (g.type == FatType::Fat32) {
            fat::write_fsinfo(g.cluster_count - 1, 3, buffer);
            if (auto r = put(v + g.fsinfo_sector, buffer); !r) {
                return r;
            }
            if (auto r = put(v + g.backup_boot_sector + 1, buffer); !r) {
                return r;
            }
        }
        fat::write_boot_sector(*plan, *label, volume_id, buffer);
        if (g.type == FatType::Fat32) {
            if (auto r = put(v + g.backup_boot_sector, buffer); !r) {
                return r;
            }
        }
        if (auto r = put(v, buffer); !r) {
            return r;
        }
        if (plan->partition_type != 0) {
            fat::write_mbr(*plan, buffer);
            if (auto r = put(0, buffer); !r) {
                return r;
            }
        }
        if constexpr (requires { device_.flush(); }) {
            if (const auto st = device_.flush(); st != storage::SdStatus::Ok) {
                return fail(device_error(st));
            }
        }
        return {};
    }

    [[nodiscard]] FatType type() const noexcept { return g_.type; }
    [[nodiscard]] std::uint32_t cluster_bytes() const noexcept { return g_.cluster_bytes(); }
    /// The volume's first sector on the device (0, or where its partition starts).
    [[nodiscard]] std::uint32_t volume_start() const noexcept { return volume_start_; }

    Result<SpaceInfo> space() noexcept {
        if (!mounted_) {
            return fail(Error::NotMounted);
        }
        if (free_ == unknown) {
            std::uint32_t free = 0;
            for (std::uint32_t c = 2; c <= g_.max_cluster(); ++c) {
                auto v = fat_get(c);
                if (!v) {
                    return fail(v.error());
                }
                free += *v == 0 ? 1 : 0;
            }
            free_ = free;
        }
        return SpaceInfo{.capacity = static_cast<std::uint64_t>(g_.cluster_count) * g_.cluster_bytes(),
                         .free = static_cast<std::uint64_t>(free_) * g_.cluster_bytes()};
    }

    // ---- files and directories -----------------------------------------------------------------

    Result<File> open(const Path& path, OpenMode mode) noexcept {
        if (!mounted_) {
            return fail(Error::NotMounted);
        }
        const bool writing = has(mode, OpenMode::write);
        if ((!writing && !has(mode, OpenMode::read)) ||
            (!writing && (has(mode, OpenMode::create) || has(mode, OpenMode::truncate) || has(mode, OpenMode::append)))) {
            return fail(Error::InvalidArgument);
        }
        if (path.is_root()) {
            return fail(Error::IsADirectory);
        }
        auto slot = std::ranges::find_if(files_, [](const OpenFile& f) { return !f.used; });
        if (slot == files_.end()) {
            return fail(Error::TooManyOpen);
        }
        auto loc = locate(path);
        if (!loc) {
            return fail(loc.error());
        }
        OpenFile f;
        f.mode = mode;
        if (!loc->found) {
            if (!has(mode, OpenMode::create)) {
                return fail(Error::NotFound);
            }
            auto created = create_entry(loc->parent, path.filename(), fat::attr::archive, 0, 0);
            if (!created) {
                return fail(created.error());
            }
            f.entry = created->pos;
        } else {
            const Found& e = *loc->found;
            if (e.entry.directory) {
                return fail(Error::IsADirectory);
            }
            if (has(mode, OpenMode::create) && has(mode, OpenMode::exclusive)) {
                return fail(Error::Exists);
            }
            if (writing && e.entry.read_only) {
                return fail(Error::ReadOnly);
            }
            for (const auto& other : files_) {
                if (other.used && other.entry == e.sfn_pos && (writing || has(other.mode, OpenMode::write))) {
                    return fail(Error::Busy);
                }
            }
            f.entry = e.sfn_pos;
            f.first = first_cluster(e.sfn);
            f.size = e.entry.size;
            if ((f.first != 0 && (f.first < 2 || f.first > g_.max_cluster())) || (f.first == 0 && f.size != 0)) {
                return fail(Error::Corrupt);
            }
            if (has(mode, OpenMode::truncate) && (f.size != 0 || f.first != 0)) {
                if (f.first != 0) {
                    if (auto r = free_chain(f.first); !r) {
                        return fail(r.error());
                    }
                }
                f.first = 0;
                f.size = 0;
                f.dirty = true;
            }
        }
        f.position = has(mode, OpenMode::append) ? f.size : 0;
        f.used = true;
        *slot = f;
        return File{this, static_cast<std::uint8_t>(slot - files_.begin()), generation_};
    }

    Result<Directory> open_directory(const Path& path) noexcept {
        if (!mounted_) {
            return fail(Error::NotMounted);
        }
        auto dir = directory_of(path);
        if (!dir) {
            return fail(dir.error());
        }
        return Directory{this, *dir, generation_};
    }

    Result<> create_directory(const Path& path) noexcept {
        if (!mounted_) {
            return fail(Error::NotMounted);
        }
        if (path.is_root()) {
            return fail(Error::Exists);
        }
        auto loc = locate(path);
        if (!loc) {
            return fail(loc.error());
        }
        if (loc->found) {
            return fail(Error::Exists);
        }
        auto c = allocate(0);
        if (!c) {
            return fail(c.error());
        }
        if (auto r = zero_cluster(*c); !r) {
            return r;
        }
        auto p = modify(cluster_lba(*c));
        if (!p) {
            return fail(p.error());
        }
        const DateTime now = TimeSource::now();
        const std::uint32_t parent = loc->parent == root_dir() ? 0 : loc->parent;
        write_short_entry(std::span(*p, fat::entry_bytes), dot_name(1), fat::attr::directory, 0, *c, 0, now);
        write_short_entry(std::span(*p + fat::entry_bytes, fat::entry_bytes), dot_name(2), fat::attr::directory, 0, parent, 0,
                          now);
        if (auto e = create_entry(loc->parent, path.filename(), fat::attr::directory, *c, 0); !e) {
            (void)free_chain(*c);
            return fail(e.error());
        }
        return {};
    }

    /// A file, or an empty directory.
    Result<> remove(const Path& path) noexcept {
        if (!mounted_) {
            return fail(Error::NotMounted);
        }
        if (path.is_root()) {
            return fail(Error::InvalidArgument);
        }
        auto loc = locate(path);
        if (!loc) {
            return fail(loc.error());
        }
        if (!loc->found) {
            return fail(Error::NotFound);
        }
        const Found& e = *loc->found;
        const std::uint32_t cluster = first_cluster(e.sfn);
        if (e.entry.directory) {
            auto dir = directory_cluster(e);
            if (!dir) {
                return fail(dir.error());
            }
            DirCursor c{*dir};
            for (;;) {
                auto n = next_entry(c);
                if (!n) {
                    return fail(n.error());
                }
                if (!*n) {
                    break;
                }
                if (!is_dot((*n)->sfn)) {
                    return fail(Error::NotEmpty);
                }
            }
        } else if (is_open(e.sfn_pos)) {
            return fail(Error::Busy);
        }
        if (auto r = delete_entries(loc->parent, e.first_index, e.sfn_index); !r) {
            return r;
        }
        if (cluster != 0) {
            return free_chain(cluster);
        }
        return {};
    }

    /// Moves or renames a file or directory; replaces an existing file (not a directory) at `to`.
    Result<> rename(const Path& from, const Path& to) noexcept {
        if (!mounted_) {
            return fail(Error::NotMounted);
        }
        if (from.is_root() || to.is_root()) {
            return fail(Error::InvalidArgument);
        }
        auto src_loc = locate(from);
        if (!src_loc) {
            return fail(src_loc.error());
        }
        if (!src_loc->found) {
            return fail(Error::NotFound);
        }
        const Found src = *src_loc->found;
        if (!src.entry.directory && is_open(src.sfn_pos)) {
            return fail(Error::Busy);
        }
        auto dst_loc = locate(to);
        if (!dst_loc) {
            return fail(dst_loc.error());
        }
        const std::uint32_t src_cluster = first_cluster(src.sfn);
        if (src.entry.directory) {
            // not into itself or below it: walk up from the target's directory
            std::uint32_t d = dst_loc->parent;
            for (int depth = 0; d != root_dir(); ++depth) {
                if (d == src_cluster || depth > 4096) {
                    return fail(Error::InvalidArgument);
                }
                DirCursor c{d};
                auto dotdot = raw_at(c, 1);
                if (!dotdot) {
                    return fail(dotdot.error());
                }
                if (!*dotdot) {
                    return fail(Error::Corrupt);
                }
                const std::uint32_t up = first_cluster((*dotdot)->second);
                d = up == 0 ? root_dir() : up;
                if (d != root_dir() && (d < 2 || d > g_.max_cluster())) {
                    return fail(Error::Corrupt);
                }
            }
        }
        const bool same = dst_loc->found && dst_loc->parent == src_loc->parent && dst_loc->found->sfn_pos == src.sfn_pos;
        std::uint32_t replaced = 0;
        if (dst_loc->found && !same) {
            const Found& dst = *dst_loc->found;
            if (dst.entry.directory || src.entry.directory) {
                return fail(Error::Exists);
            }
            if (is_open(dst.sfn_pos)) {
                return fail(Error::Busy);
            }
            replaced = first_cluster(dst.sfn);
            if (auto r = delete_entries(dst_loc->parent, dst.first_index, dst.sfn_index); !r) {
                return r;
            }
        }
        const std::uint8_t attributes = fat::u8(src.sfn, 11);
        auto created = create_entry(dst_loc->parent, to.filename(), attributes, src_cluster, src.entry.size);
        if (!created) {
            return fail(created.error());
        }
        // keep the time stamps
        auto p = modify(created->pos.lba);
        if (!p) {
            return fail(p.error());
        }
        std::copy_n(src.sfn.begin() + 13, 7, *p + created->pos.offset + 13);
        std::copy_n(src.sfn.begin() + 22, 4, *p + created->pos.offset + 22);
        if (auto r = delete_entries(src_loc->parent, src.first_index, src.sfn_index); !r) {
            return r;
        }
        if (src.entry.directory && dst_loc->parent != src_loc->parent) {
            DirCursor c{src_cluster};
            auto pos = position(c, 1);
            if (!pos) {
                return fail(pos.error());
            }
            if (!*pos) {
                return fail(Error::Corrupt);
            }
            auto q = modify((*pos)->lba);
            if (!q) {
                return fail(q.error());
            }
            const std::uint32_t parent = dst_loc->parent == root_dir() ? 0 : dst_loc->parent;
            set_cluster(std::span(*q + (*pos)->offset, fat::entry_bytes), parent);
        }
        if (replaced != 0) {
            return free_chain(replaced);
        }
        return {};
    }

    Result<Entry> status(const Path& path) noexcept {
        if (!mounted_) {
            return fail(Error::NotMounted);
        }
        if (path.is_root()) {
            Entry e;
            e.directory = true;
            return e;
        }
        auto loc = locate(path);
        if (!loc) {
            return fail(loc.error());
        }
        if (!loc->found) {
            return fail(Error::NotFound);
        }
        return loc->found->entry;
    }

private:
    // ---- device and cache -----------------------------------------------------------------------

    struct CacheSlot {
        std::uint32_t lba = 0;
        std::uint32_t stamp = 0;
        bool valid = false;
        bool dirty = false;
    };
    enum class Fill : std::uint8_t { read, zero };

    [[nodiscard]] static constexpr bool reachable(const void* p, std::size_t bytes) noexcept {
        if constexpr (requires { Device::dma_reachable(p, bytes); }) {
            return Device::dma_reachable(p, bytes);
        } else {
            return true;
        }
    }
    [[nodiscard]] static bool direct_ok(const void* p, std::size_t bytes) noexcept {
        return reinterpret_cast<std::uintptr_t>(p) % 4 == 0 && reachable(p, bytes);
    }
    [[nodiscard]] static constexpr Error device_error(storage::SdStatus s) noexcept {
        return s == storage::SdStatus::NoCard ? Error::NoMedia : Error::Io;
    }

    void drop_cache() noexcept {
        for (auto& s : slots_) {
            s = CacheSlot{};
        }
    }

    /// The cached copy of absolute sector `lba`.
    Result<std::byte*> cached(std::uint32_t lba, Fill fill) noexcept {
        std::size_t victim = 0;
        for (std::size_t i = 0; i < slots_.size(); ++i) {
            if (slots_[i].valid && slots_[i].lba == lba) {
                slots_[i].stamp = ++clock_;
                if (fill == Fill::zero) {
                    std::ranges::fill(buffers_[i], std::byte{0});
                }
                return buffers_[i].data();
            }
            if (!slots_[i].valid || (slots_[victim].valid && slots_[i].stamp < slots_[victim].stamp)) {
                victim = i;
            }
        }
        CacheSlot& s = slots_[victim];
        if (s.valid && s.dirty) {
            if (auto r = write_back(victim); !r) {
                return fail(r.error());
            }
        }
        s.valid = false;
        if (fill == Fill::read) {
            if (const auto st = device_.read(lba, buffers_[victim]); st != storage::SdStatus::Ok) {
                return fail(device_error(st));
            }
        } else {
            std::ranges::fill(buffers_[victim], std::byte{0});
        }
        s = CacheSlot{.lba = lba, .stamp = ++clock_, .valid = true, .dirty = false};
        return buffers_[victim].data();
    }
    Result<std::byte*> load(std::uint32_t lba) noexcept { return cached(lba, Fill::read); }
    Result<std::byte*> modify(std::uint32_t lba) noexcept {
        auto p = cached(lba, Fill::read);
        if (p) {
            mark_dirty(lba);
        }
        return p;
    }
    /// A sector whose old content does not matter: zeroed, not read.
    Result<std::byte*> fresh(std::uint32_t lba) noexcept {
        auto p = cached(lba, Fill::zero);
        if (p) {
            mark_dirty(lba);
        }
        return p;
    }
    void mark_dirty(std::uint32_t lba) noexcept {
        for (auto& s : slots_) {
            if (s.valid && s.lba == lba) {
                s.dirty = true;
            }
        }
    }

    /// A dirty sector to the device; a sector of the first FAT to every copy.
    Result<> write_back(std::size_t i) noexcept {
        CacheSlot& s = slots_[i];
        const std::uint32_t fat_first = volume_start_ + g_.fat_start();
        const std::uint32_t copies = s.lba >= fat_first && s.lba < fat_first + g_.fat_sectors ? g_.fat_count : 1;
        for (std::uint32_t k = 0; k < copies; ++k) {
            if (const auto st = device_.write(s.lba + k * g_.fat_sectors, buffers_[i]); st != storage::SdStatus::Ok) {
                return fail(device_error(st));
            }
        }
        s.dirty = false;
        return {};
    }
    Result<> flush_cache() noexcept {
        for (std::size_t i = 0; i < slots_.size(); ++i) {
            if (slots_[i].valid && slots_[i].dirty) {
                if (auto r = write_back(i); !r) {
                    return r;
                }
            }
        }
        return {};
    }
    /// Sectors straight into the caller's buffer (cached dirty copies written first).
    Result<> read_direct(std::uint32_t lba, std::uint32_t count, std::byte* to) noexcept {
        for (std::size_t i = 0; i < slots_.size(); ++i) {
            if (slots_[i].valid && slots_[i].dirty && slots_[i].lba >= lba && slots_[i].lba < lba + count) {
                if (auto r = write_back(i); !r) {
                    return r;
                }
            }
        }
        if (const auto st = device_.read(lba, std::span(to, std::size_t{count} * sector)); st != storage::SdStatus::Ok) {
            return fail(device_error(st));
        }
        return {};
    }
    /// Sectors straight from the caller's buffer (cached copies dropped).
    Result<> write_direct(std::uint32_t lba, std::uint32_t count, const std::byte* from) noexcept {
        for (auto& s : slots_) {
            if (s.valid && s.lba >= lba && s.lba < lba + count) {
                s = CacheSlot{};
            }
        }
        if (const auto st = device_.write(lba, std::span(from, std::size_t{count} * sector)); st != storage::SdStatus::Ok) {
            return fail(device_error(st));
        }
        return {};
    }
    /// One sector from a buffer (format).
    Result<> put(std::uint32_t lba, std::span<const std::byte> s) noexcept {
        if (const auto st = device_.write(lba, s.first(sector)); st != storage::SdStatus::Ok) {
            return fail(device_error(st));
        }
        return {};
    }
    /// `count` zero sectors from `lba`, as many per command as the cache buffers hold (format).
    Result<> zero(std::uint32_t lba, std::uint32_t count) noexcept {
        const std::span<std::byte> all(buffers_[0].data(), sizeof buffers_);
        std::ranges::fill(all, std::byte{0});
        while (count > 0) {
            const std::uint32_t n = std::min<std::uint32_t>(count, static_cast<std::uint32_t>(buffers_.size()));
            if (const auto st = device_.write(lba, all.first(std::size_t{n} * sector)); st != storage::SdStatus::Ok) {
                return fail(device_error(st));
            }
            lba += n;
            count -= n;
        }
        return {};
    }

    // ---- the FAT ------------------------------------------------------------------------------

    [[nodiscard]] std::uint32_t cluster_lba(std::uint32_t c) const noexcept { return volume_start_ + g_.cluster_sector(c); }

    Result<std::uint32_t> fat_get(std::uint32_t c) noexcept {
        if (c < 2 || c > g_.max_cluster()) {
            return fail(Error::Corrupt);
        }
        const std::uint32_t base = volume_start_ + g_.fat_start();
        switch (g_.type) {
            case FatType::Fat12: {
                const std::uint32_t at = c + c / 2;
                auto p = load(base + at / sector);
                if (!p) {
                    return fail(p.error());
                }
                const std::uint32_t lo = std::to_integer<std::uint32_t>((*p)[at % sector]);
                std::uint32_t hi = 0;
                if (at % sector == sector - 1) {
                    auto q = load(base + at / sector + 1);
                    if (!q) {
                        return fail(q.error());
                    }
                    hi = std::to_integer<std::uint32_t>((*q)[0]);
                } else {
                    hi = std::to_integer<std::uint32_t>((*p)[at % sector + 1]);
                }
                const std::uint32_t v = lo | hi << 8;
                return (c & 1) != 0 ? v >> 4 : v & 0xFFF;
            }
            case FatType::Fat16: {
                auto p = load(base + c * 2 / sector);
                if (!p) {
                    return fail(p.error());
                }
                return fat::le16(std::span(*p, sector), c * 2 % sector);
            }
            case FatType::Fat32: {
                auto p = load(base + c * 4 / sector);
                if (!p) {
                    return fail(p.error());
                }
                return fat::le32(std::span(*p, sector), c * 4 % sector) & 0x0FFF'FFFF;
            }
        }
        return fail(Error::Corrupt);
    }

    Result<> fat_set(std::uint32_t c, std::uint32_t value) noexcept {
        if (c < 2 || c > g_.max_cluster()) {
            return fail(Error::Corrupt);
        }
        const std::uint32_t base = volume_start_ + g_.fat_start();
        switch (g_.type) {
            case FatType::Fat12: {
                const std::uint32_t at = c + c / 2;
                const bool odd = (c & 1) != 0;
                auto p = modify(base + at / sector);
                if (!p) {
                    return fail(p.error());
                }
                std::byte& lo = (*p)[at % sector];
                lo = odd ? (lo & std::byte{0x0F}) | static_cast<std::byte>((value << 4) & 0xF0) : static_cast<std::byte>(value & 0xFF);
                std::byte* hi_sector = *p;
                std::size_t hi_at = at % sector + 1;
                if (at % sector == sector - 1) {
                    auto q = modify(base + at / sector + 1);
                    if (!q) {
                        return fail(q.error());
                    }
                    hi_sector = *q;
                    hi_at = 0;
                }
                std::byte& hi = hi_sector[hi_at];
                hi = odd ? static_cast<std::byte>((value >> 4) & 0xFF) : (hi & std::byte{0xF0}) | static_cast<std::byte>((value >> 8) & 0x0F);
                return {};
            }
            case FatType::Fat16: {
                auto p = modify(base + c * 2 / sector);
                if (!p) {
                    return fail(p.error());
                }
                fat::put16(std::span(*p, sector), c * 2 % sector, static_cast<std::uint16_t>(value));
                return {};
            }
            case FatType::Fat32: {
                auto p = modify(base + c * 4 / sector);
                if (!p) {
                    return fail(p.error());
                }
                const std::span s(*p, sector);
                const std::uint32_t at = c * 4 % sector;
                fat::put32(s, at, (fat::le32(s, at) & 0xF000'0000) | (value & 0x0FFF'FFFF));
                return {};
            }
        }
        return fail(Error::Corrupt);
    }

    /// The cluster after `c`; std::nullopt at the end of the chain, Corrupt for a free, bad or
    /// out-of-range link.
    Result<std::optional<std::uint32_t>> next_cluster(std::uint32_t c) noexcept {
        auto v = fat_get(c);
        if (!v) {
            return fail(v.error());
        }
        if (*v >= g_.eoc_min()) {
            return std::optional<std::uint32_t>{};
        }
        if (*v < 2 || *v > g_.max_cluster()) {
            return fail(Error::Corrupt);
        }
        return std::optional<std::uint32_t>{*v};
    }

    /// A free cluster as a chain's end, linked after `previous` (0: a new chain); near it if possible.
    Result<std::uint32_t> allocate(std::uint32_t previous) noexcept {
        std::uint32_t start = previous != 0 ? previous + 1 : next_free_;
        if (start < 2 || start > g_.max_cluster()) {
            start = 2;
        }
        std::uint32_t found = 0;
        for (std::uint32_t i = 0; i < g_.cluster_count; ++i) {
            std::uint32_t c = start + i;
            if (c > g_.max_cluster()) {
                c -= g_.cluster_count;
            }
            auto v = fat_get(c);
            if (!v) {
                return fail(v.error());
            }
            if (*v == 0) {
                found = c;
                break;
            }
        }
        if (found == 0) {
            if (free_ != 0) {
                free_ = 0;
                fsinfo_dirty_ = true;
            }
            return fail(Error::NoSpace);
        }
        if (auto r = fat_set(found, g_.eoc()); !r) {
            return fail(r.error());
        }
        if (previous != 0) {
            if (auto r = fat_set(previous, found); !r) {
                return fail(r.error());
            }
        }
        if (free_ != unknown && free_ > 0) {
            --free_;
        }
        next_free_ = found + 1 > g_.max_cluster() ? 2 : found + 1;
        fsinfo_dirty_ = true;
        return found;
    }

    Result<> free_chain(std::uint32_t c) noexcept {
        for (std::uint32_t guard = 0;; ++guard) {
            if (guard > g_.cluster_count) {
                return fail(Error::Corrupt);  // a loop in the chain
            }
            auto next = next_cluster(c);
            if (!next) {
                return fail(next.error());
            }
            if (auto r = fat_set(c, 0); !r) {
                return r;
            }
            if (free_ != unknown) {
                ++free_;
            }
            fsinfo_dirty_ = true;
            if (!*next) {
                return {};
            }
            c = **next;
        }
    }

    Result<> zero_cluster(std::uint32_t c) noexcept {
        for (std::uint32_t s = 0; s < g_.sectors_per_cluster; ++s) {
            if (auto p = fresh(cluster_lba(c) + s); !p) {
                return fail(p.error());
            }
        }
        return {};
    }

    // ---- directories ----------------------------------------------------------------------------

    [[nodiscard]] std::uint32_t root_dir() const noexcept { return g_.type == FatType::Fat32 ? g_.root_cluster : 0; }

    [[nodiscard]] std::uint32_t first_cluster(std::span<const std::byte> e) const noexcept {
        const std::uint32_t hi = g_.type == FatType::Fat32 ? fat::le16(e, 20) : 0;
        return hi << 16 | fat::le16(e, 26);
    }
    void set_cluster(std::span<std::byte> e, std::uint32_t c) const noexcept {
        fat::put16(e, 20, g_.type == FatType::Fat32 ? static_cast<std::uint16_t>(c >> 16) : 0);
        fat::put16(e, 26, static_cast<std::uint16_t>(c & 0xFFFF));
    }
    [[nodiscard]] static bool is_dot(const RawEntry& e) noexcept { return e[0] == std::byte{'.'}; }
    [[nodiscard]] static constexpr fat::RawName dot_name(int dots) noexcept {
        fat::RawName n{};
        n.fill(' ');
        for (int i = 0; i < dots; ++i) {
            n[static_cast<std::size_t>(i)] = '.';
        }
        return n;
    }

    /// Where entry `index` of the cursor's directory is; std::nullopt past its end.
    Result<std::optional<EntryPos>> position(DirCursor& c, std::uint32_t index) noexcept {
        if (index >= fat::max_directory_entries) {
            return std::optional<EntryPos>{};
        }
        if (c.dir == 0) {
            if (index >= g_.root_entries) {
                return std::optional<EntryPos>{};
            }
            return std::optional<EntryPos>{EntryPos{volume_start_ + g_.root_start() + index / fat::entries_per_sector,
                                                     static_cast<std::uint16_t>(index % fat::entries_per_sector * fat::entry_bytes)}};
        }
        const std::uint32_t per_cluster = g_.sectors_per_cluster * fat::entries_per_sector;
        const std::uint32_t ordinal = index / per_cluster;
        if (c.cluster == 0 || c.ordinal > ordinal) {
            c.cluster = c.dir;
            c.ordinal = 0;
        }
        while (c.ordinal < ordinal) {
            auto n = next_cluster(c.cluster);
            if (!n) {
                return fail(n.error());
            }
            if (!*n) {
                return std::optional<EntryPos>{};
            }
            c.cluster = **n;
            ++c.ordinal;
        }
        const std::uint32_t in_cluster = index % per_cluster;
        return std::optional<EntryPos>{EntryPos{cluster_lba(c.cluster) + in_cluster / fat::entries_per_sector,
                                                 static_cast<std::uint16_t>(in_cluster % fat::entries_per_sector * fat::entry_bytes)}};
    }

    /// Entry `index`, copied out of the cache.
    Result<std::optional<std::pair<EntryPos, RawEntry>>> raw_at(DirCursor& c, std::uint32_t index) noexcept {
        auto pos = position(c, index);
        if (!pos) {
            return fail(pos.error());
        }
        if (!*pos) {
            return std::optional<std::pair<EntryPos, RawEntry>>{};
        }
        auto p = load((*pos)->lba);
        if (!p) {
            return fail(p.error());
        }
        RawEntry e{};
        std::copy_n(*p + (*pos)->offset, fat::entry_bytes, e.begin());
        return std::optional<std::pair<EntryPos, RawEntry>>{std::pair{**pos, e}};
    }

    /// The next file or directory (with its long name if it has a valid one) from the cursor;
    /// std::nullopt at the end. Volume labels and orphaned long-name entries are skipped.
    Result<std::optional<Found>> next_entry(DirCursor& c) noexcept {
        bool in_long = false;
        std::uint32_t want = 0, total = 0, start = 0;
        std::uint8_t checksum = 0;
        for (;;) {
            const std::uint32_t index = c.index;
            auto r = raw_at(c, index);
            if (!r) {
                return fail(r.error());
            }
            if (!*r) {
                return std::optional<Found>{};
            }
            const auto& [pos, e] = **r;
            const std::uint8_t first = fat::u8(e, 0);
            if (first == 0x00) {
                return std::optional<Found>{};  // the end mark; c.index stays on it
            }
            c.index = index + 1;
            if (first == fat::deleted) {
                in_long = false;
                continue;
            }
            const std::uint8_t a = fat::u8(e, 11);
            if ((a & 0x3F) == fat::attr::long_name) {
                const std::uint32_t seq = first & 0x1F;
                if ((first & 0x40) != 0) {
                    if (seq == 0 || seq > fat::max_lfn_entries) {
                        in_long = false;
                        continue;
                    }
                    in_long = true;
                    want = total = seq;
                    start = index;
                    checksum = fat::u8(e, 13);
                }
                if (!in_long || seq != want || fat::u8(e, 13) != checksum) {
                    in_long = false;
                    continue;
                }
                for (std::size_t u = 0; u < fat::lfn_units_per_entry; ++u) {
                    lfn_[(seq - 1) * fat::lfn_units_per_entry + u] = static_cast<char16_t>(fat::le16(e, fat::lfn_unit_offsets[u]));
                }
                --want;
                continue;
            }
            if ((a & fat::attr::volume_id) != 0) {
                in_long = false;
                continue;
            }
            Found f;
            f.sfn = e;
            f.sfn_index = index;
            f.sfn_pos = pos;
            fat::RawName raw{};
            for (std::size_t i = 0; i < raw.size(); ++i) {
                raw[i] = static_cast<char>(e[i]);
            }
            bool long_ok = in_long && want == 0 && fat::name_checksum(raw) == checksum;
            if (long_ok) {
                std::size_t units = total * fat::lfn_units_per_entry;
                for (std::size_t u = 0; u < units; ++u) {
                    if (lfn_[u] == 0) {
                        units = u;
                        break;
                    }
                }
                std::array<char, max_entry_name> text{};
                const auto n = units == 0 ? std::nullopt : fat::to_utf8(std::span(lfn_.data(), units), text);
                if (n) {
                    f.entry.set_name({text.data(), *n});
                }
                long_ok = n.has_value();
            }
            f.first_index = long_ok ? start : index;
            if (!long_ok) {
                std::array<char, 24> text{};
                f.entry.set_name({text.data(), fat::short_name_text(raw, fat::u8(e, 12), text)});
            }
            f.entry.size = fat::le32(e, 28);
            f.entry.directory = (a & fat::attr::directory) != 0;
            f.entry.read_only = (a & fat::attr::read_only) != 0;
            f.entry.hidden = (a & fat::attr::hidden) != 0;
            f.entry.system = (a & fat::attr::system) != 0;
            f.entry.modified = fat::from_dos(fat::le16(e, 24), fat::le16(e, 22));
            if (f.entry.directory) {
                f.entry.size = 0;
            }
            return std::optional<Found>{f};
        }
    }

    /// `name` in directory `dir`, by its long or its short name.
    Result<std::optional<Found>> find(std::uint32_t dir, std::string_view name) noexcept {
        DirCursor c{dir};
        for (;;) {
            auto n = next_entry(c);
            if (!n || !*n) {
                return n;
            }
            const Found& f = **n;
            if (is_dot(f.sfn)) {
                continue;
            }
            if (fat::same_name(f.entry.name(), name)) {
                return n;
            }
            fat::RawName raw{};
            for (std::size_t i = 0; i < raw.size(); ++i) {
                raw[i] = static_cast<char>(f.sfn[i]);
            }
            std::array<char, 24> text{};
            if (fat::same_name({text.data(), fat::short_name_text(raw, 0, text)}, name)) {
                return n;
            }
        }
    }

    /// The first cluster of a directory entry, checked.
    Result<std::uint32_t> directory_cluster(const Found& f) const noexcept {
        const std::uint32_t c = first_cluster(f.sfn);
        if (c == 0) {
            return root_dir();  // ".." of a first-level directory; nothing else points to 0
        }
        if (c < 2 || c > g_.max_cluster()) {
            return fail(Error::Corrupt);
        }
        return c;
    }

    struct Located {
        std::uint32_t parent = 0;
        std::optional<Found> found;
    };

    /// The directory that holds `path`'s last name, and that entry if it exists.
    Result<Located> locate(const Path& path) noexcept {
        auto parent = directory_of(path.parent());
        if (!parent) {
            return fail(parent.error());
        }
        auto f = find(*parent, path.filename());
        if (!f) {
            return fail(f.error());
        }
        return Located{*parent, *f};
    }

    /// The first cluster of the directory `path`.
    Result<std::uint32_t> directory_of(const Path& path) noexcept {
        std::uint32_t dir = root_dir();
        for (const std::string_view name : path.components()) {
            auto f = find(dir, name);
            if (!f) {
                return fail(f.error());
            }
            if (!*f) {
                return fail(Error::NotFound);
            }
            if (!(*f)->entry.directory) {
                return fail(Error::NotADirectory);
            }
            auto c = directory_cluster(**f);
            if (!c) {
                return fail(c.error());
            }
            dir = *c;
        }
        return dir;
    }

    /// A short entry `raw` exists in `dir`.
    Result<bool> short_exists(std::uint32_t dir, const fat::RawName& raw) noexcept {
        DirCursor c{dir};
        for (std::uint32_t index = 0;; ++index) {
            auto r = raw_at(c, index);
            if (!r) {
                return fail(r.error());
            }
            if (!*r) {
                return false;
            }
            const RawEntry& e = (*r)->second;
            const std::uint8_t first = fat::u8(e, 0);
            if (first == 0x00) {
                return false;
            }
            if (first == fat::deleted || (fat::u8(e, 11) & 0x3F) == fat::attr::long_name) {
                continue;
            }
            if (std::equal(raw.begin(), raw.end(), e.begin(), [](char a, std::byte b) { return static_cast<std::byte>(a) == b; })) {
                return true;
            }
        }
    }

    void write_short_entry(std::span<std::byte> p, const fat::RawName& raw, std::uint8_t attributes, std::uint8_t case_flags,
                           std::uint32_t cluster, std::uint32_t size, const DateTime& now) const noexcept {
        std::ranges::fill(p, std::byte{0});
        for (std::size_t i = 0; i < raw.size(); ++i) {
            p[i] = static_cast<std::byte>(raw[i]);
        }
        p[11] = static_cast<std::byte>(attributes);
        p[12] = static_cast<std::byte>(case_flags);
        fat::put16(p, 14, fat::dos_time(now));
        fat::put16(p, 16, fat::dos_date(now));
        fat::put16(p, 18, fat::dos_date(now));
        set_cluster(p, cluster);
        fat::put16(p, 22, fat::dos_time(now));
        fat::put16(p, 24, fat::dos_date(now));
        fat::put32(p, 28, size);
    }

    struct Created {
        EntryPos pos;
        std::uint32_t index = 0;
    };

    /// New entries for `name` in `dir` (which does not hold it yet): long-name entries if the name
    /// is no plain 8.3 name, then the short entry. Extends the directory by a cluster if needed.
    Result<Created> create_entry(std::uint32_t dir, std::string_view name, std::uint8_t attributes, std::uint32_t cluster,
                                 std::uint32_t size) noexcept {
        fat::ShortName sn;
        std::size_t units = 0;
        const auto exact = fat::exact_short_name(name);
        if (exact) {
            sn = *exact;
        } else {
            units = fat::to_utf16(name, lfn_);
            const fat::ShortName basis = fat::basis_name(name);
            bool chosen = false;
            for (std::uint32_t n = 1; n < 100'000 && !chosen; ++n) {
                const fat::RawName candidate = fat::with_tail(basis.raw, n);
                auto taken = short_exists(dir, candidate);
                if (!taken) {
                    return fail(taken.error());
                }
                if (!*taken) {
                    sn.raw = candidate;
                    chosen = true;
                }
            }
            if (!chosen) {
                return fail(Error::NoSpace);
            }
        }
        const std::uint32_t long_entries = static_cast<std::uint32_t>((units + fat::lfn_units_per_entry - 1) / fat::lfn_units_per_entry);
        const std::uint32_t needed = long_entries + 1;
        // a run of `needed` free entries
        DirCursor c{dir};
        std::uint32_t run_start = 0, run = 0;
        for (std::uint32_t index = 0; run < needed;) {
            auto pos = position(c, index);
            if (!pos) {
                return fail(pos.error());
            }
            if (!*pos) {
                if (dir == 0 || index >= fat::max_directory_entries) {
                    return fail(Error::NoSpace);
                }
                auto more = allocate(c.cluster);  // position() left c.cluster on the last cluster
                if (!more) {
                    return fail(more.error());
                }
                if (auto z = zero_cluster(*more); !z) {
                    return fail(z.error());
                }
                continue;
            }
            auto p = load((*pos)->lba);
            if (!p) {
                return fail(p.error());
            }
            const std::uint8_t first = std::to_integer<std::uint8_t>((*p)[(*pos)->offset]);
            if (first == 0x00 || first == fat::deleted) {
                if (run == 0) {
                    run_start = index;
                }
                ++run;
            } else {
                run = 0;
            }
            ++index;
        }
        const std::uint8_t checksum = fat::name_checksum(sn.raw);
        for (std::uint32_t k = long_entries; k >= 1; --k) {
            auto pos = position(c, run_start + (long_entries - k));
            if (!pos || !*pos) {
                return fail(pos ? Error::Corrupt : pos.error());
            }
            auto p = modify((*pos)->lba);
            if (!p) {
                return fail(p.error());
            }
            const std::span e(*p + (*pos)->offset, fat::entry_bytes);
            std::ranges::fill(e, std::byte{0});
            e[0] = static_cast<std::byte>(k | (k == long_entries ? 0x40 : 0));
            e[11] = std::byte{fat::attr::long_name};
            e[13] = static_cast<std::byte>(checksum);
            for (std::size_t u = 0; u < fat::lfn_units_per_entry; ++u) {
                const std::size_t i = (k - 1) * fat::lfn_units_per_entry + u;
                const std::uint16_t v = i < units ? static_cast<std::uint16_t>(lfn_[i]) : i == units ? 0x0000 : 0xFFFF;
                fat::put16(e, fat::lfn_unit_offsets[u], v);
            }
        }
        const std::uint32_t index = run_start + long_entries;
        auto pos = position(c, index);
        if (!pos || !*pos) {
            return fail(pos ? Error::Corrupt : pos.error());
        }
        auto p = modify((*pos)->lba);
        if (!p) {
            return fail(p.error());
        }
        write_short_entry(std::span(*p + (*pos)->offset, fat::entry_bytes), sn.raw, attributes, exact ? sn.case_flags : 0, cluster,
                          size, TimeSource::now());
        return Created{**pos, index};
    }

    /// Marks entries first..last of `dir` deleted.
    Result<> delete_entries(std::uint32_t dir, std::uint32_t first, std::uint32_t last) noexcept {
        DirCursor c{dir};
        for (std::uint32_t index = first; index <= last; ++index) {
            auto pos = position(c, index);
            if (!pos) {
                return fail(pos.error());
            }
            if (!*pos) {
                return fail(Error::Corrupt);
            }
            auto p = modify((*pos)->lba);
            if (!p) {
                return fail(p.error());
            }
            (*p)[(*pos)->offset] = std::byte{fat::deleted};
        }
        return {};
    }

    // ---- open files -----------------------------------------------------------------------------

    [[nodiscard]] bool is_open(const EntryPos& e) const noexcept {
        return std::ranges::any_of(files_, [&](const OpenFile& f) { return f.used && f.entry == e; });
    }

    /// Cluster number `ordinal` of the file's chain; `grow`: allocate what is missing.
    Result<std::uint32_t> cluster_for(OpenFile& f, std::uint32_t ordinal, bool grow) noexcept {
        if (f.first == 0) {
            if (!grow) {
                return fail(Error::Corrupt);
            }
            auto c = allocate(0);
            if (!c) {
                return fail(c.error());
            }
            f.first = f.cluster = *c;
            f.ordinal = 0;
            f.dirty = true;
        }
        if (f.cluster == 0 || f.ordinal > ordinal) {
            f.cluster = f.first;
            f.ordinal = 0;
        }
        while (f.ordinal < ordinal) {
            auto n = next_cluster(f.cluster);
            if (!n) {
                return fail(n.error());
            }
            if (*n) {
                f.cluster = **n;
            } else {
                if (!grow) {
                    return fail(Error::Corrupt);  // the chain is shorter than the size
                }
                auto c = allocate(f.cluster);
                if (!c) {
                    return fail(c.error());
                }
                f.cluster = *c;
            }
            ++f.ordinal;
        }
        return f.cluster;
    }

    Result<std::size_t> file_read(OpenFile& f, std::span<std::byte> out) noexcept {
        if (!has(f.mode, OpenMode::read)) {
            return fail(Error::InvalidArgument);
        }
        const std::uint32_t cb = g_.cluster_bytes();
        const std::uint32_t spc = g_.sectors_per_cluster;
        const std::size_t want = std::min<std::size_t>(out.size(), f.size - std::min(f.position, f.size));
        std::size_t done = 0;
        while (done < want) {
            const std::uint32_t ordinal = f.position / cb;
            auto c = cluster_for(f, ordinal, false);
            if (!c) {
                return fail(c.error());
            }
            const std::uint32_t sec = f.position % cb / sector;
            const std::uint32_t off = f.position % sector;
            const std::uint32_t lba = cluster_lba(*c) + sec;
            const std::size_t rest = want - done;
            std::byte* to = out.data() + done;
            if (off == 0 && rest >= sector && direct_ok(to, rest)) {
                // whole sectors: the rest of this cluster and following contiguous clusters
                const auto wanted = static_cast<std::uint32_t>(std::min<std::size_t>(rest / sector, 0xFFFF'FFFF / sector));
                std::uint32_t sectors = std::min(wanted, spc - sec);
                std::uint32_t last = *c;
                std::uint32_t last_ordinal = ordinal;
                while (sectors < wanted) {
                    auto n = next_cluster(last);
                    if (!n) {
                        return fail(n.error());
                    }
                    if (!*n || **n != last + 1) {
                        break;
                    }
                    last = **n;
                    ++last_ordinal;
                    sectors += std::min(wanted - sectors, spc);
                }
                if (auto r = read_direct(lba, sectors, to); !r) {
                    return fail(r.error());
                }
                f.cluster = last;
                f.ordinal = last_ordinal;
                done += std::size_t{sectors} * sector;
                f.position += sectors * sector;
            } else {
                auto p = load(lba);
                if (!p) {
                    return fail(p.error());
                }
                const std::size_t k = std::min<std::size_t>(sector - off, rest);
                std::memcpy(to, *p + off, k);
                done += k;
                f.position += static_cast<std::uint32_t>(k);
            }
        }
        return done;
    }

    Result<std::size_t> file_write(OpenFile& f, std::span<const std::byte> in) noexcept {
        if (!has(f.mode, OpenMode::write)) {
            return fail(Error::InvalidArgument);
        }
        if (has(f.mode, OpenMode::append)) {
            f.position = f.size;
        }
        const std::uint32_t cb = g_.cluster_bytes();
        const std::uint32_t spc = g_.sectors_per_cluster;
        // FAT's limit: 4 GB - 1
        const std::size_t total = std::min<std::size_t>(in.size(), 0xFFFF'FFFFu - f.position);
        if (total == 0 && !in.empty()) {
            return fail(Error::NoSpace);
        }
        std::size_t done = 0;
        while (done < total) {
            const std::uint32_t ordinal = f.position / cb;
            auto c = cluster_for(f, ordinal, true);
            if (!c) {
                if (done > 0) {
                    break;
                }
                return fail(c.error());
            }
            const std::uint32_t sec = f.position % cb / sector;
            const std::uint32_t off = f.position % sector;
            const std::uint32_t lba = cluster_lba(*c) + sec;
            const std::size_t rest = total - done;
            const std::byte* from = in.data() + done;
            std::size_t n = 0;
            if (off == 0 && rest >= sector && direct_ok(from, rest)) {
                const std::uint32_t sectors = std::min(static_cast<std::uint32_t>(std::min<std::size_t>(rest / sector, spc)), spc - sec);
                if (auto r = write_direct(lba, sectors, from); !r) {
                    return fail(r.error());
                }
                n = std::size_t{sectors} * sector;
            } else {
                n = std::min<std::size_t>(sector - off, rest);
                // a sector that starts at or beyond the end holds nothing worth reading
                auto p = off == 0 && (n == sector || f.position >= f.size) ? fresh(lba) : modify(lba);
                if (!p) {
                    return fail(p.error());
                }
                std::memcpy(*p + off, from, n);
            }
            done += n;
            f.position += static_cast<std::uint32_t>(n);
            f.size = std::max(f.size, f.position);
            f.dirty = true;
        }
        return done;
    }

    Result<> file_truncate(OpenFile& f) noexcept {
        if (!has(f.mode, OpenMode::write)) {
            return fail(Error::InvalidArgument);
        }
        if (f.position >= f.size) {
            return {};
        }
        if (f.position == 0) {
            if (f.first != 0) {
                if (auto r = free_chain(f.first); !r) {
                    return r;
                }
            }
            f.first = f.cluster = f.ordinal = 0;
        } else {
            const std::uint32_t last = (f.position - 1) / g_.cluster_bytes();
            auto c = cluster_for(f, last, false);
            if (!c) {
                return fail(c.error());
            }
            auto next = next_cluster(*c);
            if (!next) {
                return fail(next.error());
            }
            if (*next) {
                if (auto r = fat_set(*c, g_.eoc()); !r) {
                    return r;
                }
                if (auto r = free_chain(**next); !r) {
                    return r;
                }
            }
        }
        f.size = f.position;
        f.dirty = true;
        return {};
    }

    /// Size, first cluster and modification time into the file's short entry.
    Result<> write_entry(OpenFile& f) noexcept {
        auto p = modify(f.entry.lba);
        if (!p) {
            return fail(p.error());
        }
        const std::span e(*p + f.entry.offset, fat::entry_bytes);
        const DateTime now = TimeSource::now();
        e[11] |= std::byte{fat::attr::archive};
        set_cluster(e, f.first);
        fat::put16(e, 18, fat::dos_date(now));
        fat::put16(e, 22, fat::dos_time(now));
        fat::put16(e, 24, fat::dos_date(now));
        fat::put32(e, 28, f.size);
        f.dirty = false;
        return {};
    }

    Device& device_;
    bool mounted_ = false;
    bool fsinfo_dirty_ = false;
    std::uint32_t generation_ = 1;
    std::uint32_t volume_start_ = 0;
    Geometry g_{};
    std::uint32_t free_ = unknown;
    std::uint32_t next_free_ = 2;
    std::uint32_t clock_ = 0;
    std::array<CacheSlot, Config.cache_sectors> slots_{};
    std::array<OpenFile, Config.max_open_files> files_{};
    fat::Utf16Name lfn_{};
    alignas(32) std::array<std::array<std::byte, fat::sector_bytes>, Config.cache_sectors> buffers_{};
};

}  // namespace rtos::fs
