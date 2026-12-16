// SPDX-License-Identifier: MIT
//
// System plugin (manager.hpp): what the device is and what its flash holds - firmware, chip, memory,
// the flash layout with the state of every update slot - and restart and firmware confirmation.
// The rto5s successor of espidf-component-webmanager's 'systeminfo' namespace. The uploads
// themselves are HTTPS POSTs (update_upload.hpp), not WebSocket messages.
//
//   rtos::web::SystemPlugin<Port, decltype(fw), decltype(pkg)> system{port, layout, &fw, &pkg, clock};
//
// Port (concept SystemPort) is the application's: the facts of the build and the chip, uptime,
// wall clock, temperature, and the restart. The layout is a constant table of the flash regions
// (Region); firmware and package slots get their state, content and sequence from the slots
// (rtos::update::FirmwareSlots / PackageSlots; void for a device without them).
//
// RequestRestart is not answered: the device restarts restart_delay_ms later (the WebSocket's
// close tells the page). RequestConfirmFirmware confirms the running firmware after an update
// (otherwise the boot stage goes back to the other slot at the next start).
#pragma once

#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <type_traits>

#include "rtos/update/slots.hpp"
#include "rtos/web/manager.hpp"

namespace rtos::web {

/// A region of the flash layout (systeminfo.PartitionInfo.Type).
enum class RegionKind : std::uint8_t { boot = 0, firmware_slot = 1, package_slot = 2, boot_record = 3, data = 4, file_system = 5 };

struct Region {
    std::string_view label;
    RegionKind kind = RegionKind::data;
    std::uint8_t slot = 0;  ///< firmware and package slots: 0 (A) or 1 (B)
    std::uint32_t offset = 0;
    std::uint32_t size = 0;
};

using Mac = std::array<std::uint8_t, 6>;

/// What does not change while the firmware runs.
struct SystemFacts {
    std::string_view firmware_name;
    std::string_view firmware_version;
    std::string_view firmware_date;
    update::CompatId compat{};  ///< what packages must match
    bool packages = false;      ///< the device takes packages (compat is meaningful)
    std::string_view chip_model;
    std::uint16_t chip_revision = 0;
    std::uint8_t chip_cores = 1;
    std::uint32_t cpu_hz = 0;
    std::uint32_t flash_size = 0;
    std::uint32_t ram_size = 0;
    std::uint32_t ram_used = 0;  ///< the image's static data (no heap at run time)
    std::uint32_t psram_size = 0;
    std::uint32_t psram_used = 0;
    Mac mac_wifi_sta{};
    Mac mac_wifi_ap{};
    Mac mac_eth{};
};

template <class P>
concept SystemPort = requires(P& p, const P& cp) {
    { cp.facts() } noexcept -> std::convertible_to<const SystemFacts&>;
    { cp.uptime_s() } noexcept -> std::convertible_to<std::int64_t>;
    { cp.epoch_s() } noexcept -> std::convertible_to<std::int64_t>;  ///< 0: no wall clock
    { cp.temperature_c() } noexcept -> std::convertible_to<float>;
    { p.restart() } noexcept;
};

namespace detail {
/// "2026-12-15" from Unix seconds (days to civil date, Howard Hinnant's algorithm).
inline void format_date(std::array<char, 11>& out, std::uint64_t unix_s) noexcept {
    const std::int64_t z = static_cast<std::int64_t>(unix_s / 86400) + 719468;
    const std::int64_t era = z / 146097;
    const std::int64_t doe = z - era * 146097;
    const std::int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const std::int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const std::int64_t mp = (5 * doy + 2) / 153;
    const std::int64_t d = doy - (153 * mp + 2) / 5 + 1;
    const std::int64_t m = mp < 10 ? mp + 3 : mp - 9;
    const std::int64_t y = yoe + era * 400 + (m <= 2);
    const auto put = [&](std::size_t at, std::int64_t v, int digits) {
        for (int i = digits - 1; i >= 0; --i, v /= 10) {
            out[at + static_cast<std::size_t>(i)] = static_cast<char>('0' + v % 10);
        }
    };
    put(0, y, 4);
    out[4] = '-';
    put(5, m, 2);
    out[7] = '-';
    put(8, d, 2);
    out[10] = '\0';
}
}  // namespace detail

template <SystemPort Port, class Fw = void, class Pkg = void>
class SystemPlugin {
    static constexpr bool has_fw = !std::is_void_v<Fw>;
    static constexpr bool has_pkg = !std::is_void_v<Pkg>;
    using FwSlots = std::conditional_t<has_fw, Fw, int>;
    using PkgSlots = std::conditional_t<has_pkg, Pkg, int>;

public:
    using Clock = std::uint32_t (*)() noexcept;
    static constexpr std::uint32_t restart_delay_ms = 500;
    static constexpr std::size_t max_regions = 10;

    SystemPlugin(Port& port, std::span<const Region> layout, FwSlots* firmware, PkgSlots* packages, Clock clock) noexcept
        : port_(port), layout_(layout.first(std::min(layout.size(), max_regions))), fw_(firmware), pkg_(packages),
          clock_(clock) {}
    SystemPlugin(const SystemPlugin&) = delete;
    SystemPlugin& operator=(const SystemPlugin&) = delete;

    // ---- Plugin ------------------------------------------------------------------------------
    bool on_message(Context&, WsProtocol::Responder& reply, std::span<const std::uint8_t>) noexcept {
        namespace si = WsProtocol::systeminfo;
        const auto& h = reply.Request();
        if (h.namespaceId != si::NAMESPACE_ID) {
            return false;
        }
        switch (h.messageTypeId) {
            case si::RequestSystemData::TYPE_ID: send_system_data(reply); return true;
            case si::RequestRestart::TYPE_ID: restart_at_ = at(clock_() + restart_delay_ms); return true;
            case si::RequestConfirmFirmware::TYPE_ID: {
                bool ok = false;
                if constexpr (has_fw) {
                    ok = fw_ != nullptr && fw_->confirm();
                }
                reply.Send(si::ResponseConfirmFirmware::Encode, si::ResponseConfirmFirmware::Payload{.success = ok});
                return true;
            }
            default: break;
        }
        reply.Error(WsProtocol::ErrorCode::UnknownMessage, "unknown systeminfo message");
        return true;
    }

    // ---- NetService ----------------------------------------------------------------------------
    void service() noexcept {
        if (restart_at_ != 0 && static_cast<std::int32_t>(clock_() - restart_at_) >= 0) {
            restart_at_ = 0;
            port_.restart();
        }
    }
    [[nodiscard]] std::uint32_t next_deadline() const noexcept { return restart_at_; }

    /// Restart later (after an upload's answer is out, for example).
    void restart_later() noexcept { restart_at_ = at(clock_() + restart_delay_ms); }
    [[nodiscard]] bool restart_pending() const noexcept { return restart_at_ != 0; }

private:
    static constexpr std::uint32_t at(std::uint32_t t) noexcept { return t == 0 ? 1 : t; }

    struct Strings {
        std::array<char, 32> name{};
        std::array<char, 32> version{};
        std::array<char, 24> date{};
    };

    /// One region with the state of its slot.
    std::size_t append_region(const Region& r, std::span<std::uint8_t> out, std::size_t pos) noexcept {
        namespace si = WsProtocol::systeminfo;
        std::array<char, 17> label{};
        Strings s;
        si::SlotState state = si::SlotState::Empty;
        bool running = false;
        std::uint32_t sequence = 0;
        if (r.kind == RegionKind::firmware_slot) {
            if constexpr (has_fw) {
                if (fw_ != nullptr) {
                    state = static_cast<si::SlotState>(fw_->state(r.slot));
                    running = fw_->running() == r.slot;
                    if (const auto d = fw_->descriptor(r.slot)) {
                        copy_string(s.name, update::text(d->info.product));
                        copy_string(s.version, update::text(d->info.version));
                        copy_string(s.date, update::text(d->info.date));
                    } else if (running) {  // flashed by cable: no descriptor
                        const SystemFacts& f = port_.facts();
                        copy_string(s.name, f.firmware_name);
                        copy_string(s.version, f.firmware_version);
                        copy_string(s.date, f.firmware_date);
                    }
                    if (const auto rec = fw_->record(); rec && rec->slot == r.slot) {
                        sequence = rec->sequence;
                    }
                }
            }
        } else if (r.kind == RegionKind::package_slot) {
            if constexpr (has_pkg) {
                if (pkg_ != nullptr) {
                    state = static_cast<si::SlotState>(pkg_->state(r.slot));
                    running = pkg_->active() == r.slot;
                    if (const auto h = pkg_->header(r.slot)) {
                        copy_string(s.name, update::text(h->table.header.label));
                        std::array<char, 11> date{};
                        detail::format_date(date, h->table.header.created_unix);
                        copy_string(s.date, std::string_view(date.data(), 10));
                        sequence = h->sequence;
                    }
                }
            }
        } else {
            state = si::SlotState::Valid;
        }
        const si::PartitionInfo::Payload p{.label = copy_string(label, r.label),
                                           .type = static_cast<std::uint8_t>(r.kind),
                                           .subtype = r.slot,
                                           .offset = r.offset,
                                           .size = r.size,
                                           .state = state,
                                           .running = running,
                                           .appName = s.name.data(),
                                           .appVersion = s.version.data(),
                                           .appDate = s.date.data(),
                                           .sequence = sequence};
        return si::AppendResponseSystemDataPartitionsPartitionInfoElement(p, out.data(), pos, out.size());
    }

    void send_system_data(WsProtocol::Responder& reply) noexcept {
        namespace si = WsProtocol::systeminfo;
        const SystemFacts& f = port_.facts();
        // 10 regions of at most 2 + 17 + 2 + 8 + 2 + 32 + 32 + 24 + 4 bytes
        std::array<std::uint8_t, max_regions * 123> regions{};
        std::size_t pos = 0, count = 0;
        for (const Region& r : layout_) {
            const std::size_t next = append_region(r, regions, pos);
            if (next == 0) {
                break;
            }
            pos = next;
            ++count;
        }
        std::array<char, 65> compat{};
        if (f.packages) {
            constexpr std::string_view hex = "0123456789abcdef";
            for (std::size_t i = 0; i < f.compat.size(); ++i) {
                compat[2 * i] = hex[f.compat[i] >> 4];
                compat[2 * i + 1] = hex[f.compat[i] & 0xF];
            }
        }
        bool pending = false;
        if constexpr (has_fw) {
            pending = fw_ != nullptr && fw_->pending_verify();
        }
        const auto mac = [](const Mac& m) {
            si::Mac6 out{};
            std::copy(m.begin(), m.end(), out.v);
            return out;
        };
        std::array<char, 32> name{}, version{}, chip{};
        std::array<char, 24> date{};
        const si::ResponseSystemData::Payload p{.secondsEpoch = port_.epoch_s(),
                                                .secondsUptime = port_.uptime_s(),
                                                .firmwareName = copy_string(name, f.firmware_name),
                                                .firmwareVersion = copy_string(version, f.firmware_version),
                                                .firmwareDate = copy_string(date, f.firmware_date),
                                                .compatId = compat.data(),
                                                .chipModel = copy_string(chip, f.chip_model),
                                                .chipRevision = f.chip_revision,
                                                .chipCores = f.chip_cores,
                                                .cpuHz = f.cpu_hz,
                                                .chipTemperature = port_.temperature_c(),
                                                .macAddressWifiSta = mac(f.mac_wifi_sta),
                                                .macAddressWifiSoftap = mac(f.mac_wifi_ap),
                                                .macAddressEth = mac(f.mac_eth),
                                                .flashSize = f.flash_size,
                                                .internalRamSize = f.ram_size,
                                                .internalRamUsed = f.ram_used,
                                                .psramSize = f.psram_size,
                                                .psramUsed = f.psram_used,
                                                .firmwarePendingVerify = pending,
                                                .partitionsData = regions.data(),
                                                .partitionsCount = count,
                                                .partitionsDataSize = pos};
        reply.Send(si::ResponseSystemData::Encode, p);
    }

    Port& port_;
    std::span<const Region> layout_;
    FwSlots* fw_;
    PkgSlots* pkg_;
    Clock clock_;
    std::uint32_t restart_at_ = 0;
};

}  // namespace rtos::web
