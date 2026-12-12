/*
 * STM32G4 basic timer (TIM6/TIM7), ADC1/ADC2 (ADC12), DMA1/DMA2 and DMAMUX1: the chain that
 * samples two analog inputs at a timer's rate into a memory ring (rto5s stm32g4/adc_dual.hpp)
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Reference: ST RM0440 (STM32G4), registers and bits from the STM32G431 SVD (v1.8) and ST's
 * stm32g431xx.h, trigger and request numbers from stm32g4xx_ll_adc.h / stm32g4xx_ll_dmamux.h.
 * Must behave like the Renode models STM32H5_TIM.cs (TRGO), STM32G4_ADC12.cs, STM32F1_DMA.cs and
 * STM32H7_DMAMUX.cs.
 */

#ifndef HW_MISC_STM32G4_DAQ_H
#define HW_MISC_STM32G4_DAQ_H

#include "hw/core/sysbus.h"
#include "qemu/timer.h"
#include "qom/object.h"

/* ---- TIM6/TIM7: basic timer with update interrupt and trigger output ---------------- */

#define TYPE_STM32G4_BASIC_TIMER "stm32g4-basic-timer"
OBJECT_DECLARE_SIMPLE_TYPE(Stm32g4BasicTimerState, STM32G4_BASIC_TIMER)

struct Stm32g4BasicTimerState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    QEMUTimer *timer;
    qemu_irq irq;    /* update interrupt */
    qemu_irq trgo;   /* trigger output (named GPIO "trgo") */

    uint32_t cr1, cr2, dier, sr, psc, arr;
    uint32_t psc_active, arr_active;
    /* Counter: cnt_start at period_ns, counting kernel clock / (psc_active + 1) */
    uint32_t cnt_start;
    int64_t period_ns;
    /* Exact deadlines: base_ns plus clocks kernel clocks */
    int64_t base_ns;
    uint64_t clocks;
    uint64_t updates;

    uint64_t freq_hz;  /* property "freq": the timer kernel clock */
};

/* ---- ADC1 + ADC2 + ADC12_COMMON ---------------------------------------------------------- */

#define TYPE_STM32G4_ADC12 "stm32g4-adc12"
OBJECT_DECLARE_SIMPLE_TYPE(Stm32g4Adc12State, STM32G4_ADC12)

#define STM32G4_ADC_CHANNELS 19
#define STM32G4_ADC_TRIGGERS 32   /* EXTSEL 0..31: trigger input n */

typedef struct Stm32g4Adc {
    uint32_t isr, ier, cr, cfgr, dr;
    uint32_t regs[64];            /* the other registers (offset / 4) keep what is written */
    uint32_t input[STM32G4_ADC_CHANNELS];
    uint64_t conversions;
} Stm32g4Adc;

struct Stm32g4Adc12State {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    qemu_irq irq;
    qemu_irq dma[2];   /* DMA requests of ADC1 and ADC2 (sysbus IRQs 1, 2) */
    QEMUBH *dma_bh;    /* requests made inside a register write (software start) */
    unsigned dma_pending[2];

    Stm32g4Adc adc[2];
    uint32_t ccr;
    uint32_t trigger_level;
};

/* ---- DMA1/DMA2: six channels -------------------------------------------------------------- */

#define TYPE_STM32G4_DMA "stm32g4-dma"
OBJECT_DECLARE_SIMPLE_TYPE(Stm32g4DmaState, STM32G4_DMA)

#define STM32G4_DMA_CHANNELS 6

typedef struct Stm32g4DmaChannel {
    uint32_t ccr, cndtr, cpar, cmar;
    uint32_t reload;           /* CNDTR as written before EN */
    uint32_t paddr, maddr;     /* current addresses */
    bool request;              /* level of the request input */
    uint64_t transfers;
} Stm32g4DmaChannel;

struct Stm32g4DmaState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    qemu_irq irq[STM32G4_DMA_CHANNELS];
    uint32_t isr;
    Stm32g4DmaChannel ch[STM32G4_DMA_CHANNELS];
};

/* ---- DMAMUX1: request router ------------------------------------------------------------ */

#define TYPE_STM32G4_DMAMUX "stm32g4-dmamux"
OBJECT_DECLARE_SIMPLE_TYPE(Stm32g4DmamuxState, STM32G4_DMAMUX)

#define STM32G4_DMAMUX_CHANNELS 12   /* 0-5: DMA1 channel 1-6, 6-11: DMA2 channel 1-6 */
#define STM32G4_DMAMUX_REQUESTS 128

struct Stm32g4DmamuxState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    qemu_irq out[STM32G4_DMAMUX_CHANNELS];   /* named GPIO "out" */
    uint32_t cxcr[STM32G4_DMAMUX_CHANNELS];
    bool level[STM32G4_DMAMUX_REQUESTS];
};

#endif /* HW_MISC_STM32G4_DAQ_H */
