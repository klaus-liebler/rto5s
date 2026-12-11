// SPDX-License-Identifier: MIT
//
// A CANopen slave (CiA 301) over the object dictionary that the EtherCAT slave serves as CoE
// (rtos/ethercat/object_dictionary.hpp): the same generated tables, the same registers, the same SDO
// abort codes - one dictionary, two buses. Pure: frames in, frames out, the time in milliseconds from
// the caller; the CAN driver and the thread are the application's.
//
//   NMT slave        boot-up (700h + node, 00h) after boot() and after the resets, then PRE-OPERATIONAL;
//                    start, stop, enter pre-operational, reset node, reset communication (000h, to this
//                    node or all)
//   heartbeat        700h + node with the NMT state every 1017h ms (0: off), and at once on a state change
//   SDO server       600h + node in, 580h + node out: expedited, segmented and block upload and download
//                    (block: CRC-16 CCITT, the client's sub-block size, a lost segment acknowledged and
//                    repeated, the protocol switch threshold of a block upload), the toggle bit checked, a
//                    stalled transfer aborted after `sdo_timeout_ms`. Values up to `SegmentBytes` bytes.
//                    Not served in STOPPED.
//   own objects      1001h error register (set_error_register()), 1017h producer heartbeat time (writable),
//                    1200h SDO server parameter; everything else comes from the dictionary
//
// Access: an entry's PRE-OP bits apply in PRE-OPERATIONAL, its OP bits in OPERATIONAL (ec::may_read/
// may_write with 2 and 8). The dictionary is the CANopen one: the application area 2000h-9FFFh as for
// EtherCAT, the communication area from canopen::standard_objects() (no 1C00h-1C13h). PDO, SYNC and EMCY
// follow (docs: firmware_factory_control_unit/docs/canopen-konzept.md).
//
//   rtos::canopen::Slave<> slave{od, bank, {.node_id = 0x20, .heartbeat_ms = 1000}};
//   slave.boot(now_ms);
//   on a frame:         slave.receive(frame, now_ms);   // an Event: NMT state changed, reset node
//   periodically:       slave.tick(now_ms);              // heartbeat, SDO timeout
//   to the driver:      Frame f; while (slave.pop(f)) can.send(...);   // block upload: pop() makes the
//                                                                       // next segment when the queue is empty
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

#include "rtos/ethercat/object_dictionary.hpp"
#include "rtos/ethercat/od_access.hpp"
#include "rtos/modbus/modbus.hpp"

namespace rtos::canopen {

namespace ec = rtos::ethercat;
namespace sdo_abort = ec::sdo_abort;

/// A classic CAN data frame with an 11-bit identifier (COB-ID).
struct Frame {
    std::uint16_t id = 0;
    std::uint8_t length = 0;  ///< 0..8
    std::array<std::uint8_t, 8> data{};
};

/// NMT states, as the heartbeat reports them.
enum class NmtState : std::uint8_t { initializing = 0x00, stopped = 0x04, operational = 0x05, pre_operational = 0x7F };

/// NMT command specifiers (byte 0 of a frame to 000h).
namespace nmt {
inline constexpr std::uint8_t start = 0x01, stop = 0x02, enter_pre_operational = 0x80, reset_node = 0x81,
                              reset_communication = 0x82;
}

/// Function codes of the pre-defined connection set (COB-ID = code + node, NMT and SYNC without).
namespace cob {
inline constexpr std::uint16_t nmt = 0x000, sync = 0x080, emcy = 0x080, sdo_tx = 0x580, sdo_rx = 0x600, heartbeat = 0x700;
}

struct SlaveConfig {
    std::uint8_t node_id = 0x20;         ///< 1..127
    std::uint16_t heartbeat_ms = 1000;   ///< 1017h after boot and the resets, 0: no heartbeat
    std::uint32_t sdo_timeout_ms = 1000; ///< a segmented transfer without the next request is aborted
};

/// What a received frame did, for the application.
enum class Event : std::uint8_t {
    none,
    state_changed,        ///< start, stop, enter pre-operational (state())
    reset_node,           ///< the application's values to their defaults; the slave has booted again
    reset_communication,  ///< the slave's communication parameters reset, booted again
};

struct Counters {
    std::uint32_t nmt_commands = 0, uploads = 0, downloads = 0, aborts = 0, client_aborts = 0, ignored = 0;
    std::uint32_t tx_overflows = 0;  ///< frames dropped: the transmit queue was full
    std::uint32_t last_abort = 0;
    std::uint16_t last_abort_index = 0;
    std::uint8_t last_abort_subindex = 0;
};

/// The standard objects for CANopen over `e` (which must outlive them): 1000h, 1008h, 1009h, 100Ah, 1018h -
/// those of ec::standard_objects() without EtherCAT's SyncManager and PDO assignment objects.
[[nodiscard]] constexpr std::array<ec::OdObject, 5> standard_objects(const ec::StandardEntries& e) noexcept {
    return {ec::OdObject{.index = 0x1000, .code = ec::object_var, .name = "Device type", .entries = e.device_type},
            ec::OdObject{.index = 0x1008, .code = ec::object_var, .name = "Device name", .entries = e.name},
            ec::OdObject{.index = 0x1009, .code = ec::object_var, .name = "Hardware version", .entries = e.hardware_version},
            ec::OdObject{.index = 0x100A, .code = ec::object_var, .name = "Software version", .entries = e.software_version},
            ec::OdObject{.index = 0x1018, .code = ec::object_record, .name = "Identity", .entries = e.identity}};
}

/// Objects the slave serves itself (a dictionary must not contain them).
[[nodiscard]] constexpr bool slave_object(std::uint16_t index) noexcept { return index == 0x1001 || index == 0x1017 || index == 0x1200; }

/// ec::valid_dictionary(), and nothing that belongs to EtherCAT (1C00h-1C13h) or to the slave itself.
template <std::size_t N>
[[nodiscard]] constexpr bool valid_dictionary(const std::array<ec::OdObject, N>& od) noexcept {
    if (!ec::valid_dictionary(od)) return false;
    return std::ranges::none_of(od, [](const ec::OdObject& o) {
        return slave_object(o.index) || (o.index >= 0x1C00 && o.index <= 0x1C13) ||
               o.entries[0].source == ec::Source::rx_assign || o.entries[0].source == ec::Source::tx_assign;
    });
}

/// CRC-16 of the SDO block transfer (CiA 301 7.2.4.3.16): polynomial 1021h, initial value 0.
[[nodiscard]] constexpr std::uint16_t crc16(std::span<const std::byte> d, std::uint16_t crc = 0) noexcept {
    for (const std::byte b : d) {
        crc = static_cast<std::uint16_t>(crc ^ (std::to_integer<std::uint16_t>(b) << 8));
        for (int i = 0; i < 8; ++i) crc = static_cast<std::uint16_t>((crc & 0x8000) != 0 ? (crc << 1) ^ 0x1021 : crc << 1);
    }
    return crc;
}

template <std::size_t TxDepth = 8, std::size_t SegmentBytes = 256>
class Slave {
public:
    Slave(std::span<const ec::OdObject> od, modbus::RegisterMap& map, SlaveConfig config) noexcept
        : od_(od), map_(map), config_(config) {
        contract_assert(config.node_id >= 1 && config.node_id <= 127);
        heartbeat_ms_ = config_.heartbeat_ms;
    }

    /// Power-on: the boot-up message, then PRE-OPERATIONAL.
    void boot(std::uint32_t now_ms) noexcept {
        heartbeat_ms_ = config_.heartbeat_ms;
        sdo_ = Transfer::idle;
        state_ = NmtState::pre_operational;
        send(Frame{.id = static_cast<std::uint16_t>(cob::heartbeat + config_.node_id), .length = 1, .data = {0x00}});
        last_heartbeat_ms_ = now_ms;
    }

    /// One received frame (anything not addressed to this node is ignored).
    Event receive(const Frame& f, std::uint32_t now_ms) noexcept {
        if (f.id == cob::nmt) return nmt_command(f, now_ms);
        if (f.id == cob::sdo_rx + config_.node_id) {
            if (state_ == NmtState::pre_operational || state_ == NmtState::operational) {
                sdo_request(f, now_ms);
            } else {
                ++counters_.ignored;  // STOPPED: no SDO
            }
            return Event::none;
        }
        return Event::none;
    }

    /// The heartbeat when due, the SDO timeout.
    void tick(std::uint32_t now_ms) noexcept {
        if (state_ == NmtState::initializing) return;
        if (heartbeat_ms_ != 0 && now_ms - last_heartbeat_ms_ >= heartbeat_ms_) heartbeat(now_ms);
        if (sdo_ != Transfer::idle && now_ms - sdo_last_ms_ >= config_.sdo_timeout_ms) abort(index_, sub_, sdo_abort::timeout);
    }

    /// The next frame to send; false: none.
    bool pop(Frame& f) noexcept {
        if (tx_count_ == 0 && sdo_ == Transfer::block_upload_sending) block_upload_segment();
        if (tx_count_ == 0) return false;
        f = tx_[tx_head_];
        tx_head_ = (tx_head_ + 1) % TxDepth;
        --tx_count_;
        return true;
    }

    [[nodiscard]] NmtState state() const noexcept { return state_; }
    [[nodiscard]] bool sdo_busy() const noexcept { return sdo_ != Transfer::idle; }
    [[nodiscard]] std::uint8_t node_id() const noexcept { return config_.node_id; }
    [[nodiscard]] std::uint16_t heartbeat_ms() const noexcept { return heartbeat_ms_; }
    [[nodiscard]] const Counters& counters() const noexcept { return counters_; }
    [[nodiscard]] std::span<const ec::OdObject> dictionary() const noexcept { return od_; }
    /// 1001h: bit 0 generic error, 1 current, 2 voltage, 3 temperature, 4 communication, 7 manufacturer.
    void set_error_register(std::uint8_t r) noexcept { error_register_ = r; }
    [[nodiscard]] std::uint8_t error_register() const noexcept { return error_register_; }

    [[nodiscard]] const ec::OdObject* find(std::uint16_t index) const noexcept {
        const auto it = std::ranges::lower_bound(od_, index, {}, &ec::OdObject::index);
        return it != od_.end() && it->index == index ? &*it : nullptr;
    }

private:
    enum class Transfer : std::uint8_t {
        idle,
        download,              ///< segmented
        upload,
        block_download,        ///< sub-blocks arrive
        block_download_end,    ///< the last sub-block acknowledged, the end request is due
        block_upload_start,    ///< initiated, the client's start is due
        block_upload_sending,  ///< pop() makes the sub-block's segments
        block_upload_ack,      ///< the sub-block sent, its acknowledge is due
        block_upload_end,      ///< the end sent, the client's end response is due
    };
    /// The largest sub-block (CiA 301: 1..127 segments of 7 bytes).
    static constexpr std::uint8_t max_block = static_cast<std::uint8_t>(std::min<std::size_t>(127, SegmentBytes / 7));
    static_assert(SegmentBytes >= 7, "a block holds at least one segment");

    // ---- frames ---------------------------------------------------------------------------------------
    void send(const Frame& f) noexcept {
        if (tx_count_ == TxDepth) {
            ++counters_.tx_overflows;
            return;
        }
        tx_[(tx_head_ + tx_count_) % TxDepth] = f;
        ++tx_count_;
    }
    void heartbeat(std::uint32_t now_ms) noexcept {
        send(Frame{.id = static_cast<std::uint16_t>(cob::heartbeat + config_.node_id), .length = 1,
                   .data = {static_cast<std::uint8_t>(state_)}});
        last_heartbeat_ms_ = now_ms;
    }
    /// An SDO response: 8 bytes, the command byte, index, subindex, then `data` (zero-filled).
    void sdo_response(std::uint8_t cmd, std::uint16_t index, std::uint8_t sub, std::span<const std::byte> data = {}) noexcept {
        Frame f{.id = static_cast<std::uint16_t>(cob::sdo_tx + config_.node_id), .length = 8,
                .data = {cmd, static_cast<std::uint8_t>(index), static_cast<std::uint8_t>(index >> 8), sub}};
        for (std::size_t i = 0; i < data.size() && i < 4; ++i) f.data[4 + i] = std::to_integer<std::uint8_t>(data[i]);
        send(f);
    }
    void abort(std::uint16_t index, std::uint8_t sub, std::uint32_t code) noexcept {
        ++counters_.aborts;
        counters_.last_abort = code, counters_.last_abort_index = index, counters_.last_abort_subindex = sub;
        std::array<std::byte, 4> c{};
        ec::od_detail::put32(c, 0, code);
        sdo_response(0x80, index, sub, c);
        sdo_ = Transfer::idle;
    }

    // ---- NMT ------------------------------------------------------------------------------------------
    Event nmt_command(const Frame& f, std::uint32_t now_ms) noexcept {
        if (f.length < 2 || (f.data[1] != 0 && f.data[1] != config_.node_id)) return Event::none;
        ++counters_.nmt_commands;
        const NmtState before = state_;
        switch (f.data[0]) {
            case nmt::start: state_ = NmtState::operational; break;
            case nmt::stop: state_ = NmtState::stopped, sdo_ = Transfer::idle; break;
            case nmt::enter_pre_operational: state_ = NmtState::pre_operational; break;
            case nmt::reset_node:
                error_register_ = 0;
                boot(now_ms);
                return Event::reset_node;
            case nmt::reset_communication: boot(now_ms); return Event::reset_communication;
            default: return Event::none;
        }
        if (state_ == before) return Event::none;
        heartbeat(now_ms);  // the master learns the new state at once
        return Event::state_changed;
    }

    // ---- SDO server -----------------------------------------------------------------------------------
    [[nodiscard]] std::uint8_t access_state() const noexcept { return state_ == NmtState::operational ? 8 : 2; }

    void sdo_request(const Frame& f, std::uint32_t now_ms) noexcept {
        if (f.length != 8) {  // SDO frames are always 8 bytes long
            ++counters_.ignored;
            return;
        }
        std::array<std::byte, 8> d{};
        for (std::size_t i = 0; i < 8; ++i) d[i] = std::byte(f.data[i]);
        const std::uint8_t cmd = f.data[0];
        const std::uint16_t index = static_cast<std::uint16_t>(f.data[1] | (f.data[2] << 8));
        const std::uint8_t sub = f.data[3];
        sdo_last_ms_ = now_ms;
        if (cmd == 0x80) {  // the client aborts (also during a sub-block): no answer
            ++counters_.client_aborts;
            sdo_ = Transfer::idle;
            return;
        }
        if (sdo_ == Transfer::block_download) return block_download_segment(f);  // every frame is a segment
        switch (cmd >> 5) {
            case 0: return download_segment(cmd, std::span(d).subspan(1));
            case 1: return initiate_download(cmd, index, sub, std::span(d).subspan(4));
            case 2: return initiate_upload(index, sub);
            case 3: return upload_segment(cmd);
            case 4:  // the client aborts: no answer
                ++counters_.client_aborts;
                sdo_ = Transfer::idle;
                return;
            case 5: return block_upload(cmd, index, sub, f);
            case 6: return block_download(cmd, index, sub, std::span(d).subspan(1));
            default: return abort(index, sub, sdo_abort::command);
        }
    }

    /// 1001h, 1017h, 1200h; `found` false: an object of the dictionary.
    std::uint32_t read_own(std::uint16_t index, std::uint8_t sub, std::span<std::byte> v, std::size_t& n, bool& found) const noexcept {
        using ec::od_detail::put8, ec::od_detail::put16, ec::od_detail::put32;
        found = slave_object(index);
        if (!found) return 0;
        if (index == 0x1200) {
            if (sub > 2) return sdo_abort::no_subindex;
            if (sub == 0) return put8(v, 0, 2), n = 1, 0;
            return put32(v, 0, (sub == 1 ? cob::sdo_rx : cob::sdo_tx) + config_.node_id), n = 4, 0;
        }
        if (sub != 0) return sdo_abort::no_subindex;
        if (index == 0x1001) return put8(v, 0, error_register_), n = 1, 0;
        return put16(v, 0, heartbeat_ms_), n = 2, 0;  // 1017h
    }

    /// The value of index:sub into `v`, its length into `n`; 0 or the abort code.
    std::uint32_t read_object(std::uint16_t index, std::uint8_t sub, std::span<std::byte> v, std::size_t& n) noexcept {
        bool own = false;
        if (const std::uint32_t code = read_own(index, sub, v, n, own); own) return code;
        const ec::OdObject* o = find(index);
        if (o == nullptr) return sdo_abort::no_object;
        const ec::OdEntry* e = o->entry(sub);
        if (e == nullptr) return sdo_abort::no_subindex;
        if (!ec::may_read(e->access, access_state())) {
            return (e->access & ec::access::read) == 0 ? sdo_abort::write_only : sdo_abort::device_state;
        }
        if (ec::entry_bytes(*e) > v.size()) return sdo_abort::out_of_memory;
        n = ec::read_entry(*e, v, map_);
        return n == 0 ? sdo_abort::general : 0;
    }

    /// Can index:sub take `size` bytes (`size_known` false: any)? 0 or the abort code. `need`: its length.
    std::uint32_t check_write(std::uint16_t index, std::uint8_t sub, std::size_t size, bool size_known, std::size_t& need) const noexcept {
        if (slave_object(index)) {
            if (index == 0x1200 && sub > 2) return sdo_abort::no_subindex;
            if (index != 0x1200 && sub != 0) return sdo_abort::no_subindex;
            if (index != 0x1017) return sdo_abort::read_only;
            need = 2;
        } else {
            const ec::OdObject* o = find(index);
            if (o == nullptr) return sdo_abort::no_object;
            const ec::OdEntry* e = o->entry(sub);
            if (e == nullptr) return sdo_abort::no_subindex;
            if (!ec::may_write(e->access, access_state())) {
                return (e->access & ec::access::write) == 0 ? sdo_abort::read_only : sdo_abort::device_state;
            }
            if (e->source != ec::Source::holding) return sdo_abort::read_only;
            need = ec::entry_bytes(*e);
        }
        if (size_known && size > need) return sdo_abort::too_long;
        if (size_known && size < need) return sdo_abort::too_short;
        return 0;
    }

    std::uint32_t write_object(std::uint16_t index, std::uint8_t sub, std::span<const std::byte> d) noexcept {
        if (index == 0x1017) {
            const std::uint16_t ms = ec::od_detail::u16(d, 0);
            if (heartbeat_ms_ == 0 && ms != 0) last_heartbeat_ms_ = sdo_last_ms_;  // counts from this write
            heartbeat_ms_ = ms;
            return 0;
        }
        return ec::write_entry(*find(index)->entry(sub), d, map_);
    }

    void initiate_download(std::uint8_t cmd, std::uint16_t index, std::uint8_t sub, std::span<const std::byte> data) noexcept {
        sdo_ = Transfer::idle;  // a new initiate ends any transfer in progress
        const bool expedited = (cmd & 0x02) != 0, size_known = (cmd & 0x01) != 0;
        std::size_t size = 0;
        if (expedited) {
            size = size_known ? 4 - ((cmd >> 2) & 3) : 4;
        } else if (size_known) {
            size = ec::od_detail::u32(data, 0);
        }
        std::size_t need = 0;  // without a size: the entry's length (expedited: up to the 4 bytes sent)
        if (const std::uint32_t code = check_write(index, sub, size, size_known, need); code != 0) return abort(index, sub, code);
        if (expedited) {
            if (need > 4) return abort(index, sub, sdo_abort::too_short);
            if (const std::uint32_t code = write_object(index, sub, data.first(4)); code != 0) return abort(index, sub, code);
            ++counters_.downloads;
            return sdo_response(0x60, index, sub);
        }
        if (need > SegmentBytes) return abort(index, sub, sdo_abort::out_of_memory);
        sdo_ = Transfer::download;
        index_ = index, sub_ = sub, size_ = need, pos_ = 0, toggle_ = 0;
        sdo_response(0x60, index, sub);
    }

    void download_segment(std::uint8_t cmd, std::span<const std::byte> data) noexcept {
        if (sdo_ != Transfer::download) return abort(index_, sub_, sdo_abort::command);
        const std::uint8_t t = (cmd >> 4) & 1;
        if (t != toggle_) return abort(index_, sub_, sdo_abort::toggle);
        const std::size_t n = 7 - ((cmd >> 1) & 7);
        if (pos_ + n > buf_.size()) return abort(index_, sub_, sdo_abort::out_of_memory);
        std::copy_n(data.begin(), n, buf_.begin() + static_cast<std::ptrdiff_t>(pos_));
        pos_ += n;
        toggle_ ^= 1;
        if ((cmd & 0x01) == 0) {  // more segments follow
            Frame f{.id = static_cast<std::uint16_t>(cob::sdo_tx + config_.node_id), .length = 8,
                    .data = {static_cast<std::uint8_t>(0x20 | (t << 4))}};
            return send(f);
        }
        if (pos_ != size_) return abort(index_, sub_, pos_ > size_ ? sdo_abort::too_long : sdo_abort::too_short);
        if (const std::uint32_t code = write_object(index_, sub_, std::span(buf_).first(pos_)); code != 0) return abort(index_, sub_, code);
        ++counters_.downloads;
        sdo_ = Transfer::idle;
        send(Frame{.id = static_cast<std::uint16_t>(cob::sdo_tx + config_.node_id), .length = 8,
                   .data = {static_cast<std::uint8_t>(0x20 | (t << 4))}});
    }

    void initiate_upload(std::uint16_t index, std::uint8_t sub) noexcept {
        sdo_ = Transfer::idle;
        std::size_t n = 0;
        if (const std::uint32_t code = read_object(index, sub, buf_, n); code != 0) return abort(index, sub, code);
        if (n <= 4) {
            ++counters_.uploads;
            return sdo_response(static_cast<std::uint8_t>(0x43 | ((4 - n) << 2)), index, sub, std::span(buf_).first(n));
        }
        std::array<std::byte, 4> size{};
        ec::od_detail::put32(size, 0, static_cast<std::uint32_t>(n));
        sdo_ = Transfer::upload;
        index_ = index, sub_ = sub, size_ = n, pos_ = 0, toggle_ = 0;
        sdo_response(0x41, index, sub, size);
    }

    void upload_segment(std::uint8_t cmd) noexcept {
        if (sdo_ != Transfer::upload) return abort(index_, sub_, sdo_abort::command);
        const std::uint8_t t = (cmd >> 4) & 1;
        if (t != toggle_) return abort(index_, sub_, sdo_abort::toggle);
        const std::size_t n = std::min<std::size_t>(7, size_ - pos_);
        const bool last = pos_ + n == size_;
        Frame f{.id = static_cast<std::uint16_t>(cob::sdo_tx + config_.node_id), .length = 8,
                .data = {static_cast<std::uint8_t>((t << 4) | ((7 - n) << 1) | (last ? 1 : 0))}};
        for (std::size_t i = 0; i < n; ++i) f.data[1 + i] = std::to_integer<std::uint8_t>(buf_[pos_ + i]);
        pos_ += n;
        toggle_ ^= 1;
        if (last) {
            ++counters_.uploads;
            sdo_ = Transfer::idle;
        }
        send(f);
    }

    // ---- SDO block download ---------------------------------------------------------------------------
    void block_download(std::uint8_t cmd, std::uint16_t index, std::uint8_t sub, std::span<const std::byte> d) noexcept {
        if ((cmd & 0x01) == 0) {  // initiate: cc (bit 2), s (bit 1), the size in bytes 4..7
            sdo_ = Transfer::idle;
            const bool size_known = (cmd & 0x02) != 0;
            const std::size_t size = size_known ? ec::od_detail::u32(d, 3) : 0;
            std::size_t need = 0;
            if (const std::uint32_t code = check_write(index, sub, size, size_known, need); code != 0) return abort(index, sub, code);
            if (need > SegmentBytes) return abort(index, sub, sdo_abort::out_of_memory);
            sdo_ = Transfer::block_download;
            index_ = index, sub_ = sub, size_ = need, pos_ = 0, seq_ = 0, block_ = max_block;
            crc_ = (cmd & 0x04) != 0;
            std::array<std::byte, 4> b{std::byte{block_}};
            return sdo_response(0xA4, index, sub, b);  // scs 5, sc: the server checks the CRC
        }
        // end: n (bits 4..2) bytes of the last segment carried no data, the CRC in bytes 1..2
        if (sdo_ != Transfer::block_download_end) return abort(index_, sub_, sdo_abort::command);
        const std::size_t unused = (cmd >> 2) & 7;
        if (unused > pos_) return abort(index_, sub_, sdo_abort::too_short);
        pos_ -= unused;
        if (pos_ != size_) return abort(index_, sub_, pos_ > size_ ? sdo_abort::too_long : sdo_abort::too_short);
        if (crc_ && crc16(std::span(buf_).first(pos_)) != ec::od_detail::u16(d, 0)) return abort(index_, sub_, sdo_abort::crc);
        if (const std::uint32_t code = write_object(index_, sub_, std::span(buf_).first(pos_)); code != 0) return abort(index_, sub_, code);
        ++counters_.downloads;
        sdo_ = Transfer::idle;
        send(Frame{.id = static_cast<std::uint16_t>(cob::sdo_tx + config_.node_id), .length = 8, .data = {0xA1}});
    }

    /// One segment of a sub-block: byte 0 the last flag (bit 7) and the sequence number 1..127.
    void block_download_segment(const Frame& f) noexcept {
        const std::uint8_t seq = f.data[0] & 0x7F;
        const bool last = (f.data[0] & 0x80) != 0;
        if (seq == seq_ + 1) {  // in order; after a lost one, the rest of the sub-block is ignored
            const std::size_t at = pos_ + 7 * std::size_t{seq_};
            // the value ends inside the buffer: a segment beyond it, or a full one that is not the last, is too much
            if (at >= buf_.size() || (!last && at + 7 > buf_.size())) return abort(index_, sub_, sdo_abort::out_of_memory);
            for (std::size_t i = 0; i < 7 && at + i < buf_.size(); ++i) buf_[at + i] = std::byte(f.data[1 + i]);
            seq_ = seq;
        }
        const bool complete = last && seq == seq_;
        if (seq != block_ && !last) return;  // the sub-block goes on; it ends with its last number or the last flag
        // acknowledge: the last segment received in order, the next sub-block's size
        pos_ += 7 * seq_;
        if (complete) {
            sdo_ = Transfer::block_download_end;
        } else if (pos_ > size_) {
            return abort(index_, sub_, sdo_abort::too_long);
        }
        Frame a{.id = static_cast<std::uint16_t>(cob::sdo_tx + config_.node_id), .length = 8, .data = {0xA2, seq_, block_}};
        seq_ = 0;
        send(a);
    }

    // ---- SDO block upload -----------------------------------------------------------------------------
    void block_upload(std::uint8_t cmd, std::uint16_t index, std::uint8_t sub, const Frame& f) noexcept {
        switch (cmd & 0x03) {
            case 0: {  // initiate: cc (bit 2), byte 4 the sub-block size, byte 5 the protocol switch threshold
                sdo_ = Transfer::idle;
                const std::uint8_t blksize = f.data[4], pst = f.data[5];
                if (blksize == 0 || blksize > 127) return abort(index, sub, sdo_abort::block_size);
                std::size_t n = 0;
                if (const std::uint32_t code = read_object(index, sub, buf_, n); code != 0) return abort(index, sub, code);
                if (pst != 0 && n <= pst) return initiate_upload(index, sub);  // switch: expedited or segmented
                std::array<std::byte, 4> size{};
                ec::od_detail::put32(size, 0, static_cast<std::uint32_t>(n));
                sdo_ = Transfer::block_upload_start;
                index_ = index, sub_ = sub, size_ = n, pos_ = 0, seq_ = 0, block_ = blksize;
                crc_ = (cmd & 0x04) != 0;
                return sdo_response(0xC6, index, sub, size);  // scs 6, sc, s: the size indicated
            }
            case 3:  // start
                if (sdo_ != Transfer::block_upload_start) return abort(index_, sub_, sdo_abort::command);
                sdo_ = Transfer::block_upload_sending;
                return;
            case 2: {  // acknowledge: byte 1 the last segment received, byte 2 the next sub-block's size
                if (sdo_ != Transfer::block_upload_ack) return abort(index_, sub_, sdo_abort::command);
                const std::uint8_t ack = f.data[1], blksize = f.data[2];
                if (ack > seq_) return abort(index_, sub_, sdo_abort::sequence);
                if (blksize == 0 || blksize > 127) return abort(index_, sub_, sdo_abort::block_size);
                pos_ = std::min(size_, pos_ + 7 * std::size_t{ack});
                seq_ = 0, block_ = blksize;
                if (pos_ < size_ || (size_ == 0 && ack == 0)) {  // more, or the lost segments again
                    sdo_ = Transfer::block_upload_sending;
                    return;
                }
                sdo_ = Transfer::block_upload_end;
                const std::size_t unused = (7 - size_ % 7) % 7;
                std::array<std::byte, 4> c{};
                ec::od_detail::put16(c, 0, crc_ ? crc16(std::span(buf_).first(size_)) : 0);
                Frame e{.id = static_cast<std::uint16_t>(cob::sdo_tx + config_.node_id), .length = 8,
                        .data = {static_cast<std::uint8_t>(0xC1 | (unused << 2)), std::to_integer<std::uint8_t>(c[0]),
                                 std::to_integer<std::uint8_t>(c[1])}};
                return send(e);
            }
            default:  // end response
                if (sdo_ != Transfer::block_upload_end) return abort(index_, sub_, sdo_abort::command);
                ++counters_.uploads;
                sdo_ = Transfer::idle;
                return;
        }
    }

    /// The next segment of the sub-block being sent (from pop()).
    void block_upload_segment() noexcept {
        const std::size_t at = pos_ + 7 * std::size_t{seq_};
        const std::size_t n = at < size_ ? std::min<std::size_t>(7, size_ - at) : 0;
        const bool last = at + n >= size_;
        ++seq_;
        Frame f{.id = static_cast<std::uint16_t>(cob::sdo_tx + config_.node_id), .length = 8,
                .data = {static_cast<std::uint8_t>((last ? 0x80 : 0) | seq_)}};
        for (std::size_t i = 0; i < n; ++i) f.data[1 + i] = std::to_integer<std::uint8_t>(buf_[at + i]);
        if (last || seq_ == block_) sdo_ = Transfer::block_upload_ack;
        send(f);
    }

    std::span<const ec::OdObject> od_;
    modbus::RegisterMap& map_;
    SlaveConfig config_;
    NmtState state_ = NmtState::initializing;
    std::uint16_t heartbeat_ms_ = 0;
    std::uint32_t last_heartbeat_ms_ = 0;
    std::uint8_t error_register_ = 0;
    Counters counters_{};

    Transfer sdo_ = Transfer::idle;
    std::uint16_t index_ = 0;
    std::uint8_t sub_ = 0, toggle_ = 0;
    std::uint8_t seq_ = 0, block_ = 0;  ///< block transfer: the last sequence number, the sub-block size
    bool crc_ = false;                  ///< block transfer: the client checks/sends the CRC
    std::size_t size_ = 0, pos_ = 0;
    std::uint32_t sdo_last_ms_ = 0;
    std::array<std::byte, SegmentBytes> buf_{};

    std::array<Frame, TxDepth> tx_{};
    std::size_t tx_head_ = 0, tx_count_ = 0;
};

}  // namespace rtos::canopen
