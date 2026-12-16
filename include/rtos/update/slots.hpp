// SPDX-License-Identifier: MIT
//
// Update slots in the device's flash, for any rtos::storage::FlashMemory:
//
//   FirmwareSlots  two firmware slots (A/B) and the boot record that says which one starts. The
//                  boot stage (the ESP32-S3's boot selector, an STM32 bank swap ...) reads the
//                  record with select(), the running firmware confirms itself with confirm().
//   PackageSlots   two package slots (A/B) for the data sections of update files (sensact: web UI
//                  and station configuration). mount() picks the newest slot whose package fits
//                  the RUNNING firmware (its compat id): after a firmware rollback the older
//                  package comes back by itself, and a firmware and its package never have to be
//                  switched in one step.
//
// The boot record (two copies, one erase block each, written alternately with a sequence number;
// a copy with a wrong CRC does not count, so a power loss while writing one leaves the other):
//
//   state new       written after an update: the slot has never started
//   state pending   the boot stage started it once; the firmware has not confirmed it yet
//   state valid     confirmed
//   state invalid   the slot did not confirm: the boot stage went back to the other slot
//
// A firmware slot: the image from its first byte (what the boot stage maps or copies), its last
// erase block the slot descriptor (size, SHA-256, FirmwareInfo, compat id) - written after the
// image was checked, before the boot record names the slot.
//
// A package slot: its first block holds the slot header (sequence, compat id, the update file's
// section table with offsets relative to the slot's data, CRC) - written last: a slot with half a
// package has no valid header. The section data follows from the second block.
//
// Writing blocks the calling thread while the flash erases and programs (a 4 KB sector on the
// ESP32-S3: tens of ms): the receiver runs as background work in bounded steps (receiver.hpp).
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>

#include "rtos/storage/crc32.hpp"
#include "rtos/storage/flash_memory.hpp"
#include "rtos/update/update_file.hpp"

namespace rtos::update {

enum class SlotState : std::uint8_t { empty, valid, pending, invalid, incompatible, fresh };

// ---- boot record ------------------------------------------------------------------------------

struct BootRecord {
    static constexpr std::uint32_t magic_value = 0x52'42'54'52;  // "RTBR"
    enum class State : std::uint8_t { fresh = 1, pending = 2, valid = 3, invalid = 4 };
    std::uint32_t magic = magic_value;
    std::uint32_t sequence = 0;
    std::uint8_t slot = 0;
    State state = State::valid;
    std::array<std::uint8_t, 2> reserved{};
    std::uint32_t crc = 0;

    [[nodiscard]] std::uint32_t compute_crc() const noexcept {
        return storage::crc32(std::as_bytes(std::span(this, 1)).first(offsetof(BootRecord, crc)));
    }
    [[nodiscard]] bool intact() const noexcept {
        return magic == magic_value && slot <= 1 && crc == compute_crc() && state >= State::fresh &&
               state <= State::invalid;
    }
};
static_assert(sizeof(BootRecord) == 16);

/// What the boot stage does: start `slot`, and first write `write` if set (a fresh slot becomes
/// pending, a pending one that never confirmed becomes invalid).
struct BootDecision {
    std::uint8_t slot = 0;
    std::optional<BootRecord> write;
};

/// The newest intact record of the two copies.
[[nodiscard]] constexpr std::optional<BootRecord> newest(const std::optional<BootRecord>& a,
                                                         const std::optional<BootRecord>& b) noexcept {
    const bool va = a && a->intact(), vb = b && b->intact();
    if (va && vb) {
        return static_cast<std::int32_t>(a->sequence - b->sequence) >= 0 ? a : b;
    }
    return va ? a : vb ? b : std::nullopt;
}

[[nodiscard]] inline BootRecord make_record(std::uint32_t sequence, std::uint8_t slot, BootRecord::State s) noexcept {
    BootRecord r{.sequence = sequence, .slot = slot, .state = s};
    r.crc = r.compute_crc();
    return r;
}

/// The boot stage's rule. No record (a device flashed by cable): slot 0.
[[nodiscard]] inline BootDecision select(const std::optional<BootRecord>& current) noexcept {
    if (!current) {
        return {.slot = 0, .write = std::nullopt};
    }
    const BootRecord& r = *current;
    switch (r.state) {
        case BootRecord::State::fresh:
            return {.slot = r.slot, .write = make_record(r.sequence + 1, r.slot, BootRecord::State::pending)};
        case BootRecord::State::pending:  // started once and never confirmed: back to the other one
            return {.slot = static_cast<std::uint8_t>(1 - r.slot),
                    .write = make_record(r.sequence + 1, r.slot, BootRecord::State::invalid)};
        case BootRecord::State::invalid: return {.slot = static_cast<std::uint8_t>(1 - r.slot), .write = std::nullopt};
        case BootRecord::State::valid: break;
    }
    return {.slot = r.slot, .write = std::nullopt};
}

/// The slot descriptor in a firmware slot's last block.
struct SlotDescriptor {
    static constexpr std::uint32_t magic_value = 0x44'57'46'52;  // "RFWD"
    std::uint32_t magic = magic_value;
    std::uint32_t image_size = 0;
    Digest sha256{};
    FirmwareInfo info{};
    CompatId compat{};
    std::uint32_t crc = 0;

    [[nodiscard]] std::uint32_t compute_crc() const noexcept {
        return storage::crc32(std::as_bytes(std::span(this, 1)).first(offsetof(SlotDescriptor, crc)));
    }
    [[nodiscard]] bool intact() const noexcept { return magic == magic_value && crc == compute_crc(); }
};
static_assert(sizeof(SlotDescriptor) == 4 + 4 + 32 + 104 + 32 + 4);

// ---- writing a FlashMemory sequentially ---------------------------------------------------------

/// Streams bytes into consecutive blocks of a FlashMemory: erases a block when the first byte for
/// it comes, programs whole program units (the rest of a unit waits in a small buffer).
template <storage::FlashMemory Flash>
class FlashWriter {
public:
    static_assert(Flash::program_bytes <= 64 && 64 % Flash::program_bytes == 0);

    void begin(Flash& flash, std::uint32_t first_block, std::uint32_t blocks) noexcept {
        flash_ = &flash;
        first_ = first_block;
        blocks_ = blocks;
        written_ = 0;
        fill_ = 0;
        ok_ = true;
    }
    bool write(std::span<const std::byte> data) noexcept {
        while (ok_ && !data.empty()) {
            const std::size_t n = std::min<std::size_t>(data.size(), Flash::program_bytes - fill_);
            std::memcpy(unit_.data() + fill_, data.data(), n);
            fill_ += n;
            data = data.subspan(n);
            if (fill_ == Flash::program_bytes) {
                ok_ = program_unit();
            }
        }
        return ok_;
    }
    /// Programs the last partial unit (padded with 0xFF).
    bool flush() noexcept {
        if (ok_ && fill_ != 0) {
            std::fill(unit_.begin() + static_cast<std::ptrdiff_t>(fill_), unit_.begin() + Flash::program_bytes,
                      std::byte{0xFF});
            ok_ = program_unit();
        }
        return ok_;
    }
    [[nodiscard]] std::uint32_t written() const noexcept { return written_ + static_cast<std::uint32_t>(fill_); }
    [[nodiscard]] bool ok() const noexcept { return ok_; }

private:
    bool program_unit() noexcept {
        const std::uint32_t block = written_ / Flash::block_bytes;
        const std::uint32_t at = written_ % Flash::block_bytes;
        if (block >= blocks_) {
            return false;
        }
        if (at == 0 && !flash_->erase(first_ + block)) {
            return false;
        }
        fill_ = 0;
        written_ += Flash::program_bytes;
        return flash_->program(first_ + block, at, std::span<const std::byte>(unit_.data(), Flash::program_bytes));
    }
    Flash* flash_ = nullptr;
    std::uint32_t first_ = 0, blocks_ = 0, written_ = 0;
    std::size_t fill_ = 0;
    bool ok_ = true;
    std::array<std::byte, 64> unit_{};
};

/// Programs `value` (padded to program units) at the start of block `block`, after erasing it.
template <storage::FlashMemory Flash, class T>
bool write_block(Flash& flash, std::uint32_t block, const T& value) noexcept {
    FlashWriter<Flash> w;
    w.begin(flash, block, 1);
    return w.write(std::as_bytes(std::span(&value, 1))) && w.flush();
}

template <storage::FlashMemory Flash, class T>
std::optional<T> read_block(Flash& flash, std::uint32_t block) noexcept {
    T value;
    if (!flash.read(block, 0, std::as_writable_bytes(std::span(&value, 1)))) {
        return std::nullopt;
    }
    return value;
}

// ---- firmware slots ------------------------------------------------------------------------------

/// `Records`: two blocks or more (the record's two copies in blocks 0 and 1). `Slots`: an even
/// number of blocks, two halves; each half is one slot, its last block the descriptor.
template <storage::FlashMemory Records, storage::FlashMemory Slots>
class FirmwareSlots {
public:
    static_assert(Records::block_count >= 2);
    static_assert(Slots::block_count >= 4 && Slots::block_count % 2 == 0);
    static constexpr std::uint32_t slot_blocks = Slots::block_count / 2;
    static constexpr std::uint32_t max_image = (slot_blocks - 1) * Slots::block_bytes;

    FirmwareSlots(Records& records, Slots& slots, std::uint8_t running) noexcept
        : records_(records), slots_(slots), running_(running) {}

    [[nodiscard]] std::uint8_t running() const noexcept { return running_; }
    [[nodiscard]] std::uint8_t inactive() const noexcept { return static_cast<std::uint8_t>(1 - running_); }
    [[nodiscard]] static constexpr std::uint32_t first_block(std::uint8_t slot) noexcept { return slot * slot_blocks; }

    [[nodiscard]] std::optional<BootRecord> record() noexcept {
        return newest(read_block<Records, BootRecord>(records_, 0), read_block<Records, BootRecord>(records_, 1));
    }
    [[nodiscard]] std::optional<SlotDescriptor> descriptor(std::uint8_t slot) noexcept {
        auto d = read_block<Slots, SlotDescriptor>(slots_, first_block(slot) + slot_blocks - 1);
        return d && d->intact() ? d : std::nullopt;
    }

    /// The state of a slot as the web app shows it.
    [[nodiscard]] SlotState state(std::uint8_t slot) noexcept {
        const auto r = record();
        if (r && r->slot == slot) {
            switch (r->state) {
                case BootRecord::State::fresh: return SlotState::fresh;
                case BootRecord::State::pending: return SlotState::pending;
                case BootRecord::State::invalid: return SlotState::invalid;
                case BootRecord::State::valid: return SlotState::valid;
            }
        }
        if (slot == running_) {
            return SlotState::valid;  // runs: flashed by cable, or confirmed before the other's update
        }
        return descriptor(slot) ? SlotState::valid : SlotState::empty;
    }

    /// The running firmware has not confirmed itself after an update yet.
    [[nodiscard]] bool pending_verify() noexcept {
        const auto r = record();
        return r && r->slot == running_ && r->state == BootRecord::State::pending;
    }

    /// The running firmware works: the boot stage keeps it (no rollback). True if nothing to do.
    bool confirm() noexcept {
        const auto r = record();
        if (!r || r->slot != running_ || r->state == BootRecord::State::valid) {
            return true;
        }
        return write_record(make_record(r->sequence + 1, running_, BootRecord::State::valid));
    }

    /// Writer for the inactive slot's image (receiver.hpp).
    /// The old descriptor goes first: a slot with half an image never looks complete.
    bool begin_image(FlashWriter<Slots>& w) noexcept {
        w.begin(slots_, first_block(inactive()), slot_blocks - 1);
        return slots_.erase(first_block(inactive()) + slot_blocks - 1);
    }

    /// After the image is in and checked: its descriptor, then the record that starts it next.
    bool commit(const SlotDescriptor& d) noexcept {
        if (!write_block(slots_, first_block(inactive()) + slot_blocks - 1, d)) {
            return false;
        }
        const auto r = record();
        return write_record(make_record(r ? r->sequence + 1 : 1, inactive(), BootRecord::State::fresh));
    }

    /// Reads back part of a slot's image (the receiver checks the digest of what landed in flash).
    bool read_image(std::uint8_t slot, std::uint32_t at, std::span<std::byte> out) noexcept {
        while (!out.empty()) {
            const std::uint32_t block = at / Slots::block_bytes, off = at % Slots::block_bytes;
            const std::size_t n = std::min<std::size_t>(out.size(), Slots::block_bytes - off);
            if (!slots_.read(first_block(slot) + block, off, out.first(n))) {
                return false;
            }
            out = out.subspan(n);
            at += static_cast<std::uint32_t>(n);
        }
        return true;
    }

    bool write_record(const BootRecord& r) noexcept { return write_block(records_, r.sequence % 2, r); }

private:
    Records& records_;
    Slots& slots_;
    std::uint8_t running_;
};

// ---- package slots ------------------------------------------------------------------------------

/// The header block of a package slot.
struct PackageHeader {
    static constexpr std::uint32_t magic_value = 0x47'4B'50'52;  // "RPKG"
    std::uint32_t magic = magic_value;
    std::uint32_t sequence = 0;
    Table table{};  ///< the update file's header and sections; offsets relative to the slot's data
    std::uint32_t crc = 0;

    [[nodiscard]] std::uint32_t compute_crc() const noexcept {
        return storage::crc32(std::as_bytes(std::span(this, 1)).first(offsetof(PackageHeader, crc)));
    }
    [[nodiscard]] bool intact() const noexcept {
        return magic == magic_value && crc == compute_crc() && table.header.section_count <= max_sections;
    }
};

template <storage::FlashMemory Flash>
class PackageSlots {
public:
    static_assert(Flash::block_count >= 4 && Flash::block_count % 2 == 0);
    static_assert(sizeof(PackageHeader) <= Flash::block_bytes);
    static constexpr std::uint32_t slot_blocks = Flash::block_count / 2;
    static constexpr std::uint32_t max_data = (slot_blocks - 1) * Flash::block_bytes;

    explicit PackageSlots(Flash& flash) noexcept : flash_(flash) {}

    /// Picks the newest slot whose package fits `running` (the running firmware's compat id).
    /// False: no such package (the application runs without one: its safe mode).
    bool mount(const CompatId& running) noexcept {
        running_ = running;
        active_.reset();
        std::optional<PackageHeader> best;
        for (std::uint8_t s = 0; s < 2; ++s) {
            const auto h = header(s);
            if (h && h->table.header.compat == running &&
                (!best || static_cast<std::int32_t>(h->sequence - best->sequence) > 0)) {
                best = h;
                active_ = s;
            }
        }
        if (best) {
            active_header_ = *best;
        }
        return active_.has_value();
    }

    [[nodiscard]] std::optional<std::uint8_t> active() const noexcept { return active_; }
    [[nodiscard]] const PackageHeader* active_header() const noexcept {
        return active_ ? &active_header_ : nullptr;
    }
    [[nodiscard]] std::optional<PackageHeader> header(std::uint8_t slot) noexcept {
        auto h = read_block<Flash, PackageHeader>(flash_, first_block(slot));
        return h && h->intact() ? h : std::nullopt;
    }
    [[nodiscard]] SlotState state(std::uint8_t slot) noexcept {
        const auto h = header(slot);
        if (!h) {
            return SlotState::empty;
        }
        return h->table.header.compat == running_ ? SlotState::valid : SlotState::incompatible;
    }

    /// The active package's section of `type`: where it is, for read().
    [[nodiscard]] const Section* find(std::uint16_t type) const noexcept {
        return active_ ? active_header_.table.find(type) : nullptr;
    }
    /// Reads from the active package's section `s` (from find()).
    bool read(const Section& s, std::uint32_t at, std::span<std::byte> out) noexcept {
        if (!active_ || at > s.size || out.size() > s.size - at) {
            return false;
        }
        return read_data(*active_, s.offset + at, out);
    }

    /// The slot the next package goes to: the one that is not active.
    [[nodiscard]] std::uint8_t target() const noexcept {
        return active_ ? static_cast<std::uint8_t>(1 - *active_) : 0;
    }
    /// The target's old header goes first: a slot with half a package never looks complete.
    bool begin_data(FlashWriter<Flash>& w) noexcept {
        w.begin(flash_, first_block(target()) + 1, slot_blocks - 1);
        return flash_.erase(first_block(target()));
    }
    bool read_data(std::uint8_t slot, std::uint32_t at, std::span<std::byte> out) noexcept {
        while (!out.empty()) {
            const std::uint32_t block = at / Flash::block_bytes, off = at % Flash::block_bytes;
            const std::size_t n = std::min<std::size_t>(out.size(), Flash::block_bytes - off);
            if (!flash_.read(first_block(slot) + 1 + block, off, out.first(n))) {
                return false;
            }
            out = out.subspan(n);
            at += static_cast<std::uint32_t>(n);
        }
        return true;
    }
    /// After the data is in and checked: the header makes the slot a package. The highest sequence
    /// of both slots + 1, so it wins over both.
    bool commit(const Table& table) noexcept {
        std::uint32_t seq = 0;
        for (std::uint8_t s = 0; s < 2; ++s) {
            if (const auto h = header(s)) {
                seq = std::max(seq, h->sequence);
            }
        }
        PackageHeader h{.sequence = seq + 1, .table = table};
        h.crc = h.compute_crc();
        return write_block(flash_, first_block(target()), h);
    }

    [[nodiscard]] static constexpr std::uint32_t first_block(std::uint8_t slot) noexcept { return slot * slot_blocks; }

private:
    Flash& flash_;
    CompatId running_{};
    std::optional<std::uint8_t> active_;
    PackageHeader active_header_{};
};

}  // namespace rtos::update
