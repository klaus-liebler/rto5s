// SPDX-License-Identifier: MIT
//
// A file system for raw NOR flash (any storage::FlashMemory: the MCU's own flash, an SPI NOR) that
// survives a power loss at any point. Ideas from littlefs (commit by CRC-checked records, no state
// that a torn write can leave half done, wear levelling), the shape of the rest of rtos::fs
// (Result<T>, Path, File/Directory handles, the FileSystem concept), no heap.
//
//   rtos::fs::FlashFs<DataFlash> fs{flash};             // the whole FlashMemory is the volume
//   if (!fs.mount()) { fs.format(); fs.mount(); }
//   if (auto f = fs.open("/missions/3.msn", rtos::fs::replace)) {
//       f->write(std::as_bytes(std::span(steps)));
//   }                                                    // closed: committed here, all or nothing
//
// Guarantees
//   * Every operation is atomic: after a power loss the volume is as before it or as after it.
//   * A file's changes become visible together at sync() or close() (the commit). Until then a
//     power loss keeps the file exactly as it was committed last - no torn file, no tmp + rename.
//   * rename() over an existing file replaces it atomically.
//   * Wear levelling by construction: the blocks are used as a ring, every block is erased once
//     per round, whatever the application rewrites.
//
// Layout: the volume is a log of records in a ring of erase blocks. A block starts with a header
// (magic, sequence number, oldest block still in use); records are appended behind it, each with
// its own CRC-32, padded to the program unit. A record is one of
//   Node    a file or directory: parent, name, size, time stamp - the newest one of an id counts;
//           "removed" deletes it; "commit" makes the file's staged data its content
//   Data    one chunk of a file (FlashFsConfig::chunk_bytes): staged until the next commit of its
//           file, or "settled" (already committed, moved by the cleaner)
//   Epoch   staged data before it can never be committed any more: written after a mount that
//           found an interrupted session (all files), or after a close() that could not commit (one)
//   Retire  the oldest block has been cleaned and is free
// Cleaning: before the head reaches the tail, the tail's live records (the newest node of each
// file, the current chunks) are copied to the head and the tail is retired. Copies are idempotent,
// so a power loss during cleaning only leaves duplicates; the older one loses.
//
// RAM: an index built by mount() (one scan of the volume): per id its newest node record, per chunk
// its committed and staged location (FlashFsConfig::max_entries, max_chunks), plus one chunk
// buffer per open file. Nothing is cached from the flash itself: reads go to the flash.
//
// Space: a little less than the volume: two blocks stay free for the cleaner, and each block keeps
// room for one largest record (space()). The cleaner copies live data, so a volume that is mostly
// full is cleaned often: keep it below about three quarters for little write amplification.
//
// Names are case-sensitive. Handles (File, Directory) refer to the FlashFs object, which must
// outlive them; after unmount() or a new mount() they fail with NotMounted. A file is open at most
// once for writing (Busy otherwise); an open file cannot be removed or renamed. One thread per
// volume (no locks). Writing may erase a block: on the STM32H5 8 KB take about 2 ms (the CPU
// stalls if it runs from the same bank).
#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <optional>
#include <span>
#include <string_view>
#include <utility>

#include "rtos/fs/error.hpp"
#include "rtos/fs/path.hpp"
#include "rtos/fs/types.hpp"
#include "rtos/storage/crc32.hpp"
#include "rtos/storage/flash_memory.hpp"

namespace rtos::fs {

struct FlashFsConfig {
    std::uint32_t chunk_bytes = 512;  ///< the unit a file is stored and rewritten in
    std::uint16_t max_entries = 64;   ///< files and directories
    std::uint32_t max_chunks = 1024;  ///< stored chunks of all files (12 bytes of RAM each)
    std::uint8_t max_open_files = 4;  ///< each holds one chunk buffer
};

/// The records on the flash (little-endian; the targets and the host tests are).
namespace flash_fs {

inline constexpr std::uint32_t magic = 0x3153'4652;  // "RFS1"
inline constexpr std::uint16_t no_id = 0xFFFF;

enum class Kind : std::uint8_t { Node = 1, Data = 2, Epoch = 3, Retire = 4 };

namespace flag {
inline constexpr std::uint8_t directory = 1;  ///< Node
inline constexpr std::uint8_t commit = 2;     ///< Node: the file's staged chunks become its content
inline constexpr std::uint8_t removed = 4;    ///< Node
inline constexpr std::uint8_t settled = 1;    ///< Data: committed already (a copy by the cleaner)
}  // namespace flag

struct BlockHeader {
    std::uint32_t magic;
    std::uint32_t sequence;  ///< counts up with every block started
    std::uint32_t tail;      ///< the sequence of the oldest block in use when this one started
    std::uint32_t crc;       ///< of the fields before
};

struct RecordHeader {
    std::uint32_t crc;   ///< of the rest of the header and the payload
    std::uint16_t size;  ///< payload bytes
    Kind kind;
    std::uint8_t flags;
    std::uint16_t id;     ///< Node, Data: the file or directory
    std::uint16_t aux;    ///< Node: the parent; Data: the chunk
    std::uint32_t value;  ///< Node: the committed size; Retire: the retired block's sequence
};

/// A Node record's payload, followed by the name.
struct NodeBody {
    std::uint32_t modified;  ///< DOS date and time (2 s)
    std::uint16_t replaced;  ///< rename(): the id this one replaced, no_id
    std::uint16_t reserved;
};

static_assert(sizeof(BlockHeader) == 16 && sizeof(RecordHeader) == 16 && sizeof(NodeBody) == 8);
static_assert(std::endian::native == std::endian::little);

[[nodiscard]] constexpr std::uint32_t pack(const DateTime& t) noexcept {
    const std::uint32_t year = t.year < 1980 ? 0u : std::min<std::uint32_t>(t.year - 1980u, 127u);
    return year << 25 | std::uint32_t{t.month} << 21 | std::uint32_t{t.day} << 16 | std::uint32_t{t.hour} << 11 |
           std::uint32_t{t.minute} << 5 | std::uint32_t{t.second} / 2u;
}
[[nodiscard]] constexpr DateTime unpack(std::uint32_t v) noexcept {
    return {.year = static_cast<std::uint16_t>(1980 + (v >> 25)),
            .month = static_cast<std::uint8_t>(v >> 21 & 15),
            .day = static_cast<std::uint8_t>(v >> 16 & 31),
            .hour = static_cast<std::uint8_t>(v >> 11 & 31),
            .minute = static_cast<std::uint8_t>(v >> 5 & 63),
            .second = static_cast<std::uint8_t>((v & 31) * 2)};
}

/// FNV-1a: names are compared on the flash only where the hashes match.
[[nodiscard]] constexpr std::uint32_t hash(std::string_view name) noexcept {
    std::uint32_t h = 2'166'136'261u;
    for (const char c : name) {
        h = (h ^ static_cast<std::uint8_t>(c)) * 16'777'619u;
    }
    return h;
}

}  // namespace flash_fs

template <storage::FlashMemory Flash, FlashFsConfig Config = FlashFsConfig{}, Clock TimeSource = NoClock>
class FlashFs {
    using BlockHeader = flash_fs::BlockHeader;
    using RecordHeader = flash_fs::RecordHeader;
    using NodeBody = flash_fs::NodeBody;
    using Kind = flash_fs::Kind;

    static constexpr std::uint32_t block_bytes = Flash::block_bytes;
    static constexpr std::uint32_t blocks = Flash::block_count;
    static constexpr std::uint32_t chunk = Config.chunk_bytes;

    [[nodiscard]] static constexpr std::uint32_t align(std::uint32_t n) noexcept {
        return (n + Flash::program_bytes - 1) / Flash::program_bytes * Flash::program_bytes;
    }

    static constexpr std::uint32_t header_bytes = align(sizeof(BlockHeader));
    static constexpr std::uint32_t max_name = max_path - 1;
    static constexpr std::uint32_t max_record =
        std::max(align(sizeof(RecordHeader) + chunk), align(sizeof(RecordHeader) + sizeof(NodeBody) + max_name));
    static constexpr std::uint32_t retire_bytes = align(sizeof(RecordHeader));
    /// Ordinary records end here; the rest of a block is for the Retire record of a cleaning.
    static constexpr std::uint32_t limit = block_bytes - retire_bytes;
    /// What a block holds for sure: a largest record may not fit at its end.
    static constexpr std::uint32_t block_capacity = limit - header_bytes - max_record;

    static_assert(block_bytes % Flash::program_bytes == 0);
    static_assert(blocks >= 5, "a ring of five blocks at least: head, tail, two free for the cleaner, one for data");
    static_assert(block_capacity >= max_record, "a block holds two largest records at least");
    static_assert(chunk >= 16 && chunk <= 0x8000);
    static_assert(Config.max_entries >= 1 && Config.max_entries < flash_fs::no_id);
    static_assert(Config.max_chunks >= 1 && Config.max_open_files >= 1);
    static_assert(std::uint64_t{blocks} * block_bytes <= 0xFFFF'FFFFu, "locations are 32 bits");

    /// A record's place: block * block_bytes + offset; 0 (inside the first block header) is none.
    using Location = std::uint32_t;
    static constexpr Location none = 0;

    struct Node {
        Location loc = none;  ///< the newest record; none: the id is free
        std::uint32_t size = 0;
        std::uint32_t hash = 0;
        std::uint16_t parent = 0;
        bool directory = false;
        bool abandoned = false;  ///< staged data of a session that ended without its commit: Epoch due
    };
    struct Chunk {
        std::uint32_t key = 0;  ///< id << 16 | chunk
        Location loc = none;      ///< committed
        Location pending = none;  ///< staged, committed with the file's next commit
    };
    struct OpenFile {
        bool used = false;
        bool dirty = false;  ///< changed since the last commit
        bool buffered = false;
        bool buffer_dirty = false;
        OpenMode mode{};
        std::uint16_t id = 0;
        std::uint16_t buffer_chunk = 0;
        std::uint32_t buffer_bytes = 0;
        std::uint32_t size = 0;
        std::uint32_t position = 0;
        std::array<std::byte, chunk> buffer{};
    };
    /// A record read and checked: its header, place and length on the flash.
    struct Record {
        RecordHeader h;
        Location loc;
        std::uint32_t bytes;
    };
    /// record: a whole one; end: erased flash; torn: not a whole record (where the power failed) -
    /// Record::bytes says where the next one starts: what the header promised, or the next program
    /// unit if the header is torn too (programming goes in order: nothing after it was programmed).
    enum class Scan : std::uint8_t { record, end, torn };

public:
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
        /// volume ran full or the flash failed after some were taken (the error if none): close()
        /// then commits these. Visible to others, and safe from a power loss, after the next
        /// sync() or close().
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
        /// Cuts the file at the position (committed with the next sync()).
        Result<> truncate() noexcept {
            auto f = state();
            if (!f) {
                return fail(f.error());
            }
            return fs_->file_truncate(**f);
        }
        /// Commits the file: all changes since the last commit, atomically.
        Result<> sync() noexcept {
            auto f = state();
            if (!f) {
                return fail(f.error());
            }
            return fs_->commit(**f);
        }
        /// Commits a file opened for writing and frees its slot.
        Result<> close() noexcept {
            if (fs_ == nullptr) {
                return {};
            }
            Result<> r;
            if (generation_ == fs_->generation_) {
                OpenFile& f = fs_->files_[slot_];
                r = fs_->commit(f);
                if (!r) {
                    fs_->abandon(f);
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
        friend class FlashFs;
        File(FlashFs* fs, std::uint8_t slot, std::uint32_t generation) noexcept : fs_(fs), slot_(slot), generation_(generation) {}
        Result<OpenFile*> state() const noexcept {
            if (fs_ == nullptr || generation_ != fs_->generation_) {
                return fail(Error::NotMounted);
            }
            return &fs_->files_[slot_];
        }
        FlashFs* fs_ = nullptr;
        std::uint8_t slot_ = 0;
        std::uint32_t generation_ = 0;
    };

    class Directory {
    public:
        /// The next entry; std::nullopt at the end.
        Result<std::optional<Entry>> next() noexcept {
            if (fs_ == nullptr || generation_ != fs_->generation_) {
                return fail(Error::NotMounted);
            }
            while (++cursor_ <= Config.max_entries) {
                const Node& n = fs_->nodes_[cursor_];
                if (n.loc != none && n.parent == dir_) {
                    return fs_->entry(cursor_).transform([](const Entry& e) { return std::optional<Entry>{e}; });
                }
            }
            return std::optional<Entry>{};
        }

    private:
        friend class FlashFs;
        Directory(FlashFs* fs, std::uint16_t dir, std::uint32_t generation) noexcept : fs_(fs), generation_(generation), dir_(dir) {}
        FlashFs* fs_ = nullptr;
        std::uint32_t generation_ = 0;
        std::uint16_t dir_ = 0;
        std::uint16_t cursor_ = 0;
    };

    explicit FlashFs(Flash& flash) noexcept : flash_(flash) {}
    FlashFs(const FlashFs&) = delete;
    FlashFs& operator=(const FlashFs&) = delete;

    // ---- volume --------------------------------------------------------------------------------

    /// An empty volume: erases every block. Not while mounted (Busy).
    Result<> format() noexcept {
        if (mounted_) {
            return fail(Error::Busy);
        }
        for (std::uint32_t b = 0; b < blocks; ++b) {
            if (!flash_.erase(b)) {
                return fail(Error::Io);
            }
        }
        return start_block(0, 1, 1);
    }

    /// Finds the volume and builds the index; Corrupt if there is none.
    Result<> mount() noexcept {
        if (mounted_) {
            return {};
        }
        if (auto r = load(); !r) {
            return r;
        }
        mounted_ = true;
        ++generation_;
        return {};
    }

    /// Commits the open files and unmounts; open handles become invalid.
    Result<> unmount() noexcept {
        if (!mounted_) {
            return {};
        }
        const Result<> r = sync();
        mounted_ = false;
        ++generation_;
        return r;
    }

    [[nodiscard]] bool mounted() const noexcept { return mounted_; }

    /// Commits every file open for writing.
    Result<> sync() noexcept {
        if (!mounted_) {
            return fail(Error::NotMounted);
        }
        std::optional<Error> first;
        for (auto& f : files_) {
            if (auto r = commit(f); !r && !first) {
                first = r.error();
            }
        }
        if (first) {
            return fail(*first);
        }
        return {};
    }

    /// What files can take: the volume less the cleaner's reserve, and of that what is not in use.
    Result<SpaceInfo> space() noexcept {
        if (!mounted_) {
            return fail(Error::NotMounted);
        }
        return SpaceInfo{.capacity = budget, .free = budget - std::min(live_, budget)};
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
        std::uint16_t id = loc->id;
        bool dirty = false;
        if (id == flash_fs::no_id) {
            if (!has(mode, OpenMode::create)) {
                return fail(Error::NotFound);
            }
            auto created = create(loc->parent, path.filename(), false);
            if (!created) {
                return fail(created.error());
            }
            id = *created;
        } else {
            if (nodes_[id].directory) {
                return fail(Error::IsADirectory);
            }
            if (has(mode, OpenMode::create) && has(mode, OpenMode::exclusive)) {
                return fail(Error::Exists);
            }
            for (const auto& other : files_) {
                if (other.used && other.id == id && (writing || has(other.mode, OpenMode::write))) {
                    return fail(Error::Busy);
                }
            }
            dirty = has(mode, OpenMode::truncate) && nodes_[id].size != 0;
        }
        OpenFile& f = *slot;
        f.used = true;
        f.dirty = dirty;
        f.buffered = false;
        f.buffer_dirty = false;
        f.mode = mode;
        f.id = id;
        f.size = dirty ? 0 : nodes_[id].size;
        f.position = has(mode, OpenMode::append) ? f.size : 0;
        return File{this, static_cast<std::uint8_t>(slot - files_.begin()), generation_};
    }

    Result<Directory> open_directory(const Path& path) noexcept {
        if (!mounted_) {
            return fail(Error::NotMounted);
        }
        auto id = existing(path);
        if (!id) {
            return fail(id.error());
        }
        if (!nodes_[*id].directory) {
            return fail(Error::NotADirectory);
        }
        return Directory{this, *id, generation_};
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
        if (loc->id != flash_fs::no_id) {
            return fail(Error::Exists);
        }
        return create(loc->parent, path.filename(), true).transform([](std::uint16_t) {});
    }

    /// A file, or an empty directory.
    Result<> remove(const Path& path) noexcept {
        if (!mounted_) {
            return fail(Error::NotMounted);
        }
        if (path.is_root()) {
            return fail(Error::InvalidArgument);
        }
        auto id = existing(path);
        if (!id) {
            return fail(id.error());
        }
        if (nodes_[*id].directory) {
            if (std::ranges::any_of(nodes_, [&](const Node& n) { return n.loc != none && n.parent == *id; })) {
                return fail(Error::NotEmpty);
            }
        } else if (is_open(*id)) {
            return fail(Error::Busy);
        }
        // the tombstone: needed only while older records of the id exist, never copied
        if (auto r = append(Kind::Node, flash_fs::flag::removed, *id, nodes_[*id].parent, 0, {}); !r) {
            return fail(r.error());
        }
        drop(*id);
        return {};
    }

    /// Moves or renames a file or directory; replaces an existing file (not a directory) at `to`,
    /// atomically.
    Result<> rename(const Path& from, const Path& to) noexcept {
        if (!mounted_) {
            return fail(Error::NotMounted);
        }
        if (from.is_root() || to.is_root()) {
            return fail(Error::InvalidArgument);
        }
        auto src = existing(from);
        if (!src) {
            return fail(src.error());
        }
        if (!nodes_[*src].directory && is_open(*src)) {
            return fail(Error::Busy);
        }
        auto dst = locate(to);
        if (!dst) {
            return fail(dst.error());
        }
        for (std::uint16_t d = dst->parent; d != 0; d = nodes_[d].parent) {
            if (d == *src) {
                return fail(Error::InvalidArgument);  // a directory into itself
            }
        }
        if (dst->id == *src) {
            if (from == to) {
                return {};
            }
        } else if (dst->id != flash_fs::no_id) {
            if (nodes_[dst->id].directory || nodes_[*src].directory) {
                return fail(Error::Exists);
            }
            if (is_open(dst->id)) {
                return fail(Error::Busy);
            }
        }
        auto old = read_node(*src);
        if (!old) {
            return fail(old.error());
        }
        const std::uint16_t replaced = dst->id == *src ? flash_fs::no_id : dst->id;
        if (auto r = write_node(*src, dst->parent, to.filename(), old->modified, 0, replaced); !r) {
            return r;
        }
        if (replaced != flash_fs::no_id) {
            drop(replaced);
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
        auto id = existing(path);
        if (!id) {
            return fail(id.error());
        }
        return entry(*id);
    }

private:
    /// What a path names: its directory, and the id if it exists (no_id if not).
    struct Located {
        std::uint16_t parent = 0;
        std::uint16_t id = flash_fs::no_id;
    };

    /// Free blocks that only the cleaner uses: one for the copies of a tail, one more for the
    /// cleaning after a power loss that cut the previous one short.
    static constexpr std::uint32_t reserve_blocks = 2;
    static constexpr std::uint64_t budget = std::uint64_t{blocks - 1 - reserve_blocks} * block_capacity;

    // ---- flash ---------------------------------------------------------------------------------

    [[nodiscard]] static constexpr std::uint32_t block_of(Location l) noexcept { return l / block_bytes; }
    [[nodiscard]] static constexpr std::uint32_t offset_of(Location l) noexcept { return l % block_bytes; }

    Result<> read(Location l, std::span<std::byte> out) noexcept {
        if (!out.empty() && !flash_.read(block_of(l), offset_of(l), out)) {
            return fail(Error::Io);
        }
        return {};
    }
    template <class T>
    Result<T> read_as(Location l) noexcept {
        T v;
        return read(l, std::as_writable_bytes(std::span(&v, 1))).transform([&] { return v; });
    }

    [[nodiscard]] static std::uint32_t crc_of(const BlockHeader& h) noexcept {
        return storage::crc32(std::as_bytes(std::span(&h, 1)).first(offsetof(BlockHeader, crc)));
    }

    /// Erases block `b` and starts it with `sequence`.
    Result<> start_block(std::uint32_t b, std::uint32_t sequence, std::uint32_t tail) noexcept {
        if (!flash_.erase(b)) {
            return fail(Error::Io);
        }
        std::array<std::byte, header_bytes> raw;
        raw.fill(std::byte{0xFF});
        BlockHeader h{.magic = flash_fs::magic, .sequence = sequence, .tail = tail, .crc = 0};
        h.crc = crc_of(h);
        std::memcpy(raw.data(), &h, sizeof h);
        if (!flash_.program(b, 0, raw)) {
            return fail(Error::Io);
        }
        return {};
    }

    Result<std::optional<BlockHeader>> block_header(std::uint32_t b) noexcept {
        auto h = read_as<BlockHeader>(b * block_bytes);
        if (!h) {
            return fail(h.error());
        }
        if (h->magic != flash_fs::magic || h->crc != crc_of(*h)) {
            return std::optional<BlockHeader>{};
        }
        return std::optional<BlockHeader>{*h};
    }

    /// The record at `l` with its payload in scratch_: end (erased flash), torn (anything that
    /// is not a whole record: where the power failed), or a checked record.
    Result<Scan> scan(Location l, Record& r) noexcept {
        if (offset_of(l) == 0 || offset_of(l) + sizeof(RecordHeader) > block_bytes) {
            return Scan::end;  // offset 0: the previous record ended the block, this is the next one's header
        }
        auto raw = read(l, std::span(scratch_).first(sizeof(RecordHeader)));
        if (!raw) {
            return fail(raw.error());
        }
        if (std::ranges::all_of(std::span(scratch_).first(sizeof(RecordHeader)), [](std::byte b) { return b == std::byte{0xFF}; })) {
            return Scan::end;
        }
        std::memcpy(&r.h, scratch_.data(), sizeof r.h);
        r.loc = l;
        r.bytes = align(sizeof(RecordHeader) + r.h.size);
        if (r.h.size > max_record - sizeof(RecordHeader) || offset_of(l) + r.bytes > block_bytes) {
            r.bytes = Flash::program_bytes;  // the header itself is torn: nothing after it was programmed
            return Scan::torn;
        }
        if (auto p = read(l + sizeof(RecordHeader), std::span(scratch_).subspan(sizeof(RecordHeader), r.h.size)); !p) {
            return fail(p.error());
        }
        const auto covered = std::span(scratch_).subspan(sizeof r.h.crc, sizeof(RecordHeader) - sizeof r.h.crc + r.h.size);
        if (storage::crc32(covered) != r.h.crc || r.h.kind < Kind::Node || r.h.kind > Kind::Retire) {
            return Scan::torn;
        }
        return Scan::record;
    }

    /// Programs the record assembled in scratch_ (header without CRC, payload) at the head.
    Result<Location> program_scratch(std::uint32_t payload) noexcept {
        RecordHeader h;
        std::memcpy(&h, scratch_.data(), sizeof h);
        h.size = static_cast<std::uint16_t>(payload);
        std::memcpy(scratch_.data(), &h, sizeof h);
        const std::uint32_t bytes = align(sizeof(RecordHeader) + payload);
        std::fill(scratch_.begin() + sizeof(RecordHeader) + payload, scratch_.begin() + bytes, std::byte{0xFF});
        h.crc = storage::crc32(std::span(scratch_).subspan(sizeof h.crc, sizeof(RecordHeader) - sizeof h.crc + payload));
        std::memcpy(scratch_.data(), &h.crc, sizeof h.crc);
        const Location l = head_block_ * block_bytes + head_offset_;
        if (!flash_.program(head_block_, head_offset_, std::span(scratch_).first(bytes))) {
            head_offset_ = block_bytes;  // what follows is not erased any more: the next record starts a block
            return fail(Error::Io);
        }
        head_offset_ += bytes;
        return l;
    }

    // ---- the ring ------------------------------------------------------------------------------

    [[nodiscard]] std::uint32_t free_blocks() const noexcept { return blocks - (head_sequence_ - tail_sequence_ + 1); }

    Result<> advance() noexcept {
        if (free_blocks() == 0) {
            return fail(Error::NoSpace);  // the next block is the tail: never
        }
        const std::uint32_t next = (head_block_ + 1) % blocks;
        if (auto r = start_block(next, head_sequence_ + 1, tail_sequence_); !r) {
            return r;
        }
        head_block_ = next;
        ++head_sequence_;
        head_offset_ = header_bytes;
        return {};
    }

    /// Room for an ordinary record of `bytes` at the head: starts blocks and cleans the tail.
    Result<> room(std::uint32_t bytes) noexcept {
        // before anything else: what makes staged data of ended sessions uncommittable
        if (needs_epoch_) {
            needs_epoch_ = false;
            if (auto r = append(Kind::Epoch, 0, 0, 0, 0, {}); !r) {
                needs_epoch_ = true;
                return fail(r.error());
            }
        }
        for (std::uint16_t id = 1; id <= Config.max_entries; ++id) {
            if (nodes_[id].abandoned) {
                nodes_[id].abandoned = false;
                if (auto r = append(Kind::Epoch, 0, id, 0, 0, {}); !r) {
                    nodes_[id].abandoned = true;
                    return fail(r.error());
                }
            }
        }
        for (std::uint32_t round = 0; round <= 2 * blocks; ++round) {
            // A power loss during a cleaning leaves its copies and the block it started: the
            // cleaner gets its reserve back before anything else is written.
            if (free_blocks() < reserve_blocks) {
                if (auto r = clean(); !r) {
                    return r;
                }
                continue;
            }
            if (head_offset_ + bytes <= limit) {
                return {};
            }
            if (free_blocks() > reserve_blocks) {
                if (auto r = advance(); !r) {
                    return r;
                }
            } else if (auto r = clean(); !r) {
                return r;
            }
        }
        return fail(Error::NoSpace);
    }

    /// Copies the tail's live records to the head and retires it. Its copies fit into one block
    /// (they did in the tail), so the one free block that room() keeps is always enough.
    Result<> clean() noexcept {
        Location l = tail_block_ * block_bytes + header_bytes;
        for (Record r; head_block_ != tail_block_;) {
            auto s = scan(l, r);
            if (!s) {
                return fail(s.error());
            }
            if (*s == Scan::end) {
                break;
            }
            l += r.bytes;
            if (*s == Scan::torn) {
                continue;
            }
            if (auto c = copy(r); !c) {
                return c;
            }
        }
        // the Retire record may use the end of the block that ordinary records leave
        if (head_offset_ + retire_bytes > block_bytes) {
            if (auto r = advance(); !r) {
                return r;
            }
        }
        RecordHeader h{.crc = 0, .size = 0, .kind = Kind::Retire, .flags = 0, .id = 0, .aux = 0, .value = tail_sequence_};
        std::memcpy(scratch_.data(), &h, sizeof h);
        if (auto w = program_scratch(0); !w) {
            return fail(w.error());
        }
        tail_block_ = (tail_block_ + 1) % blocks;
        ++tail_sequence_;
        return {};
    }

    /// Copies a record of the tail (in scratch_) to the head if it is live.
    Result<> copy(const Record& r) noexcept {
        Location* ref = nullptr;
        RecordHeader h = r.h;
        if (h.kind == Kind::Node) {
            if (h.id > Config.max_entries || nodes_[h.id].loc != r.loc) {
                return {};
            }
            ref = &nodes_[h.id].loc;
            // A copy commits and replaces nothing: what it did concerns older records only, and
            // the replaced id may belong to another file by now.
            h.flags &= static_cast<std::uint8_t>(~flash_fs::flag::commit);
            constexpr std::uint16_t none_replaced = flash_fs::no_id;
            std::memcpy(scratch_.data() + sizeof h + offsetof(NodeBody, replaced), &none_replaced, sizeof none_replaced);
        } else if (h.kind == Kind::Data) {
            Chunk* c = find_chunk(key(h.id, h.aux));
            if (c == nullptr) {
                return {};
            }
            if (c->loc == r.loc) {
                ref = &c->loc;
                h.flags = flash_fs::flag::settled;
            } else if (c->pending == r.loc) {
                ref = &c->pending;
                h.flags = 0;
            } else {
                return {};
            }
        } else {
            return {};  // Epoch, Retire: only for what is older than them, which goes with this block
        }
        if (head_offset_ + r.bytes > limit) {
            if (auto a = advance(); !a) {
                return a;
            }
        }
        std::memcpy(scratch_.data(), &h, sizeof h);
        auto w = program_scratch(h.size);
        if (!w) {
            return fail(w.error());
        }
        *ref = *w;
        return {};
    }

    /// Appends a record (cleaning first if needed); its payload comes from `parts`.
    Result<Location> append(Kind kind, std::uint8_t flags, std::uint16_t id, std::uint16_t aux, std::uint32_t value,
                            std::initializer_list<std::span<const std::byte>> parts) noexcept {
        std::uint32_t payload = 0;
        for (const auto& p : parts) {
            payload += static_cast<std::uint32_t>(p.size());
        }
        if (auto r = room(align(sizeof(RecordHeader) + payload)); !r) {
            return fail(r.error());
        }
        RecordHeader h{.crc = 0, .size = 0, .kind = kind, .flags = flags, .id = id, .aux = aux, .value = value};
        std::memcpy(scratch_.data(), &h, sizeof h);
        std::size_t at = sizeof h;
        for (const auto& p : parts) {
            std::ranges::copy(p, scratch_.begin() + static_cast<std::ptrdiff_t>(at));
            at += p.size();
        }
        return program_scratch(payload);
    }

    // ---- mount ---------------------------------------------------------------------------------

    Result<> load() noexcept {
        // the newest block, and from it and its Retire records the oldest one still in use
        std::optional<BlockHeader> newest;
        std::uint32_t newest_block = 0;
        for (std::uint32_t b = 0; b < blocks; ++b) {
            auto h = block_header(b);
            if (!h) {
                return fail(h.error());
            }
            if (*h && (!newest || (*h)->sequence > newest->sequence)) {
                newest = *h;
                newest_block = b;
            }
        }
        if (!newest) {
            return fail(Error::Corrupt);
        }
        std::uint32_t tail = newest->tail;
        Location l = newest_block * block_bytes + header_bytes;
        for (Record r;;) {
            auto s = scan(l, r);
            if (!s) {
                return fail(s.error());
            }
            if (*s == Scan::end) {
                break;
            }
            if (*s == Scan::record && r.h.kind == Kind::Retire && r.h.value + 1 > tail) {
                tail = r.h.value + 1;
            }
            l += r.bytes;
        }
        if (tail > newest->sequence || newest->sequence - tail >= blocks) {
            return fail(Error::Corrupt);
        }
        head_block_ = newest_block;
        head_sequence_ = newest->sequence;
        tail_sequence_ = tail;
        tail_block_ = (newest_block + blocks - (head_sequence_ - tail)) % blocks;

        nodes_ = {};
        nodes_[0].loc = none;
        nodes_[0].directory = true;
        chunk_count_ = 0;
        files_ = {};
        needs_epoch_ = false;
        for (std::uint32_t k = 0, b = tail_block_; k <= head_sequence_ - tail_sequence_; ++k, b = (b + 1) % blocks) {
            auto h = block_header(b);
            if (!h) {
                return fail(h.error());
            }
            if (!*h || (*h)->sequence != tail_sequence_ + k) {
                return fail(Error::Corrupt);
            }
            l = b * block_bytes + header_bytes;
            for (Record r;;) {
                auto s = scan(l, r);
                if (!s) {
                    return fail(s.error());
                }
                if (*s == Scan::end) {
                    break;
                }
                if (*s == Scan::record) {
                    if (auto a = apply(r); !a) {
                        return a;
                    }
                }
                l += r.bytes;
            }
        }
        head_offset_ = l - head_block_ * block_bytes;  // block_bytes if the last record filled it
        // only erased flash may follow the head's last record (else the next record starts a block)
        bool torn = false;
        {
            for (std::uint32_t o = head_offset_; o < block_bytes; o += max_record) {
                const std::uint32_t n = std::min(max_record, block_bytes - o);
                if (auto r = read(head_block_ * block_bytes + o, std::span(scratch_).first(n)); !r) {
                    return r;
                }
                if (!std::ranges::all_of(std::span(scratch_).first(n), [](std::byte x) { return x == std::byte{0xFF}; })) {
                    torn = true;
                    break;
                }
            }
        }
        if (torn) {
            head_offset_ = block_bytes;  // the next record starts a new block
        }
        // staged data that no commit followed: the session was cut off
        for (std::uint32_t i = 0; i < chunk_count_; ++i) {
            if (chunks_[i].pending != none) {
                chunks_[i].pending = none;
                needs_epoch_ = true;
            }
        }
        erase_chunks_if([&](const Chunk& c) { return c.loc == none || nodes_[c.key >> 16].loc == none; });
        for (std::uint16_t id = 1; id <= Config.max_entries; ++id) {
            const Node& n = nodes_[id];
            if (n.loc != none && (!nodes_[n.parent].directory || (n.parent != 0 && nodes_[n.parent].loc == none))) {
                return fail(Error::Corrupt);
            }
        }
        live_ = 0;
        for (std::uint16_t id = 1; id <= Config.max_entries; ++id) {
            if (nodes_[id].loc != none) {
                auto b = bytes_at(nodes_[id].loc);
                if (!b) {
                    return fail(b.error());
                }
                live_ += *b;
            }
        }
        for (std::uint32_t i = 0; i < chunk_count_; ++i) {
            auto b = bytes_at(chunks_[i].loc);
            if (!b) {
                return fail(b.error());
            }
            live_ += *b;
        }
        return {};
    }

    /// One record of the scan, in log order.
    Result<> apply(const Record& r) noexcept {
        const RecordHeader& h = r.h;
        if (((h.kind == Kind::Node || h.kind == Kind::Data) && h.id == 0) || h.id > Config.max_entries) {
            return fail(Error::Unsupported);  // a volume of a FlashFs with more entries
        }
        switch (h.kind) {
            case Kind::Node: {
                if ((h.flags & flash_fs::flag::removed) != 0) {
                    forget(h.id);
                    return {};
                }
                NodeBody body;
                if (h.size < sizeof body || h.size - sizeof body > max_name || h.aux > Config.max_entries) {
                    return fail(Error::Corrupt);
                }
                std::memcpy(&body, scratch_.data() + sizeof h, sizeof body);
                const std::string_view name(reinterpret_cast<const char*>(scratch_.data() + sizeof h + sizeof body), h.size - sizeof body);
                if (body.replaced != flash_fs::no_id && body.replaced != h.id && body.replaced <= Config.max_entries) {
                    forget(body.replaced);
                }
                nodes_[h.id] = Node{.loc = r.loc, .size = h.value, .hash = flash_fs::hash(name), .parent = h.aux,
                                    .directory = (h.flags & flash_fs::flag::directory) != 0};
                if ((h.flags & flash_fs::flag::commit) != 0) {
                    promote(h.id, h.value);
                }
                return {};
            }
            case Kind::Data: {
                if (h.size > chunk) {
                    return fail(Error::Unsupported);
                }
                auto c = chunk_slot(key(h.id, h.aux));
                if (!c) {
                    return fail(c.error());
                }
                ((h.flags & flash_fs::flag::settled) != 0 ? (*c)->loc : (*c)->pending) = r.loc;
                return {};
            }
            case Kind::Epoch:  // id 0: every file's (after a mount), else one file's (a failed close)
                for (std::uint32_t i = 0; i < chunk_count_; ++i) {
                    if (h.id == 0 || (chunks_[i].key >> 16) == h.id) {
                        chunks_[i].pending = none;
                    }
                }
                return {};
            case Kind::Retire:
                return {};
        }
        return fail(Error::Corrupt);
    }

    // ---- the index -----------------------------------------------------------------------------

    [[nodiscard]] static constexpr std::uint32_t key(std::uint16_t id, std::uint16_t c) noexcept { return std::uint32_t{id} << 16 | c; }

    [[nodiscard]] Chunk* lower(std::uint32_t k) noexcept {
        return std::lower_bound(chunks_.data(), chunks_.data() + chunk_count_, k, [](const Chunk& c, std::uint32_t v) { return c.key < v; });
    }
    [[nodiscard]] Chunk* find_chunk(std::uint32_t k) noexcept {
        Chunk* c = lower(k);
        return c != chunks_.data() + chunk_count_ && c->key == k ? c : nullptr;
    }
    /// The entry of `k`, made if there is none (NoSpace if the index is full).
    Result<Chunk*> chunk_slot(std::uint32_t k) noexcept {
        Chunk* c = lower(k);
        Chunk* end = chunks_.data() + chunk_count_;
        if (c != end && c->key == k) {
            return c;
        }
        if (chunk_count_ == Config.max_chunks) {
            return fail(Error::NoSpace);
        }
        std::move_backward(c, end, end + 1);
        *c = Chunk{.key = k};
        ++chunk_count_;
        return c;
    }
    template <class Pred>
    void erase_chunks_if(Pred pred) noexcept {
        Chunk* end = std::remove_if(chunks_.data(), chunks_.data() + chunk_count_, pred);
        chunk_count_ = static_cast<std::uint32_t>(end - chunks_.data());
    }
    /// The chunks of `id`.
    [[nodiscard]] std::span<Chunk> chunks_of(std::uint16_t id) noexcept {
        Chunk* first = lower(key(id, 0));
        Chunk* last = id == 0xFFFF ? chunks_.data() + chunk_count_ : lower(key(static_cast<std::uint16_t>(id + 1), 0));
        return {first, last};
    }

    /// A commit of `id` with `size`: staged chunks become the content, chunks past the end go.
    void promote(std::uint16_t id, std::uint32_t size) noexcept {
        const std::uint32_t kept = (size + chunk - 1) / chunk;
        for (Chunk& c : chunks_of(id)) {
            if (c.pending != none) {
                c.loc = std::exchange(c.pending, none);
            }
            if ((c.key & 0xFFFF) >= kept) {
                c.loc = none;
            }
        }
        erase_chunks_if([&](const Chunk& c) { return (c.key >> 16) == id && c.loc == none && c.pending == none; });
    }

    /// Forgets `id` and its chunks (mount).
    void forget(std::uint16_t id) noexcept {
        nodes_[id] = Node{};
        erase_chunks_if([&](const Chunk& c) { return (c.key >> 16) == id; });
    }

    /// Forgets `id` and its chunks and gives back what they took.
    void drop(std::uint16_t id) noexcept {
        live_ -= bytes_or_zero(nodes_[id].loc);
        for (const Chunk& c : chunks_of(id)) {
            live_ -= bytes_or_zero(c.loc) + bytes_or_zero(c.pending);
        }
        forget(id);
    }

    /// The length of the record at `l` on the flash.
    Result<std::uint32_t> bytes_at(Location l) noexcept {
        if (l == none) {
            return 0u;
        }
        return read_as<RecordHeader>(l).transform([](const RecordHeader& h) { return align(sizeof(RecordHeader) + h.size); });
    }
    [[nodiscard]] std::uint32_t bytes_or_zero(Location l) noexcept { return bytes_at(l).value_or(0); }

    // ---- nodes ---------------------------------------------------------------------------------

    struct NodeInfo {
        std::uint32_t modified = 0;
        std::uint32_t name_bytes = 0;  ///< in name_
    };

    /// The newest record of `id`: its time stamp, and its name into name_.
    Result<NodeInfo> read_node(std::uint16_t id) noexcept {
        auto h = read_as<RecordHeader>(nodes_[id].loc);
        if (!h) {
            return fail(h.error());
        }
        auto body = read_as<NodeBody>(nodes_[id].loc + sizeof(RecordHeader));
        if (!body) {
            return fail(body.error());
        }
        const std::uint32_t n = h->size - static_cast<std::uint32_t>(sizeof(NodeBody));
        if (auto r = read(nodes_[id].loc + sizeof(RecordHeader) + sizeof(NodeBody), std::as_writable_bytes(std::span(name_).first(n))); !r) {
            return fail(r.error());
        }
        return NodeInfo{.modified = body->modified, .name_bytes = n};
    }

    /// A new node record of `id` (name and parent may be new), with the committed size; NoSpace if
    /// the volume cannot take it.
    Result<> write_node(std::uint16_t id, std::uint16_t parent, std::string_view name, std::uint32_t modified, std::uint8_t flags,
                        std::uint16_t replaced = flash_fs::no_id, std::uint32_t size = 0) noexcept {
        Node& n = nodes_[id];
        const std::uint32_t bytes = align(sizeof(RecordHeader) + sizeof(NodeBody) + static_cast<std::uint32_t>(name.size()));
        const std::uint32_t old = bytes_or_zero(n.loc);
        if (bytes > old && live_ + (bytes - old) > budget && replaced == flash_fs::no_id) {
            return fail(Error::NoSpace);
        }
        if ((flags & flash_fs::flag::commit) == 0) {
            size = n.size;
        }
        const NodeBody body{.modified = modified, .replaced = replaced, .reserved = 0xFFFF};
        auto l = append(Kind::Node, static_cast<std::uint8_t>(flags | (n.directory ? flash_fs::flag::directory : 0)), id, parent,
                        size, {std::as_bytes(std::span(&body, 1)), std::as_bytes(std::span(name))});
        if (!l) {
            return fail(l.error());
        }
        live_ += bytes;
        live_ -= bytes_or_zero(n.loc);  // after append: the cleaner may have moved it (same length)
        n.loc = *l;
        n.parent = parent;
        n.hash = flash_fs::hash(name);
        n.size = size;
        return {};
    }

    /// A new file or directory in `parent`.
    Result<std::uint16_t> create(std::uint16_t parent, std::string_view name, bool directory) noexcept {
        std::uint16_t id = 1;
        while (id <= Config.max_entries && nodes_[id].loc != none) {
            ++id;
        }
        if (id > Config.max_entries) {
            return fail(Error::NoSpace);
        }
        nodes_[id] = Node{.directory = directory};
        if (auto r = write_node(id, parent, name, flash_fs::pack(TimeSource::now()), 0); !r) {
            nodes_[id] = Node{};
            return fail(r.error());
        }
        return id;
    }

    Result<Entry> entry(std::uint16_t id) noexcept {
        auto info = read_node(id);
        if (!info) {
            return fail(info.error());
        }
        Entry e;
        e.set_name({name_.data(), info->name_bytes});
        e.size = nodes_[id].size;
        e.modified = flash_fs::unpack(info->modified);
        e.directory = nodes_[id].directory;
        return e;
    }

    /// The child `name` of `dir`, no_id if there is none.
    Result<std::uint16_t> child(std::uint16_t dir, std::string_view name) noexcept {
        const std::uint32_t h = flash_fs::hash(name);
        for (std::uint16_t id = 1; id <= Config.max_entries; ++id) {
            const Node& n = nodes_[id];
            if (n.loc == none || n.parent != dir || n.hash != h) {
                continue;
            }
            auto info = read_node(id);
            if (!info) {
                return fail(info.error());
            }
            if (std::string_view(name_.data(), info->name_bytes) == name) {
                return id;
            }
        }
        return flash_fs::no_id;
    }

    Result<Located> locate(const Path& path) noexcept {
        Located l;
        std::uint16_t dir = 0;
        auto names = path.components();
        for (auto it = names.begin(); it != names.end();) {
            const std::string_view name = *it;
            auto id = child(dir, name);
            if (!id) {
                return fail(id.error());
            }
            if (++it == names.end()) {
                return Located{.parent = dir, .id = *id};
            }
            if (*id == flash_fs::no_id) {
                return fail(Error::NotFound);
            }
            if (!nodes_[*id].directory) {
                return fail(Error::NotADirectory);
            }
            dir = *id;
        }
        return l;  // the root
    }

    /// The id of an existing path (0: the root).
    Result<std::uint16_t> existing(const Path& path) noexcept {
        if (path.is_root()) {
            return std::uint16_t{0};
        }
        auto l = locate(path);
        if (!l) {
            return fail(l.error());
        }
        if (l->id == flash_fs::no_id) {
            return fail(Error::NotFound);
        }
        return l->id;
    }

    [[nodiscard]] bool is_open(std::uint16_t id) const noexcept {
        return std::ranges::any_of(files_, [&](const OpenFile& f) { return f.used && f.id == id; });
    }

    // ---- files ---------------------------------------------------------------------------------

    /// Where chunk `c` of an open file is: what it staged, else what is committed.
    [[nodiscard]] Location chunk_location(const OpenFile& f, std::uint32_t c) noexcept {
        const Chunk* e = find_chunk(key(f.id, static_cast<std::uint16_t>(c)));
        return e == nullptr ? none : e->pending != none ? e->pending : e->loc;
    }

    /// `out.size()` bytes of chunk `c` from `offset`, from the flash; zeros past what is stored.
    Result<> read_chunk(const OpenFile& f, std::uint32_t c, std::uint32_t offset, std::span<std::byte> out) noexcept {
        const Location l = chunk_location(f, c);
        std::uint32_t stored = 0;
        if (l != none) {
            auto h = read_as<RecordHeader>(l);
            if (!h) {
                return fail(h.error());
            }
            stored = h->size > offset ? std::min<std::uint32_t>(h->size - offset, static_cast<std::uint32_t>(out.size())) : 0;
            if (auto r = read(l + sizeof(RecordHeader) + offset, out.first(stored)); !r) {
                return r;
            }
        }
        std::ranges::fill(out.subspan(stored), std::byte{0});
        return {};
    }

    Result<std::size_t> file_read(OpenFile& f, std::span<std::byte> out) noexcept {
        if (!has(f.mode, OpenMode::read)) {
            return fail(Error::InvalidArgument);
        }
        const std::uint32_t n = std::min<std::uint32_t>(static_cast<std::uint32_t>(out.size()), f.size - f.position);
        for (std::uint32_t done = 0; done < n;) {
            const std::uint32_t c = f.position / chunk;
            const std::uint32_t offset = f.position % chunk;
            const std::uint32_t k = std::min(n - done, chunk - offset);
            const auto part = out.subspan(done, k);
            if (f.buffered && f.buffer_chunk == c) {
                std::copy_n(f.buffer.begin() + offset, k, part.begin());
            } else if (auto r = read_chunk(f, c, offset, part); !r) {
                return fail(r.error());
            }
            done += k;
            f.position += k;
        }
        return std::size_t{n};
    }

    Result<std::size_t> file_write(OpenFile& f, std::span<const std::byte> in) noexcept {
        if (!has(f.mode, OpenMode::write)) {
            return fail(Error::InvalidArgument);
        }
        if (has(f.mode, OpenMode::append)) {
            f.position = f.size;
        }
        if (in.size() > max_file - f.position) {
            return fail(Error::NoSpace);
        }
        std::uint32_t done = 0;
        while (done < in.size()) {
            const std::uint32_t c = f.position / chunk;
            const std::uint32_t offset = f.position % chunk;
            const std::uint32_t k = std::min(static_cast<std::uint32_t>(in.size()) - done, chunk - offset);
            if (!f.buffered || f.buffer_chunk != c) {
                if (auto r = fill_buffer(f, c); !r) {
                    if (done > 0) {
                        break;
                    }
                    return fail(r.error());
                }
            }
            std::copy_n(in.begin() + done, k, f.buffer.begin() + offset);
            f.buffer_bytes = std::max(f.buffer_bytes, offset + k);
            f.buffer_dirty = true;
            f.dirty = true;
            done += k;
            f.position += k;
            f.size = std::max(f.size, f.position);
        }
        return std::size_t{done};
    }

    /// Makes chunk `c` the buffered one: stages the buffered chunk, reads `c`.
    Result<> fill_buffer(OpenFile& f, std::uint32_t c) noexcept {
        if (auto r = stage(f); !r) {
            return r;
        }
        const std::uint32_t start = c * chunk;
        f.buffer_bytes = f.size > start ? std::min(chunk, f.size - start) : 0;
        if (auto r = read_chunk(f, c, 0, std::span(f.buffer).first(f.buffer_bytes)); !r) {
            f.buffered = false;
            return r;
        }
        f.buffer_chunk = static_cast<std::uint16_t>(c);
        f.buffered = true;
        return {};
    }

    /// Writes the buffered chunk as staged data (committed with the file's next commit).
    Result<> stage(OpenFile& f) noexcept {
        if (!f.buffered || !f.buffer_dirty) {
            return {};
        }
        const std::uint32_t k = key(f.id, f.buffer_chunk);
        const std::uint32_t bytes = align(sizeof(RecordHeader) + f.buffer_bytes);
        auto slot = chunk_slot(k);
        if (!slot) {
            return fail(slot.error());
        }
        const std::uint32_t old = bytes_or_zero((*slot)->pending);
        if (bytes > old && live_ + (bytes - old) > budget) {
            if ((*slot)->loc == none && (*slot)->pending == none) {
                erase_chunks_if([&](const Chunk& c) { return c.key == k; });
            }
            return fail(Error::NoSpace);
        }
        auto l = append(Kind::Data, 0, f.id, f.buffer_chunk, 0, {std::span<const std::byte>(f.buffer).first(f.buffer_bytes)});
        Chunk* c = find_chunk(k);  // the cleaner may have moved entries' locations, not the entries
        if (!l) {
            if (c != nullptr && c->loc == none && c->pending == none) {
                erase_chunks_if([&](const Chunk& e) { return e.key == k; });
            }
            return fail(l.error());
        }
        live_ += bytes;
        live_ -= bytes_or_zero(c->pending);
        c->pending = *l;
        f.buffer_dirty = false;
        return {};
    }

    Result<> file_truncate(OpenFile& f) noexcept {
        if (!has(f.mode, OpenMode::write)) {
            return fail(Error::InvalidArgument);
        }
        if (f.position == f.size) {
            return {};
        }
        f.size = f.position;
        if (f.buffered) {
            const std::uint32_t start = f.buffer_chunk * chunk;
            if (start >= f.size) {
                f.buffered = false;
                f.buffer_dirty = false;
            } else {
                f.buffer_bytes = std::min(f.buffer_bytes, f.size - start);
            }
        }
        f.dirty = true;
        return {};
    }

    /// The commit of an open file: one Node record makes everything staged its content.
    Result<> commit(OpenFile& f) noexcept {
        if (!f.used || !f.dirty) {
            return {};
        }
        if (auto r = stage(f); !r) {
            return r;
        }
        auto info = read_node(f.id);
        if (!info) {
            return fail(info.error());
        }
        if (auto r = write_node(f.id, nodes_[f.id].parent, {name_.data(), info->name_bytes}, flash_fs::pack(TimeSource::now()),
                                flash_fs::flag::commit, flash_fs::no_id, f.size);
            !r) {
            return r;
        }
        const std::uint32_t kept = (f.size + chunk - 1) / chunk;
        for (const Chunk& c : chunks_of(f.id)) {
            const bool cut = (c.key & 0xFFFF) >= kept;  // beyond the committed size
            if (c.pending != none || cut) {
                live_ -= bytes_or_zero(c.loc);            // replaced or cut off
            }
            if (c.pending != none && cut) {
                live_ -= bytes_or_zero(c.pending);
            }
        }
        promote(f.id, f.size);
        f.dirty = false;
        return {};
    }

    /// A session that ends without its commit (close() failed): its staged data must never be
    /// committed by a later session - an Epoch record of the file goes before the next record.
    void abandon(OpenFile& f) noexcept {
        f.buffered = false;
        f.buffer_dirty = false;
        if (!f.dirty) {
            return;
        }
        f.dirty = false;
        for (Chunk& c : chunks_of(f.id)) {
            if (c.pending != none) {
                live_ -= bytes_or_zero(std::exchange(c.pending, none));
                nodes_[f.id].abandoned = true;
            }
        }
        erase_chunks_if([&](const Chunk& c) { return c.loc == none && c.pending == none; });
    }

    static constexpr std::uint32_t max_file = std::min<std::uint64_t>(std::uint64_t{0x10000} * chunk, 0xFFFF'FFFFu);

    // ---- state ---------------------------------------------------------------------------------

    Flash& flash_;
    std::array<Node, Config.max_entries + 1> nodes_{};  ///< [0]: the root
    std::array<Chunk, Config.max_chunks> chunks_{};     ///< sorted by key
    std::uint32_t chunk_count_ = 0;
    std::array<OpenFile, Config.max_open_files> files_{};
    alignas(8) std::array<std::byte, max_record> scratch_{};
    std::array<char, max_path> name_{};
    std::uint32_t head_block_ = 0;
    std::uint32_t head_sequence_ = 0;
    std::uint32_t head_offset_ = block_bytes;
    std::uint32_t tail_block_ = 0;
    std::uint32_t tail_sequence_ = 0;
    std::uint64_t live_ = 0;  ///< bytes of the records that are current
    std::uint32_t generation_ = 0;
    bool mounted_ = false;
    bool needs_epoch_ = false;
};

}  // namespace rtos::fs
