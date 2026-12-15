// SPDX-License-Identifier: MIT
//
// Receives an update file (update_file.hpp) as a stream - an HTTPS upload, a CAN transfer - and
// writes it into the slots (slots.hpp) without holding it in RAM:
//
//   rtos::update::Receiver<decltype(fw), decltype(pkg)> rx{&fw, &pkg, identity};
//   rx.begin(content_length, expectation);
//   while (...) rx.write(chunk);       // any chunk sizes
//   const auto r = rx.finish();        // r.check == Check::ok: committed
//
// - The first bytes are the header and the section table; they are checked (check()) before any
//   flash is touched. A firmware section goes into the inactive firmware slot, its firmware_info
//   is checked against this device's product and chip (it must come before the firmware), every
//   other section goes into the package slot that is not active, one after the other (their
//   offsets in the slot header are compacted).
// - Every section's SHA-256 is computed while it streams; finish() compares them and only then
//   commits: the package's header first, then the firmware's descriptor and boot record. A file
//   with both (a bundle) is safe in any power loss: the new package carries the new firmware's
//   compat id, so the old firmware never mounts it, and the new firmware does once it runs.
// - Any error ends the stream (write() returns the error, later bytes are ignored); nothing is
//   committed. abort(): the connection broke.
// - write() blocks while the flash erases (one erase block at a time): call it from background
//   work in bounded chunks (the HTTPS server's upload steps).
//
// Fw / Pkg: FirmwareSlots / PackageSlots, or void for a device without them.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string_view>
#include <type_traits>

#include "rtos/update/sha256.hpp"
#include "rtos/update/slots.hpp"
#include "rtos/update/update_file.hpp"

namespace rtos::update {

/// What firmware this device takes.
struct Identity {
    std::string_view product;
    std::string_view chip;
};

struct ReceiveResult {
    Check check = Check::aborted;
    bool firmware = false;  ///< a firmware was committed: it starts after a restart
    bool package = false;   ///< a package was committed
};

namespace detail {
struct NoWriter {
    void begin(...) noexcept {}
    bool write(std::span<const std::byte>) noexcept { return false; }
    bool flush() noexcept { return false; }
};
template <class Slots>
struct WriterOf {
    using type = NoWriter;
};
template <class R, class S>
struct WriterOf<FirmwareSlots<R, S>> {
    using type = FlashWriter<S>;
};
template <class F>
struct WriterOf<PackageSlots<F>> {
    using type = FlashWriter<F>;
};
}  // namespace detail

template <class Fw, class Pkg>
class Receiver {
    static constexpr bool has_fw = !std::is_void_v<Fw>;
    static constexpr bool has_pkg = !std::is_void_v<Pkg>;
    using FwSlots = std::conditional_t<has_fw, Fw, int>;
    using PkgSlots = std::conditional_t<has_pkg, Pkg, int>;
    using FwWriter = typename detail::WriterOf<FwSlots>::type;
    using PkgWriter = typename detail::WriterOf<PkgSlots>::type;

public:
    Receiver(FwSlots* firmware, PkgSlots* packages, const Identity& identity) noexcept
        : fw_(firmware), pkg_(packages), identity_(identity) {}

    /// The limits this device has (for Expectation).
    [[nodiscard]] static constexpr std::uint32_t max_firmware() noexcept {
        if constexpr (has_fw) {
            return Fw::max_image;
        }
        return 0;
    }
    [[nodiscard]] static constexpr std::uint32_t max_package() noexcept {
        if constexpr (has_pkg) {
            return Pkg::max_data;
        }
        return 0;
    }

    Check begin(std::uint64_t size, const Expectation& e) noexcept {
        size_ = size;
        expect_ = e;
        expect_.max_firmware = fw_ != nullptr ? max_firmware() : 0;
        expect_.max_package = pkg_ != nullptr ? max_package() : 0;
        pos_ = 0;
        table_fill_ = 0;
        table_ok_ = false;
        section_ = 0;
        info_seen_ = false;
        status_ = size < header_bytes ? Check::bad_layout : Check::ok;
        sha_.reset();
        return status_;
    }

    /// The next bytes of the file. Returns the state: ok, or the error that ended the stream.
    Check write(std::span<const std::byte> data) noexcept {
        while (status_ == Check::ok && !data.empty()) {
            if (pos_ + data.size() > size_) {
                status_ = Check::bad_layout;  // more than announced
                break;
            }
            if (!table_ok_) {
                data = take_table(data);
                continue;
            }
            data = take_data(data);
        }
        return status_;
    }

    ReceiveResult finish() noexcept {
        if (status_ == Check::ok && (pos_ != size_ || !table_ok_ || section_ != table_.header.section_count)) {
            status_ = Check::bad_layout;
        }
        ReceiveResult r{.check = status_};
        if (status_ != Check::ok) {
            return r;
        }
        if constexpr (has_pkg) {
            if (table_.has_package()) {
                Table stored = table_;  // the package's sections, offsets compacted
                std::uint16_t n = 0;
                std::uint32_t at = 0;
                for (const Section& s : table_.list()) {
                    if (Table::in_package(s.type)) {
                        stored.sections[n] = s;
                        stored.sections[n].offset = at;
                        at += s.size;
                        ++n;
                    }
                }
                stored.header.section_count = n;
                stored.header.header_size = static_cast<std::uint32_t>(header_bytes + n * section_bytes);
                if (!pkg_writer_.flush() || !pkg_->commit(stored)) {
                    r.check = status_ = Check::flash_error;
                    return r;
                }
                r.package = true;
            }
        }
        if constexpr (has_fw) {
            if (const Section* f = table_.find(section::firmware)) {
                SlotDescriptor d{.image_size = f->size, .sha256 = f->sha256, .info = info_, .compat = table_.header.compat};
                d.crc = d.compute_crc();
                if (!fw_writer_.flush() || !fw_->commit(d)) {
                    r.check = status_ = Check::flash_error;
                    return r;
                }
                r.firmware = true;
            }
        }
        status_ = Check::aborted;  // done: a second finish() commits nothing
        return r;
    }

    void abort() noexcept { status_ = Check::aborted; }

    [[nodiscard]] Check status() const noexcept { return status_; }
    [[nodiscard]] const Table& table() const noexcept { return table_; }
    [[nodiscard]] std::uint64_t received() const noexcept { return pos_; }

private:
    std::span<const std::byte> take_table(std::span<const std::byte> data) noexcept {
        auto* raw = reinterpret_cast<std::byte*>(&table_bytes_);
        std::size_t need = header_bytes;
        if (table_fill_ >= header_bytes) {
            Header h;
            std::memcpy(&h, raw, sizeof h);
            if (h.section_count == 0 || h.section_count > max_sections) {
                status_ = h.magic != expect_.magic ? Check::bad_magic : Check::bad_layout;
                return {};
            }
            need = header_bytes + h.section_count * section_bytes;
        }
        const std::size_t n = std::min(data.size(), need - table_fill_);
        std::memcpy(raw + table_fill_, data.data(), n);
        table_fill_ += n;
        pos_ += n;
        data = data.subspan(n);
        if (table_fill_ == need && need > header_bytes) {
            std::memcpy(&table_.header, raw, header_bytes);
            std::memcpy(table_.sections.data(), raw + header_bytes, table_.header.section_count * section_bytes);
            status_ = check(table_, size_, expect_);
            if (status_ != Check::ok) {
                return {};
            }
            table_ok_ = true;
            if constexpr (has_fw) {
                if (table_.has_firmware() && !fw_->begin_image(fw_writer_)) {
                    status_ = Check::flash_error;
                }
            }
            if constexpr (has_pkg) {
                if (table_.has_package() && !pkg_->begin_data(pkg_writer_)) {
                    status_ = Check::flash_error;
                }
            }
        }
        return data;
    }

    std::span<const std::byte> take_data(std::span<const std::byte> data) noexcept {
        if (section_ == table_.header.section_count) {
            pos_ += data.size();  // trailing bytes after the last section: ignored
            return {};
        }
        const Section& s = table_.sections[section_];
        if (pos_ < s.offset) {  // a gap before the section
            const std::size_t skip = std::min<std::uint64_t>(data.size(), s.offset - pos_);
            pos_ += skip;
            return data.subspan(skip);
        }
        const std::size_t n = std::min<std::uint64_t>(data.size(), std::uint64_t{s.offset} + s.size - pos_);
        const auto chunk = data.first(n);
        sha_.update(chunk);
        if (s.type == section::firmware) {
            if (!info_seen_) {
                status_ = Check::bad_layout;  // the info must come first: the product is checked before writing
                return {};
            }
            if constexpr (has_fw) {
                if (!fw_writer_.write(chunk)) {
                    status_ = Check::flash_error;
                }
            }
        } else if (s.type == section::firmware_info) {
            std::memcpy(reinterpret_cast<std::byte*>(&info_) + (pos_ - s.offset), chunk.data(), n);
        } else {
            if constexpr (has_pkg) {
                if (!pkg_writer_.write(chunk)) {
                    status_ = Check::flash_error;
                }
            }
        }
        pos_ += n;
        if (pos_ == std::uint64_t{s.offset} + s.size) {
            end_section(s);
        }
        return data.subspan(n);
    }

    void end_section(const Section& s) noexcept {
        const auto d = sha_.finish();
        if (!d || *d != s.sha256) {
            status_ = Check::bad_digest;
            return;
        }
        if (s.type == section::firmware_info) {
            info_seen_ = true;
            if (text(info_.product) != identity_.product || text(info_.chip) != identity_.chip) {
                status_ = Check::wrong_product;
                return;
            }
        }
        ++section_;
    }

    FwSlots* fw_;
    PkgSlots* pkg_;
    Identity identity_;
    Expectation expect_{};
    std::uint64_t size_ = 0;
    std::uint64_t pos_ = 0;
    struct TableBytes {
        std::array<std::byte, max_table_bytes> bytes;
    } table_bytes_{};
    std::size_t table_fill_ = 0;
    bool table_ok_ = false;
    Table table_{};
    std::uint16_t section_ = 0;
    bool info_seen_ = false;
    FirmwareInfo info_{};
    Check status_ = Check::aborted;
    Sha256 sha_;
    FwWriter fw_writer_{};
    PkgWriter pkg_writer_{};
};

}  // namespace rtos::update
