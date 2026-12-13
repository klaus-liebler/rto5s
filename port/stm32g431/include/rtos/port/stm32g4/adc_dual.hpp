// SPDX-License-Identifier: EUPL-1.2
//
// STM32G431 ADC1 + ADC2 in dual regular simultaneous mode, paced by a hardware trigger, results
// by DMA (RM0440 chapter ADC, "Dual ADC modes", "Regular simultaneous mode", "DMA requests in
// dual ADC mode"; registers and bits: SVD STM32G431 v1.8 and ST's stm32g431xx.h - CCR.DUAL
// bits 4:0, DMACFG bit 13, MDMA bits 15:14, CDR at common + 0x0C; trigger and mode values: ST's
// stm32g4xx_ll_adc.h - LL_ADC_REG_TRIG_EXT_TIM6_TRGO = EXTSEL 13 with EXTEN = 01 (rising),
// LL_ADC_MULTI_DUAL_REG_SIMULT = DUAL 00110, LL_ADC_MULTI_REG_DMA_UNLMT_RES12_10B = MDMA 10 with
// DMACFG; the sequence of ST's HAL_ADCEx_MultiModeConfigChannel / HAL_ADCEx_MultiModeStart_DMA).
//
//   constexpr AdcDualConfig daq{.kernel_hz = clocks.sysclk_hz(), .cpu_hz = clocks.sysclk_hz(),
//                               .master_channel = 2, .slave_channel = 12};   // PA1, PB2
//   using Pair = AdcDual<daq>;
//   using Ring = DmaChannel<{.channel = 1, .request = DmaRequest::Adc1, .direction = DmaDirection::PeripheralToMemory,
//                            .memory_bytes = 4, .peripheral_bytes = 4, .circular = true}>;
//   Pair::init();                                    // power up, calibrate, dual mode, trigger
//   Ring::init(); Ring::start(Pair::data_address, ring.data(), ring.size());
//   Pair::start();                                   // converts both channels on every TIM6 TRGO
//   Tim6::enable_trigger_on_update(); Tim6::start();
//
// One trigger converts ADC1 (master) and ADC2 (slave) at the same instant; one DMA request on the
// master's channel (DMAMUX request ADC1) moves both results as one word from CDR: ADC1 in bits
// 11:0, ADC2 in bits 27:16. The DMA requests do not stop (MDMA "unlimited", DMACFG = 1): use a
// circular DMA channel. An unread pair is overwritten (OVRMOD = 1); the ring buffer, not the ADC,
// is where data can be lost, and the reader notices that from the DMA position.
//
// release() leaves dual mode again, so that the single-ADC driver (adc.hpp) can take the ADCs.
#pragma once

#include <cstdint>

#include "rtos/port/cortex_m/registers.hpp"
#include "rtos/port/stm32g4/adc.hpp"

namespace rtos::port::stm32g4 {

/// External trigger of the regular group of ADC1/ADC2 (ADC_CFGR.EXTSEL, stm32g4xx_ll_adc.h).
enum class AdcTrigger : std::uint8_t { Tim6Trgo = 13, Tim7Trgo = 30 };

struct AdcDualConfig {
    std::uint32_t kernel_hz;           ///< ADC kernel clock (SYSCLK, see adc.hpp)
    std::uint32_t cpu_hz;              ///< core clock (timeouts)
    std::uint8_t master_channel;       ///< ADC1 input ADC_INPn
    std::uint8_t slave_channel;        ///< ADC2 input ADC_INPn
    stm32::AdcSample sample = stm32::AdcSample::Cycles47_5;
    AdcTrigger trigger = AdcTrigger::Tim6Trgo;
    std::uint32_t max_adc_hz = 40'000'000;
};

namespace adc_dual_detail {
/// Sampling time in half ADC cycles (2.5 .. 640.5 cycles, ADC_SMPRx.SMPn).
inline constexpr std::uint32_t sample_half_cycles[8] = {5, 13, 25, 49, 95, 185, 495, 1281};
inline constexpr std::uint32_t conversion_half_cycles = 25;  // 12.5 cycles successive approximation, 12 bit
inline constexpr std::uint32_t ccr_dual_mask = 0x1Fu, ccr_delay_mask = 0xFu << 8, ccr_dmacfg = 1u << 13,
                               ccr_mdma_mask = 3u << 14;
inline constexpr std::uint32_t ccr_dual_reg_simult = 0b00110, ccr_mdma_12bit = 2u << 14;
inline constexpr std::uint32_t cfgr_extsel_pos = 5, cfgr_exten_pos = 10, cfgr_exten_mask = 3u << 10,
                               cfgr_extsel_mask = 0x1Fu << 5;
inline constexpr std::uint32_t exten_rising = 1;
inline constexpr std::uint32_t csr_ovr_mst = 1u << 4, csr_ovr_slv = 1u << 20;
inline constexpr std::uint32_t cr_aden = 1u << 0, cr_addis = 1u << 1, cr_adstart = 1u << 2, cr_adstp = 1u << 4,
                               cr_advregen = 1u << 28;
}  // namespace adc_dual_detail

/// Shortest trigger period of `c` in ADC clock cycles x 2: sampling plus conversion.
[[nodiscard]] constexpr std::uint32_t adc_dual_half_cycles(const AdcDualConfig& c) noexcept {
    return adc_dual_detail::sample_half_cycles[static_cast<unsigned>(c.sample)] +
           adc_dual_detail::conversion_half_cycles;
}

/// The single-ADC configuration of one half of the pair (the shared init: power, calibration).
[[nodiscard]] constexpr stm32::AdcConfig adc_dual_half(const AdcDualConfig& c, bool master) noexcept {
    return {.kernel_hz = c.kernel_hz, .cpu_hz = c.cpu_hz, .channel = master ? c.master_channel : c.slave_channel,
            .sample = c.sample, .resolution_bits = 12, .max_adc_hz = c.max_adc_hz};
}

/// Highest trigger rate of `c` (pairs per second): one trigger per sampling plus conversion time.
[[nodiscard]] constexpr std::uint32_t adc_dual_max_rate_hz(const AdcDualConfig& c) noexcept {
    return static_cast<std::uint32_t>(2ull * stm32::adc_clock_hz(adc_dual_half(c, true)) / adc_dual_half_cycles(c));
}

/// ADC_CCR with dual regular simultaneous mode and the 12-bit DMA format, unlimited requests.
[[nodiscard]] constexpr std::uint32_t adc_dual_ccr(std::uint32_t ccr) noexcept {
    using namespace adc_dual_detail;
    return (ccr & ~(ccr_dual_mask | ccr_delay_mask | ccr_dmacfg | ccr_mdma_mask)) | ccr_dual_reg_simult | ccr_dmacfg |
           ccr_mdma_12bit;
}

/// ADC1_CFGR with the hardware trigger `t` on the rising edge.
[[nodiscard]] constexpr std::uint32_t adc_dual_master_cfgr(std::uint32_t cfgr, AdcTrigger t) noexcept {
    using namespace adc_dual_detail;
    return (cfgr & ~(cfgr_exten_mask | cfgr_extsel_mask)) | (exten_rising << cfgr_exten_pos) |
           (static_cast<std::uint32_t>(t) << cfgr_extsel_pos);
}

template <AdcDualConfig Config>
class AdcDual {
    static constexpr stm32::AdcHw master_hw = adc_hw(AdcId::Adc1);
    static constexpr stm32::AdcHw slave_hw = adc_hw(AdcId::Adc2);
    static constexpr std::uint32_t cycles_per_us = Config.cpu_hz / 1'000'000;

public:
    using Master = Adc<AdcId::Adc1, adc_dual_half(Config, true)>;
    using Slave = Adc<AdcId::Adc2, adc_dual_half(Config, false)>;
    static constexpr std::uint32_t max_rate_hz = adc_dual_max_rate_hz(Config);
    /// ADC12_CDR: the DMA source, one word per pair (ADC1 bits 11:0, ADC2 bits 27:16).
    static constexpr std::uintptr_t data_address = master_hw.common + 0x0C;

    /// Both ADCs: power up, calibrate, dual simultaneous mode, ADC1 waits for the trigger. Not yet
    /// started (start()). False on a timeout.
    static bool init() noexcept {
        using namespace adc_dual_detail;
        stm32::rcc::select(master_hw.kernel_clock);
        stm32::rcc::enable(master_hw.gate);
        // DUAL may only change with both ADCs disabled (RM0440 ADC_CCR.DUAL)
        if (!disable<CR1>() || !disable<CR2>()) {
            return false;
        }
        CCR::write(adc_dual_ccr(CCR::read()));
        if (!Master::init() || !Slave::init()) {
            return false;
        }
        CFGR1::write(adc_dual_master_cfgr(CFGR1::read(), Config.trigger));
        clear_overrun();
        return true;
    }

    /// Convert on every trigger from now on (ADSTART on the master starts both).
    static void start() noexcept {
        using namespace adc_dual_detail;
        CR1::write(cr_advregen | cr_aden | cr_adstart);
    }

    /// No more conversions (ADSTP on the master stops both).
    static void stop() noexcept { Master::stop(); }

    /// An ADC result was overwritten before the DMA read it (ADC_CSR.OVR_MST/OVR_SLV); clears it.
    [[nodiscard]] static bool take_overrun() noexcept {
        using namespace adc_dual_detail;
        const bool ovr = (CSR::read() & (csr_ovr_mst | csr_ovr_slv)) != 0;
        clear_overrun();
        return ovr;
    }

    /// Stop, disable both ADCs and leave dual mode: the single-ADC driver can init them again.
    static void release() noexcept {
        using namespace adc_dual_detail;
        stop();
        (void)disable<CR1>();
        (void)disable<CR2>();
        CFGR1::write(CFGR1::read() & ~(cfgr_exten_mask | cfgr_extsel_mask));
        CCR::write(CCR::read() & ~(ccr_dual_mask | ccr_delay_mask | ccr_dmacfg | ccr_mdma_mask));
    }

private:
    /// ADSTP, then ADDIS; true when ADEN reads 0.
    template <class Cr>
    static bool disable() noexcept {
        using namespace adc_dual_detail;
        const std::uint32_t cr = Cr::read();
        if ((cr & cr_aden) == 0) {
            return true;
        }
        if ((cr & cr_adstart) != 0) {
            Cr::write(cr_advregen | cr_aden | cr_adstp);
            if (!wait([] { return (Cr::read() & cr_adstart) == 0; })) {
                return false;
            }
        }
        Cr::write(cr_advregen | cr_aden | cr_addis);
        return wait([] { return (Cr::read() & cr_aden) == 0; });
    }
    template <class Done>
    static bool wait(Done done) noexcept {
        const std::uint32_t start = cortex_m::CycleCounter::now();
        while (!done()) {
            if (cortex_m::CycleCounter::now() - start > 1'000 * cycles_per_us) {
                return false;
            }
        }
        return true;
    }
    // ISR flags are write-1-to-clear; ADC_CSR is read-only: clear OVR in both ISRs
    static void clear_overrun() noexcept {
        ISR1::write(1u << 4);
        ISR2::write(1u << 4);
    }

    using ISR1 = cortex_m::Reg<master_hw.base + 0x00>;
    using CR1 = cortex_m::Reg<master_hw.base + 0x08>;
    using CFGR1 = cortex_m::Reg<master_hw.base + 0x0C>;
    using ISR2 = cortex_m::Reg<slave_hw.base + 0x00>;
    using CR2 = cortex_m::Reg<slave_hw.base + 0x08>;
    using CSR = cortex_m::Reg<master_hw.common + 0x00>;
    using CCR = cortex_m::Reg<master_hw.common + 0x08>;
};

}  // namespace rtos::port::stm32g4
