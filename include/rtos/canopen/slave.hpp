// SPDX-License-Identifier: EUPL-1.2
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
//   PDO              RPDOs and TPDOs from generated defaults (pdo.hpp), configurable over SDO: COB-ID
//                    (1400h/1800h:01; the mapping changes only while the PDO is not valid), transmission
//                    type 0 (on SYNC when changed), 1..240 (every n-th SYNC), 254/255 (on change with the
//                    inhibit time 1800h:03, and when the event timer 1800h:05 runs out); a TPDO goes out at
//                    once on entering OPERATIONAL. RPDOs are taken in OPERATIONAL only, written into the map
//                    entry by entry when their bytes changed (as EtherCAT does), synchronous ones too at
//                    once (as MatPerfekt's virtual node); a short RPDO is an EMCY 8210h. Leaving OPERATIONAL
//                    puts every mapped output to 0.
//                    RAM: the defaults stay in flash (PdoTables); a PDO is 12 bytes, a remapped one takes
//                    one of MapSlots mapping slots (32 bytes) until the next reset.
//   SYNC             1005h (consumer only), 1006h stored
//   EMCY             emergency()/emergency_reset(): 080h + node (1014h), 1001h, history 1003h (newest first)
//   heartbeat        consumer 1016h: a monitored node silent for its time (counted from its first heartbeat)
//   consumer         is EMCY 8130h, the outputs to 0, then 1029h:01 (0 PRE-OPERATIONAL, 1 stay, 2 STOPPED)
//   store/restore    1010h:01 "save" keeps the communication parameters for the resets (Event::store_parameters:
//                    the application may persist comm_params()), 1011h:01 "load" drops them
//   own objects      1001h, 1003h, 1005h, 1006h, 1010h, 1011h, 1014h, 1016h, 1017h, 1029h, 1200h,
//                    1400h-1BFFh; everything else comes from the dictionary
//
// Access: an entry's PRE-OP bits apply in PRE-OPERATIONAL, its OP bits in OPERATIONAL (ec::may_read/
// may_write with 2 and 8). The dictionary is the CANopen one: the application area 2000h-9FFFh as for
// EtherCAT, the communication area from canopen::standard_objects() (no 1C00h-1C13h).
//
//   rtos::canopen::Slave<16, 256, 23, 58> slave{od, bank, {.node_id = 0x20, .heartbeat_ms = 1000}, pdos};
//   slave.boot(now_ms);
//   on a frame:         slave.receive(frame, now_ms);   // an Event: NMT state changed, resets, store
//   periodically:       slave.tick(now_ms);              // heartbeat, TPDOs, consumers, SDO timeout
//   to the driver:      Frame f; while (slave.pop(f)) can.send(...);   // block upload: pop() makes the
//                                                                       // next segment when the queue is empty
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

#include "rtos/canopen/pdo.hpp"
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
    store_parameters,     ///< 1010h:01 "save": comm_params() to persist
    restore_defaults,     ///< 1011h:01 "load": the persisted parameters to drop
};

/// Emergency error codes (CiA 301 table 21) the slave sends itself.
namespace emcy {
inline constexpr std::uint16_t reset = 0x0000, heartbeat = 0x8130, pdo_length = 0x8210;
}

struct Counters {
    std::uint32_t nmt_commands = 0, uploads = 0, downloads = 0, aborts = 0, client_aborts = 0, ignored = 0;
    std::uint32_t tx_overflows = 0;  ///< frames dropped: the transmit queue was full
    std::uint32_t tpdos = 0, rpdos = 0, syncs = 0, emergencies = 0;
    std::uint32_t output_writes = 0, output_refused = 0;  ///< RPDO entries written into the map / refused by it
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
[[nodiscard]] constexpr bool slave_object(std::uint16_t index) noexcept {
    switch (index) {
        case 0x1001: case 0x1003: case 0x1005: case 0x1006: case 0x1010: case 0x1011:
        case 0x1014: case 0x1016: case 0x1017: case 0x1029: case 0x1200: return true;
        default: return index >= 0x1400 && index < 0x1C00;  // PDO communication and mapping parameters
    }
}

/// SDO abort codes of the PDO mapping (CiA 301 7.2.4.3.17).
namespace pdo_abort {
inline constexpr std::uint32_t not_mappable = 0x0604'0041, too_long = 0x0604'0042, incompatible = 0x0604'0043;
}

/// The communication parameters that the resets restore (1005h-1029h, the PDOs), compact: a PDO is 12
/// bytes; its mapping stays in the flash table (PdoTables) until a master changes an entry, then it
/// moves into one of `MapSlots` mapping slots.
template <std::size_t Rpdos, std::size_t Tpdos, std::size_t Consumers, std::size_t MapSlots>
struct CommParams {
    static constexpr std::uint8_t in_flash = 0xFF;  ///< Pdo::slot: the mapping of the PDO's default
    struct Pdo {
        std::uint32_t cob = cob_invalid;
        std::uint16_t inhibit_100us = 0, event_ms = 0;
        std::uint8_t transmission = transmission::event_manufacturer;
        std::uint8_t count = 0;
        std::uint8_t slot = in_flash;  ///< the mapping: a slot, or in_flash
    };
    std::uint16_t heartbeat_ms = 0;
    std::uint32_t sync_cob = 0x80, cycle_us = 0, emcy_cob = 0;
    std::array<std::uint32_t, Consumers> consumers{};  ///< node << 16 | time in ms
    std::uint8_t error_behavior = 0;
    std::array<Pdo, Rpdos> rpdo{};
    std::array<Pdo, Tpdos> tpdo{};
    std::array<std::array<std::uint32_t, 8>, MapSlots> slots{};  ///< changed mappings
};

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

/// `Rpdos`, `Tpdos`: the PDOs of the tables (exactly); `MapSlots`: how many PDOs a master may remap
/// (one more: abort 06040042).
template <std::size_t TxDepth = 8, std::size_t SegmentBytes = 256, std::size_t Rpdos = 4, std::size_t Tpdos = 4, std::size_t MapSlots = 8>
class Slave {
public:
    static constexpr std::size_t error_history = 8, heartbeat_consumers = 4;  ///< 1003h, 1016h entries
    using Params = CommParams<Rpdos, Tpdos, heartbeat_consumers, MapSlots>;
    static_assert(MapSlots < Params::in_flash);

    /// `pdos`: the PDO defaults (valid_pdos(); in flash, they must outlive the slave).
    Slave(std::span<const ec::OdObject> od, modbus::RegisterMap& map, SlaveConfig config, PdoTables pdos = {}) noexcept
        : od_(od), map_(map), config_(config), pdos_(pdos) {
        contract_assert(config.node_id >= 1 && config.node_id <= 127);
        contract_assert(pdos.rpdo.size() <= Rpdos && pdos.tpdo.size() <= Tpdos);
        rpdo_count_ = pdos.rpdo.size(), tpdo_count_ = pdos.tpdo.size();
        load_defaults();
    }

    /// SDO transfers, NMT commands and emergencies; PDOs, SYNC and heartbeats never (trace.hpp).
    void set_trace(const trace::Sink& sink) noexcept { trace_ = sink; }

    /// Power-on: the boot-up message, then PRE-OPERATIONAL.
    void boot(std::uint32_t now_ms) noexcept {
        if (saved_) {
            comm_ = stored_;
        } else {
            load_defaults();
        }
        sdo_ = Transfer::idle;
        consumers_ = {};
        state_ = NmtState::pre_operational;
        send(Frame{.id = static_cast<std::uint16_t>(cob::heartbeat + config_.node_id), .length = 1, .data = {0x00}});
        last_heartbeat_ms_ = now_ms;
    }

    /// One received frame (anything not addressed to this node is ignored).
    Event receive(const Frame& f, std::uint32_t now_ms) noexcept {
        now_ms_ = now_ms;
        if (f.id == cob::nmt) return nmt_command(f, now_ms);
        if (f.id > cob::heartbeat && f.id <= cob::heartbeat + 127) {
            consumer_heartbeat(static_cast<std::uint8_t>(f.id - cob::heartbeat), now_ms);
            return Event::none;
        }
        if (state_ != NmtState::pre_operational && state_ != NmtState::operational) {
            ++counters_.ignored;  // STOPPED: no SDO, PDO, SYNC
            return Event::none;
        }
        if (f.id == cob::sdo_rx + config_.node_id) {
            event_ = Event::none;
            sdo_request(f, now_ms);
            return event_;
        }
        if (f.id == (comm_.sync_cob & 0x7FF)) {
            sync(now_ms);
            return Event::none;
        }
        if (state_ == NmtState::operational) rpdo(f);
        return Event::none;
    }

    /// The heartbeat when due, event-driven TPDOs, the heartbeat consumers, the SDO timeout.
    void tick(std::uint32_t now_ms) noexcept {
        now_ms_ = now_ms;
        if (state_ == NmtState::initializing) return;
        if (comm_.heartbeat_ms != 0 && now_ms - last_heartbeat_ms_ >= comm_.heartbeat_ms) heartbeat(now_ms);
        if (state_ == NmtState::operational) event_tpdos(now_ms);
        check_consumers(now_ms);
        if (sdo_ != Transfer::idle && now_ms - sdo_last_ms_ >= config_.sdo_timeout_ms) abort(index_, sub_, sdo_abort::timeout);
    }

    /// An emergency: `bits` into 1001h (and bit 0), the code into 1003h, EMCY 080h + node (not in STOPPED;
    /// 1014h bit 31: off). `info`: the manufacturer-specific bytes.
    void emergency(std::uint16_t code, std::uint8_t bits = 0, std::array<std::uint8_t, 5> info = {}) noexcept {
        error_register_ |= static_cast<std::uint8_t>(bits | 0x01);
        std::copy_backward(history_.begin(), history_.end() - 1, history_.end());
        history_[0] = code;
        history_count_ = static_cast<std::uint8_t>(std::min<std::size_t>(history_count_ + 1u, error_history));
        send_emcy(code, info);
    }
    /// `bits` out of 1001h; when no error is left (only bit 0), EMCY 0000h "error reset".
    void emergency_reset(std::uint8_t bits) noexcept {
        error_register_ &= static_cast<std::uint8_t>(~bits);
        if ((error_register_ & 0xFE) == 0 && error_register_ != 0) {
            error_register_ = 0;
            send_emcy(emcy::reset, {});
        }
    }

    /// The communication parameters (to persist after Event::store_parameters), and back after power-on.
    [[nodiscard]] const Params& comm_params() const noexcept { return comm_; }
    void load_comm_params(const Params& p) noexcept { stored_ = p, saved_ = true, comm_ = p; }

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
    [[nodiscard]] std::uint16_t heartbeat_ms() const noexcept { return comm_.heartbeat_ms; }
    [[nodiscard]] std::size_t rpdo_count() const noexcept { return rpdo_count_; }
    [[nodiscard]] std::size_t tpdo_count() const noexcept { return tpdo_count_; }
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
        if (comm_.heartbeat_ms == 0) return;  // the producer is off (1017h = 0)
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
        trace_(ec::sdo_abort_operation(index, sub, code, ec::entry_name(find(index), sub)));
        counters_.last_abort = code, counters_.last_abort_index = index, counters_.last_abort_subindex = sub;
        std::array<std::byte, 4> c{};
        ec::od_detail::put32(c, 0, code);
        sdo_response(0x80, index, sub, c);
        sdo_ = Transfer::idle;
    }

    // ---- NMT ------------------------------------------------------------------------------------------
    /// A state change: leaving OPERATIONAL puts the outputs to 0, entering it sends every TPDO once.
    bool enter(NmtState s) noexcept {
        if (s == state_) return false;
        if (state_ == NmtState::operational) zero_outputs();
        state_ = s;
        if (s == NmtState::stopped) sdo_ = Transfer::idle;
        if (s == NmtState::operational) {
            for (auto& r : rpdo_rt_) r.fresh = true;
            for (auto& t : tpdo_rt_) t = {};
        }
        return true;
    }

    void trace_nmt(std::uint8_t command) const noexcept {
        trace_({.code = trace::nmt, .object = command, .status = static_cast<std::uint32_t>(state_)});
    }

    Event nmt_command(const Frame& f, std::uint32_t now_ms) noexcept {
        if (f.length < 2 || (f.data[1] != 0 && f.data[1] != config_.node_id)) return Event::none;
        ++counters_.nmt_commands;
        bool changed = false;
        switch (f.data[0]) {
            case nmt::start: changed = enter(NmtState::operational); break;
            case nmt::stop: changed = enter(NmtState::stopped); break;
            case nmt::enter_pre_operational: changed = enter(NmtState::pre_operational); break;
            case nmt::reset_node:
                trace_nmt(f.data[0]);
                enter(NmtState::initializing);
                error_register_ = 0, history_count_ = 0, history_ = {};
                boot(now_ms);
                return Event::reset_node;
            case nmt::reset_communication:
                trace_nmt(f.data[0]);
                enter(NmtState::initializing);
                boot(now_ms);
                return Event::reset_communication;
            default: return Event::none;
        }
        trace_nmt(f.data[0]);
        if (!changed) return Event::none;
        heartbeat(now_ms);  // the master learns the new state at once
        if (state_ == NmtState::operational) event_tpdos(now_ms);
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
            trace::Operation op = ec::sdo_abort_operation(index, sub, ec::od_detail::u32(d, 4), ec::entry_name(find(index), sub));
            op.detail = "client";
            trace_(op);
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

    // ---- own objects ----------------------------------------------------------------------------------
    /// One entry of an own object: its value (up to 4 bytes), its length, writable; or the abort code.
    struct Own {
        std::uint32_t abort = 0, value = 0;
        std::uint8_t bytes = 0;
        bool writable = false;
    };
    static constexpr Own ro(std::uint32_t v, std::uint8_t n) noexcept { return {.value = v, .bytes = n}; }
    static constexpr Own rw(std::uint32_t v, std::uint8_t n) noexcept { return {.value = v, .bytes = n, .writable = true}; }
    static constexpr Own fail(std::uint32_t code) noexcept { return {.abort = code}; }

    /// The PDO parameters of 1400h-1BFFh (nullptr: no such PDO); `tx` a TPDO, `mapping` its mapping object.
    const typename Params::Pdo* pdo_of(std::uint16_t index, bool& tx, bool& mapping) const noexcept {
        const std::uint16_t base = index & 0xFE00;  // 1400h, 1600h, 1800h, 1A00h
        const std::size_t n = index & 0x01FF;
        tx = base >= 0x1800, mapping = base == 0x1600 || base == 0x1A00;
        if (n >= (tx ? tpdo_count_ : rpdo_count_)) return nullptr;
        return tx ? &comm_.tpdo[n] : &comm_.rpdo[n];
    }

    /// Mapped entry `i` of RPDO/TPDO `n`: its slot, or the default in flash.
    std::uint32_t map_entry(bool tx, std::size_t n, std::size_t i) const noexcept {
        const auto& p = tx ? comm_.tpdo[n] : comm_.rpdo[n];
        if (p.slot != Params::in_flash) return comm_.slots[p.slot][i];
        return pdos_.entry(tx ? pdos_.tpdo[n] : pdos_.rpdo[n], i);
    }

    /// The defaults into comm_ (in place: no Params on the stack).
    void load_defaults() noexcept {
        comm_.heartbeat_ms = config_.heartbeat_ms;
        comm_.sync_cob = 0x80, comm_.cycle_us = 0, comm_.emcy_cob = cob::emcy + config_.node_id;
        comm_.consumers = {}, comm_.error_behavior = 0;
        const auto take = [&](const PdoDefault& d, typename Params::Pdo& p) {
            p = {.cob = d.cob_id(config_.node_id), .inhibit_100us = d.inhibit_100us, .event_ms = d.event_ms,
                 .transmission = d.transmission, .count = d.count, .slot = Params::in_flash};
        };
        for (std::size_t i = 0; i < rpdo_count_; ++i) take(pdos_.rpdo[i], comm_.rpdo[i]);
        for (std::size_t i = 0; i < tpdo_count_; ++i) take(pdos_.tpdo[i], comm_.tpdo[i]);
    }

    Own own(std::uint16_t index, std::uint8_t sub) const noexcept {
        const auto var = [&](Own o) { return sub == 0 ? o : fail(sdo_abort::no_subindex); };
        switch (index) {
            case 0x1001: return var(ro(error_register_, 1));
            case 0x1003:
                if (sub == 0) return rw(history_count_, 1);
                return sub <= error_history ? ro(sub <= history_count_ ? history_[sub - 1] : 0, 4) : fail(sdo_abort::no_subindex);
            case 0x1005: return var(rw(comm_.sync_cob, 4));
            case 0x1006: return var(rw(comm_.cycle_us, 4));
            case 0x1010:
            case 0x1011: return sub == 0 ? ro(1, 1) : sub == 1 ? rw(1, 4) : fail(sdo_abort::no_subindex);
            case 0x1014: return var(rw(comm_.emcy_cob, 4));
            case 0x1016:
                if (sub == 0) return ro(heartbeat_consumers, 1);
                return sub <= heartbeat_consumers ? rw(comm_.consumers[sub - 1], 4) : fail(sdo_abort::no_subindex);
            case 0x1017: return var(rw(comm_.heartbeat_ms, 2));
            case 0x1029: return sub == 0 ? ro(1, 1) : sub == 1 ? rw(comm_.error_behavior, 1) : fail(sdo_abort::no_subindex);
            case 0x1200:
                if (sub == 0) return ro(2, 1);
                return sub <= 2 ? ro((sub == 1 ? cob::sdo_rx : cob::sdo_tx) + config_.node_id, 4) : fail(sdo_abort::no_subindex);
            default: break;
        }
        bool tx = false, mapping = false;
        const auto* p = pdo_of(index, tx, mapping);
        if (p == nullptr) return fail(sdo_abort::no_object);
        if (mapping) {
            if (sub == 0) return rw(p->count, 1);
            return sub <= 8 ? rw(map_entry(tx, index & 0x1FF, sub - 1u), 4) : fail(sdo_abort::no_subindex);
        }
        switch (sub) {
            case 0: return ro(tx ? 5 : 2, 1);
            case 1: return rw(p->cob, 4);
            case 2: return rw(p->transmission, 1);
            case 3: return tx ? rw(p->inhibit_100us, 2) : fail(sdo_abort::no_subindex);
            case 4: return tx ? rw(0, 1) : fail(sdo_abort::no_subindex);  // reserved
            case 5: return tx ? rw(p->event_ms, 2) : fail(sdo_abort::no_subindex);
            default: return fail(sdo_abort::no_subindex);
        }
    }

    /// A mapping slot no PDO uses (in_flash: none).
    std::uint8_t free_slot() const noexcept {
        for (std::size_t s = 0; s < MapSlots; ++s) {
            const auto uses = [&](const auto& p) { return p.slot == s; };
            if (std::ranges::none_of(comm_.rpdo, uses) && std::ranges::none_of(comm_.tpdo, uses)) return static_cast<std::uint8_t>(s);
        }
        return Params::in_flash;
    }

    /// May `c` be a PDO's COB-ID (11 bit, none of the restricted ones of CiA 301 table 61)?
    static constexpr bool usable_cob(std::uint32_t c) noexcept {
        const std::uint32_t id = c & 0x7FF;
        if ((c & 0x2000'0000) != 0) return false;  // 29 bit: not supported
        return !(id <= 0x7F || (id >= 0x101 && id <= 0x180) || (id >= 0x581 && id <= 0x5FF) || (id >= 0x601 && id <= 0x67F) ||
                 (id >= 0x6E0 && id <= 0x6FF) || id >= 0x701);
    }

    /// The bits of a mappable entry (0: not mappable in this direction).
    std::uint32_t mappable_bits(std::uint32_t m, bool tx) const noexcept {
        const auto index = static_cast<std::uint16_t>(m >> 16);
        const auto sub = static_cast<std::uint8_t>(m >> 8);
        if (index == 0x1001 && sub == 0) return tx ? 8 : 0;
        const ec::OdObject* o = find(index);
        const ec::OdEntry* e = o != nullptr ? o->entry(sub) : nullptr;
        if (e == nullptr || (e->access & (tx ? ec::access::txpdo : ec::access::rxpdo)) == 0) return 0;
        return 8 * static_cast<std::uint32_t>(ec::entry_bytes(*e));
    }

    std::uint32_t write_own(std::uint16_t index, std::uint8_t sub, std::uint32_t v) noexcept {
        switch (index) {
            case 0x1003:
                if (v != 0) return sdo_abort::value_range;
                history_count_ = 0, history_ = {};
                return 0;
            case 0x1005:
                if ((v & 0x6000'0000) != 0) return sdo_abort::value_range;  // producer, 29 bit: not supported
                comm_.sync_cob = v;
                return 0;
            case 0x1006: comm_.cycle_us = v; return 0;
            case 0x1010:
                if (v != 0x6576'6173) return sdo_abort::not_stored;  // "save"
                stored_ = comm_, saved_ = true, event_ = Event::store_parameters;
                return 0;
            case 0x1011:
                if (v != 0x6461'6F6C) return sdo_abort::not_stored;  // "load": the defaults after the next reset
                saved_ = false, event_ = Event::restore_defaults;
                return 0;
            case 0x1014:
                if ((v & 0x2000'0000) != 0) return sdo_abort::value_range;
                comm_.emcy_cob = v;
                return 0;
            case 0x1016: {
                const std::uint32_t node = (v >> 16) & 0xFF;
                if (node > 127) return sdo_abort::value_range;
                for (std::size_t i = 0; i < heartbeat_consumers; ++i) {
                    const std::uint32_t c = comm_.consumers[i];
                    if (i + 1 != sub && node != 0 && (v & 0xFFFF) != 0 && ((c >> 16) & 0xFF) == node && (c & 0xFFFF) != 0) {
                        return pdo_abort::incompatible;  // one node, two times
                    }
                }
                comm_.consumers[sub - 1] = v;
                consumers_[sub - 1] = {};
                return 0;
            }
            case 0x1017:
                if (comm_.heartbeat_ms == 0 && v != 0) last_heartbeat_ms_ = now_ms_;  // counts from this write
                comm_.heartbeat_ms = static_cast<std::uint16_t>(v);
                return 0;
            case 0x1029:
                if (v > 2) return sdo_abort::value_range;
                comm_.error_behavior = static_cast<std::uint8_t>(v);
                return 0;
            default: break;
        }
        bool tx = false, mapping = false;
        auto* p = const_cast<typename Params::Pdo*>(pdo_of(index, tx, mapping));  // own() checked it exists
        const std::size_t n = index & 0x1FF;
        const bool valid = (p->cob & cob_invalid) == 0;
        if (mapping) {
            if (sub == 0) {
                if (v > 8) return pdo_abort::too_long;
                std::uint32_t bits = 0;
                for (std::size_t i = 0; i < v; ++i) {
                    const std::uint32_t m = map_entry(tx, n, i);
                    const std::uint32_t b = mappable_bits(m, tx);
                    if (b == 0 || b != (m & 0xFF)) return pdo_abort::not_mappable;
                    bits += b;
                }
                if (bits > 64) return pdo_abort::too_long;
                p->count = static_cast<std::uint8_t>(v);
                return 0;
            }
            if (valid) return sdo_abort::unsupported_access;  // the mapping changes only while the PDO is not valid
            const std::uint32_t b = mappable_bits(v, tx);
            if (v != 0 && (b == 0 || b != (v & 0xFF))) return pdo_abort::not_mappable;
            if (map_entry(tx, n, sub - 1u) == v) return 0;
            if (p->slot == Params::in_flash) {  // the first change: the mapping moves into a free slot
                const std::uint8_t s = free_slot();
                if (s == Params::in_flash) return pdo_abort::too_long;
                for (std::size_t i = 0; i < 8; ++i) comm_.slots[s][i] = map_entry(tx, n, i);
                p->slot = s;
            }
            comm_.slots[p->slot][sub - 1] = v;
            return 0;
        }
        switch (sub) {
            case 1: {
                const bool now_valid = (v & cob_invalid) == 0;
                if (now_valid && valid && (v & 0x7FF) != (p->cob & 0x7FF)) return sdo_abort::value_range;  // the ID changes while not valid
                if (now_valid && !usable_cob(v)) return sdo_abort::value_range;
                p->cob = v;
                if (tx) tpdo_rt_[index & 0x1FF] = {};
                else rpdo_rt_[index & 0x1FF].fresh = true;
                return 0;
            }
            case 2:
                if (v > 240 && v < 254) return sdo_abort::value_range;  // RTR-only types: not supported
                p->transmission = static_cast<std::uint8_t>(v);
                return 0;
            case 3:
                if (valid) return sdo_abort::unsupported_access;
                p->inhibit_100us = static_cast<std::uint16_t>(v);
                return 0;
            case 4: return 0;
            default: p->event_ms = static_cast<std::uint16_t>(v); return 0;
        }
    }

    /// The value of index:sub into `v`, its length into `n`; 0 or the abort code.
    std::uint32_t read_object(std::uint16_t index, std::uint8_t sub, std::span<std::byte> v, std::size_t& n) noexcept {
        if (slave_object(index)) {
            const Own o = own(index, sub);
            if (o.abort != 0) return o.abort;
            ec::od_detail::put32(v, 0, o.value);
            n = o.bytes;
            return 0;
        }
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
            const Own o = own(index, sub);
            if (o.abort != 0) return o.abort;
            if (!o.writable) return sdo_abort::read_only;
            need = o.bytes;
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
        if (slave_object(index)) {
            const std::size_t n = own(index, sub).bytes;
            std::uint32_t v = 0;
            for (std::size_t i = 0; i < n && i < d.size(); ++i) v |= std::to_integer<std::uint32_t>(d[i]) << (8 * i);
            return write_own(index, sub, v);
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
            trace_(ec::sdo_operation(trace::download, index, sub, data.first(need), ec::entry_name(find(index), sub)));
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
        trace_(ec::sdo_operation(trace::download, index_, sub_, std::span(buf_).first(size_), ec::entry_name(find(index_), sub_)));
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
            trace_(ec::sdo_operation(trace::upload, index, sub, std::span(buf_).first(n), ec::entry_name(find(index), sub)));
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
            trace_(ec::sdo_operation(trace::upload, index_, sub_, std::span(buf_).first(size_), ec::entry_name(find(index_), sub_)));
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
        trace_(ec::sdo_operation(trace::download, index_, sub_, std::span(buf_).first(size_), ec::entry_name(find(index_), sub_)));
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
                trace_(ec::sdo_operation(trace::upload, index_, sub_, std::span(buf_).first(size_), ec::entry_name(find(index_), sub_)));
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

    // ---- PDO ------------------------------------------------------------------------------------------
    struct RpdoRuntime {
        std::array<std::uint8_t, 8> last{};
        bool fresh = true;  ///< the next RPDO writes every entry
    };
    struct TpdoRuntime {
        std::array<std::uint8_t, 8> last{};
        bool sent = false;  ///< `last` holds what went out
        std::uint32_t last_ms = 0;
        std::uint8_t syncs = 0;
    };

    /// The mapped bytes of a TPDO; their number.
    std::size_t pack(std::size_t n, std::array<std::uint8_t, 8>& out) noexcept {
        std::size_t pos = 0;
        for (std::size_t i = 0; i < comm_.tpdo[n].count; ++i) {
            const std::uint32_t m = map_entry(true, n, i);
            const std::size_t bytes = (m & 0xFF) / 8;
            if (pos + bytes > out.size()) break;
            std::array<std::byte, 8> v{};
            const auto index = static_cast<std::uint16_t>(m >> 16);
            const auto sub = static_cast<std::uint8_t>(m >> 8);
            if (index == 0x1001 && sub == 0) {
                v[0] = std::byte{error_register_};
            } else if (const ec::OdObject* o = find(index); o != nullptr) {
                if (const ec::OdEntry* e = o->entry(sub); e != nullptr) (void)ec::read_entry(*e, v, map_);
            }
            for (std::size_t k = 0; k < bytes; ++k) out[pos + k] = std::to_integer<std::uint8_t>(v[k]);
            pos += bytes;
        }
        return pos;
    }

    void send_tpdo(std::size_t n, const std::array<std::uint8_t, 8>& data, std::size_t len, std::uint32_t now_ms) noexcept {
        auto& rt = tpdo_rt_[n];
        rt.last = data, rt.sent = true, rt.last_ms = now_ms;
        ++counters_.tpdos;
        send(Frame{.id = static_cast<std::uint16_t>(comm_.tpdo[n].cob & 0x7FF), .length = static_cast<std::uint8_t>(len), .data = data});
    }

    /// Event-driven TPDOs (254/255): on a change once the inhibit time is over, or when the event timer runs out.
    void event_tpdos(std::uint32_t now_ms) noexcept {
        for (std::size_t n = 0; n < tpdo_count_; ++n) {
            const auto& p = comm_.tpdo[n];
            if ((p.cob & cob_invalid) != 0 || p.transmission < transmission::event_manufacturer) continue;
            auto& rt = tpdo_rt_[n];
            std::array<std::uint8_t, 8> data{};
            const std::size_t len = pack(n, data);
            const std::uint32_t since = now_ms - rt.last_ms;
            const bool changed = !rt.sent || data != rt.last;
            const bool inhibit_over = !rt.sent || since * 10 >= p.inhibit_100us;
            const bool timer = rt.sent && p.event_ms != 0 && since >= p.event_ms;
            if ((changed && inhibit_over) || timer) send_tpdo(n, data, len, now_ms);
        }
    }

    /// SYNC: synchronous TPDOs (0: when changed, 1..240: every n-th SYNC).
    void sync(std::uint32_t now_ms) noexcept {
        ++counters_.syncs;
        if (state_ != NmtState::operational) return;
        for (std::size_t n = 0; n < tpdo_count_; ++n) {
            const auto& p = comm_.tpdo[n];
            if ((p.cob & cob_invalid) != 0 || p.transmission > 240) continue;
            auto& rt = tpdo_rt_[n];
            std::array<std::uint8_t, 8> data{};
            const std::size_t len = pack(n, data);
            if (p.transmission == 0) {
                if (!rt.sent || data != rt.last) send_tpdo(n, data, len, now_ms);
            } else if (++rt.syncs >= p.transmission) {
                rt.syncs = 0;
                send_tpdo(n, data, len, now_ms);
            }
        }
    }

    /// An RPDO (OPERATIONAL): each entry whose bytes changed into the map; too short: EMCY 8210h.
    void rpdo(const Frame& f) noexcept {
        for (std::size_t n = 0; n < rpdo_count_; ++n) {
            const auto& p = comm_.rpdo[n];
            if ((p.cob & cob_invalid) != 0 || (p.cob & 0x7FF) != f.id) continue;
            std::size_t need = 0;
            for (std::size_t i = 0; i < p.count; ++i) need += (map_entry(false, n, i) & 0xFF) / 8;
            if (f.length < need) return emergency(emcy::pdo_length);
            ++counters_.rpdos;
            auto& rt = rpdo_rt_[n];
            std::size_t pos = 0;
            for (std::size_t i = 0; i < p.count; ++i) {
                const std::uint32_t m = map_entry(false, n, i);
                const std::size_t bytes = (m & 0xFF) / 8;
                const bool same = !rt.fresh && std::equal(f.data.begin() + pos, f.data.begin() + pos + bytes, rt.last.begin() + pos);
                if (!same) write_mapped(m, std::span(f.data).subspan(pos, bytes));
                pos += bytes;
            }
            rt.last = f.data, rt.fresh = false;
            return;
        }
    }

    void write_mapped(std::uint32_t m, std::span<const std::uint8_t> bytes) noexcept {
        const ec::OdObject* o = find(static_cast<std::uint16_t>(m >> 16));
        const ec::OdEntry* e = o != nullptr ? o->entry(static_cast<std::uint8_t>(m >> 8)) : nullptr;
        if (e == nullptr) return;
        std::array<std::byte, 8> d{};
        for (std::size_t i = 0; i < bytes.size() && i < d.size(); ++i) d[i] = std::byte{bytes[i]};
        ++(ec::write_entry(*e, std::span(d).first(bytes.size()), map_) == 0 ? counters_.output_writes : counters_.output_refused);
    }

    /// The safe state: every entry of the valid RPDOs to 0.
    void zero_outputs() noexcept {
        static constexpr std::array<std::uint8_t, 8> zero{};
        for (std::size_t n = 0; n < rpdo_count_; ++n) {
            const auto& p = comm_.rpdo[n];
            if ((p.cob & cob_invalid) != 0) continue;
            for (std::size_t i = 0; i < p.count; ++i) {
                const std::uint32_t m = map_entry(false, n, i);
                write_mapped(m, std::span(zero).first(std::min<std::size_t>(8, (m & 0xFF) / 8)));
            }
            rpdo_rt_[n].fresh = true;
        }
    }

    // ---- EMCY and heartbeat consumer ------------------------------------------------------------------
    void send_emcy(std::uint16_t code, const std::array<std::uint8_t, 5>& info) noexcept {
        if (state_ == NmtState::stopped || state_ == NmtState::initializing || (comm_.emcy_cob & cob_invalid) != 0) return;
        ++counters_.emergencies;
        trace_({.code = trace::emergency, .error = code != emcy::reset, .status = code});
        send(Frame{.id = static_cast<std::uint16_t>(comm_.emcy_cob & 0x7FF), .length = 8,
                   .data = {static_cast<std::uint8_t>(code), static_cast<std::uint8_t>(code >> 8), error_register_, info[0], info[1],
                            info[2], info[3], info[4]}});
    }

    struct ConsumerRuntime {
        bool active = false, failed = false;
        std::uint32_t last_ms = 0;
    };

    void consumer_heartbeat(std::uint8_t node, std::uint32_t now_ms) noexcept {
        bool recovered = false;
        for (std::size_t i = 0; i < heartbeat_consumers; ++i) {
            const std::uint32_t c = comm_.consumers[i];
            if (((c >> 16) & 0xFF) != node || (c & 0xFFFF) == 0) continue;
            recovered = recovered || consumers_[i].failed;
            consumers_[i] = {.active = true, .failed = false, .last_ms = now_ms};
        }
        if (recovered && std::ranges::none_of(consumers_, &ConsumerRuntime::failed)) emergency_reset(0x10);
    }

    /// A monitored node silent too long: EMCY 8130h (its node in byte 3), the outputs to 0, then 1029h:01.
    void check_consumers(std::uint32_t now_ms) noexcept {
        for (std::size_t i = 0; i < heartbeat_consumers; ++i) {
            const std::uint32_t c = comm_.consumers[i];
            auto& rt = consumers_[i];
            if (!rt.active || rt.failed || (c & 0xFFFF) == 0 || now_ms - rt.last_ms < (c & 0xFFFF)) continue;
            rt.failed = true;
            emergency(emcy::heartbeat, 0x10, {static_cast<std::uint8_t>(c >> 16)});
            if (state_ == NmtState::operational) zero_outputs();
            if (comm_.error_behavior == 0 && state_ == NmtState::operational) {
                enter(NmtState::pre_operational), heartbeat(now_ms);
            } else if (comm_.error_behavior == 2 && state_ != NmtState::stopped) {
                enter(NmtState::stopped), heartbeat(now_ms);
            }
        }
    }

    std::span<const ec::OdObject> od_;
    modbus::RegisterMap& map_;
    SlaveConfig config_;
    NmtState state_ = NmtState::initializing;
    std::uint32_t last_heartbeat_ms_ = 0, now_ms_ = 0;
    std::uint8_t error_register_ = 0;
    Event event_ = Event::none;  ///< what an SDO write did (store, restore)

    PdoTables pdos_{};
    Params stored_{}, comm_{};
    bool saved_ = false;  ///< 1010h "save" (or load_comm_params()): the resets take stored_
    std::size_t rpdo_count_ = 0, tpdo_count_ = 0;
    std::array<RpdoRuntime, Rpdos> rpdo_rt_{};
    std::array<TpdoRuntime, Tpdos> tpdo_rt_{};
    std::array<ConsumerRuntime, heartbeat_consumers> consumers_{};
    std::array<std::uint32_t, error_history> history_{};
    std::uint8_t history_count_ = 0;
    Counters counters_{};
    trace::Sink trace_{};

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
