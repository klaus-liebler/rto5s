/*
 * STM32G4 basic timer (TIM6/TIM7), ADC1/ADC2 (ADC12), DMA1/DMA2 and DMAMUX1
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Reference: ST RM0440, registers and bits from the STM32G431 SVD (v1.8) and ST's stm32g431xx.h;
 * the ADC trigger numbers (EXTSEL) from stm32g4xx_ll_adc.h, the DMA request numbers from
 * stm32g4xx_ll_dmamux.h. The same behaviour as the Renode models (emulation/renode):
 *
 * Basic timer (STM32H5_TIM.cs for what TIM6 has):
 *   - CNT counts kernel clock / (PSC + 1) from 0 to ARR, then an update event: CNT = 0, the
 *     preloaded PSC (and ARR with CR1.ARPE) become active, SR.UIF, interrupt with DIER.UIE,
 *     one-pulse mode (CR1.OPM) clears CEN, CR1.UDIS suppresses the update; EGR.UG re-initialises
 *     the counter with an update event (CR1.URS: without UIF)
 *   - trigger output TRGO (CR2.MMS = 010): a pulse with every update event
 *   - the deadlines are exact (counted in kernel clocks from the start), no drift
 *   Not modelled: DIER.UDE (logged), the other master modes, UIFREMAP, dithering.
 *
 * ADC12 (STM32G4_ADC12.cs):
 *   - per ADC: CR ADVREGEN, DEEPPWD, ADCAL (ends at once), ADEN (ISR.ADRDY), ADDIS, ADSTART, ADSTP;
 *     software start (CFGR.EXTEN = 0): ADSTART converts SQR1.SQ1 once (EOC, EOS; ADSTART clears),
 *     CFGR.CONT keeps ADSTART and DR reads the latest input; hardware start (EXTEN != 0): with
 *     ADSTART a rising edge on trigger input CFGR.EXTSEL converts once
 *   - dual regular simultaneous mode (CCR.DUAL = 00110): ADC1's start and trigger convert both; with
 *     CCR.MDMA != 0 each pair is one DMA request of ADC1, CDR = ADC2 DR << 16 | ADC1 DR; without
 *     dual mode CFGR.DMAEN requests per ADC
 *   - EOC still set at a conversion: OVR; OVRMOD = 0 keeps the old result
 *   - ISR write 1 to clear, IRQ = ISR & IER of either ADC, CSR mirrors both ISRs
 *   - inputs: ADC1 channel c reads 1000 + c, ADC2 channel c 2000 + c (12 bit)
 *   Not modelled: conversion time, sequences, injected channels, oversampling, offsets, watchdogs,
 *   the other dual modes, resolutions other than 12 bit.
 *
 * DMA (STM32F1_DMA.cs: the same channel IP):
 *   - ISR (GIF, TCIF, HTIF, TEIF per channel), IFCR (write 1 to clear; CGIFx clears all four), per
 *     channel CCR, CNDTR, CPAR, CMAR at 0x08 + 0x14 (n - 1)
 *   - a rising edge on request input n (1..6) moves one data item for channel n if enabled:
 *     source width read, destination width written (zero-extended or truncated), the incrementing
 *     addresses advance, CNDTR - 1; half: HTIF; 0: TCIF and - CIRC - CNDTR and the addresses
 *     reload, else the channel stays enabled and idle
 *   - MEM2MEM: the whole block when the channel is enabled; a bus error: TEIF, EN cleared
 *   - channel interrupt n = flags & enables
 *
 * DMAMUX (STM32H7_DMAMUX.cs): CxCR.DMAREQ_ID connects request input n to output channel x, which
 * follows the request's level. Not modelled: synchronization, event generation, request generators.
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/main-loop.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "migration/vmstate.h"
#include "system/address-spaces.h"
#include "system/dma.h"
#include "hw/misc/stm32g4_daq.h"

/* ======================================================================================== */
/* Basic timer                                                                               */
/* ======================================================================================== */

#define TIM_CR1   0x00
#define TIM_CR2   0x04
#define TIM_DIER  0x0C
#define TIM_SR    0x10
#define TIM_EGR   0x14
#define TIM_CNT   0x24
#define TIM_PSC   0x28
#define TIM_ARR   0x2C

#define CR1_CEN  (1u << 0)
#define CR1_UDIS (1u << 1)
#define CR1_URS  (1u << 2)
#define CR1_OPM  (1u << 3)
#define CR1_ARPE (1u << 7)
#define CR2_MMS_MASK   (7u << 4)
#define CR2_MMS_UPDATE (2u << 4)
#define DIER_UIE (1u << 0)
#define DIER_UDE (1u << 8)
#define SR_UIF   (1u << 0)
#define EGR_UG   (1u << 0)

static int64_t tim_now(void)
{
    return qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
}

static bool tim_running(Stm32g4BasicTimerState *s)
{
    return (s->cr1 & CR1_CEN) != 0;
}

/* Kernel clocks since period_ns (the counter's value cnt_start at that time) */
static uint32_t tim_cnt(Stm32g4BasicTimerState *s)
{
    if (!tim_running(s)) {
        return s->cnt_start;
    }
    uint64_t clocks = muldiv64(tim_now() - s->period_ns, s->freq_hz, NANOSECONDS_PER_SECOND);
    uint64_t cnt = s->cnt_start + clocks / (s->psc_active + 1);
    return cnt > s->arr_active ? s->arr_active : (uint32_t)cnt;
}

static void tim_update_irq(Stm32g4BasicTimerState *s)
{
    qemu_set_irq(s->irq, (s->sr & SR_UIF) && (s->dier & DIER_UIE));
}

/* Arm the QEMU timer for the next update: CNT passes ARR */
static void tim_schedule(Stm32g4BasicTimerState *s)
{
    if (!tim_running(s)) {
        timer_del(s->timer);
        return;
    }
    uint64_t ticks = s->cnt_start <= s->arr_active ? (uint64_t)s->arr_active + 1 - s->cnt_start
                                                   : 0x10000u - s->cnt_start;
    uint64_t end = s->clocks + ticks * (s->psc_active + 1);
    timer_mod(s->timer, s->base_ns + (int64_t)muldiv64(end, NANOSECONDS_PER_SECOND, s->freq_hz));
}

/* Start counting from `cnt` now (enable, CNT written, UG) */
static void tim_rebase(Stm32g4BasicTimerState *s, uint32_t cnt)
{
    s->base_ns = s->period_ns = tim_now();
    s->clocks = 0;
    s->cnt_start = cnt;
}

static void tim_update_event(Stm32g4BasicTimerState *s, bool from_counter)
{
    s->updates++;
    s->psc_active = s->psc;
    s->arr_active = s->arr;
    if ((s->cr2 & CR2_MMS_MASK) == CR2_MMS_UPDATE) {
        qemu_irq_pulse(s->trgo);
    }
    if (from_counter || !(s->cr1 & CR1_URS)) {
        s->sr |= SR_UIF;
    }
    tim_update_irq(s);
}

static void tim_tick(void *opaque)
{
    Stm32g4BasicTimerState *s = opaque;

    if (!tim_running(s)) {
        return;
    }
    /* The period that ended: its kernel clocks count towards the exact deadlines */
    uint64_t ticks = s->cnt_start <= s->arr_active ? (uint64_t)s->arr_active + 1 - s->cnt_start
                                                   : 0x10000u - s->cnt_start;
    s->clocks += ticks * (s->psc_active + 1);
    s->period_ns = s->base_ns + (int64_t)muldiv64(s->clocks, NANOSECONDS_PER_SECOND, s->freq_hz);
    s->cnt_start = 0;
    if (!(s->cr1 & CR1_UDIS)) {
        tim_update_event(s, true);
        if (s->cr1 & CR1_OPM) {
            s->cr1 &= ~CR1_CEN;
        }
    }
    tim_schedule(s);
}

static uint64_t tim_read(void *opaque, hwaddr addr, unsigned size)
{
    Stm32g4BasicTimerState *s = opaque;

    switch (addr) {
    case TIM_CR1:  return s->cr1;
    case TIM_CR2:  return s->cr2;
    case TIM_DIER: return s->dier;
    case TIM_SR:   return s->sr;
    case TIM_CNT:  return tim_cnt(s);
    case TIM_PSC:  return s->psc;
    case TIM_ARR:  return s->arr;
    default:
        qemu_log_mask(LOG_UNIMP, "%s: read of unmodelled offset 0x%" HWADDR_PRIx "\n", __func__, addr);
        return 0;
    }
}

static void tim_write(void *opaque, hwaddr addr, uint64_t value64, unsigned size)
{
    Stm32g4BasicTimerState *s = opaque;
    uint32_t value = value64;

    switch (addr) {
    case TIM_CR1: {
        bool was = tim_running(s);
        uint32_t cnt = tim_cnt(s);
        s->cr1 = value & 0xBFF;
        if (!(s->cr1 & CR1_ARPE)) {
            s->arr_active = s->arr;
        }
        if (tim_running(s) && !was) {
            tim_rebase(s, cnt);
        } else if (!tim_running(s) && was) {
            s->cnt_start = cnt;
        }
        tim_schedule(s);
        break;
    }
    case TIM_CR2:
        s->cr2 = value;
        if ((value & ~CR2_MMS_MASK) || ((value & CR2_MMS_MASK) && (value & CR2_MMS_MASK) != CR2_MMS_UPDATE)) {
            qemu_log_mask(LOG_UNIMP, "%s: CR2 0x%x: only MMS = update (TRGO) is modelled\n", __func__, value);
        }
        break;
    case TIM_DIER:
        s->dier = value;
        if (value & DIER_UDE) {
            qemu_log_mask(LOG_UNIMP, "%s: update DMA request not modelled\n", __func__);
        }
        tim_update_irq(s);
        break;
    case TIM_SR:
        s->sr &= value;  /* rc_w0 */
        tim_update_irq(s);
        break;
    case TIM_EGR:
        if (value & EGR_UG) {
            tim_rebase(s, 0);
            tim_update_event(s, false);
            tim_schedule(s);
        }
        break;
    case TIM_CNT:
        tim_rebase(s, value & 0xFFFF);
        tim_schedule(s);
        break;
    case TIM_PSC:
        s->psc = value & 0xFFFF;
        break;
    case TIM_ARR:
        s->arr = value & 0xFFFF;
        if (!(s->cr1 & CR1_ARPE)) {
            uint32_t cnt = tim_cnt(s);
            s->arr_active = s->arr;
            if (tim_running(s)) {
                tim_rebase(s, cnt);
                tim_schedule(s);
            }
        }
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "%s: write 0x%x to unmodelled offset 0x%" HWADDR_PRIx "\n", __func__, value, addr);
        break;
    }
}

static const MemoryRegionOps tim_ops = {
    .read = tim_read,
    .write = tim_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl = { .min_access_size = 4, .max_access_size = 4 },
    .valid = { .min_access_size = 2, .max_access_size = 4 },
};

static void tim_reset(DeviceState *dev)
{
    Stm32g4BasicTimerState *s = STM32G4_BASIC_TIMER(dev);

    timer_del(s->timer);
    s->cr1 = s->cr2 = s->dier = s->sr = s->psc = s->psc_active = 0;
    s->arr = s->arr_active = 0xFFFF;
    s->cnt_start = 0;
    s->period_ns = s->base_ns = 0;
    s->clocks = s->updates = 0;
    qemu_set_irq(s->irq, 0);
}

static void tim_init(Object *obj)
{
    Stm32g4BasicTimerState *s = STM32G4_BASIC_TIMER(obj);

    memory_region_init_io(&s->iomem, obj, &tim_ops, s, TYPE_STM32G4_BASIC_TIMER, 0x400);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
    qdev_init_gpio_out_named(DEVICE(obj), &s->trgo, "trgo", 1);
    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, tim_tick, s);
}

static const Property tim_properties[] = {
    DEFINE_PROP_UINT64("freq", Stm32g4BasicTimerState, freq_hz, 170000000),
};

static const VMStateDescription vmstate_tim = {
    .name = TYPE_STM32G4_BASIC_TIMER,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(cr1, Stm32g4BasicTimerState),
        VMSTATE_UINT32(cr2, Stm32g4BasicTimerState),
        VMSTATE_UINT32(dier, Stm32g4BasicTimerState),
        VMSTATE_UINT32(sr, Stm32g4BasicTimerState),
        VMSTATE_UINT32(psc, Stm32g4BasicTimerState),
        VMSTATE_UINT32(arr, Stm32g4BasicTimerState),
        VMSTATE_UINT32(psc_active, Stm32g4BasicTimerState),
        VMSTATE_UINT32(arr_active, Stm32g4BasicTimerState),
        VMSTATE_UINT32(cnt_start, Stm32g4BasicTimerState),
        VMSTATE_INT64(period_ns, Stm32g4BasicTimerState),
        VMSTATE_INT64(base_ns, Stm32g4BasicTimerState),
        VMSTATE_UINT64(clocks, Stm32g4BasicTimerState),
        VMSTATE_TIMER_PTR(timer, Stm32g4BasicTimerState),
        VMSTATE_END_OF_LIST()
    }
};

static void tim_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    device_class_set_legacy_reset(dc, tim_reset);
    device_class_set_props(dc, tim_properties);
    dc->vmsd = &vmstate_tim;
}

/* ======================================================================================== */
/* ADC12                                                                                     */
/* ======================================================================================== */

#define ADC_ISR   0x00
#define ADC_IER   0x04
#define ADC_CR    0x08
#define ADC_CFGR  0x0C
#define ADC_CFGR2 0x10
#define ADC_SQR1  0x30
#define ADC_DR    0x40
#define ADC_CSR   0x300
#define ADC_CCR   0x308
#define ADC_CDR   0x30C

#define ADC_CR_ADEN    (1u << 0)
#define ADC_CR_ADDIS   (1u << 1)
#define ADC_CR_ADSTART (1u << 2)
#define ADC_CR_ADSTP   (1u << 4)
#define ADC_CR_DEEPPWD (1u << 29)
#define ADC_CR_ADCAL   (1u << 31)
#define ADC_ISR_ADRDY  (1u << 0)
#define ADC_ISR_EOC    (1u << 2)
#define ADC_ISR_EOS    (1u << 3)
#define ADC_ISR_OVR    (1u << 4)
#define ADC_CFGR_DMAEN  (1u << 0)
#define ADC_CFGR_EXTEN  (3u << 10)
#define ADC_CFGR_OVRMOD (1u << 12)
#define ADC_CFGR_CONT   (1u << 13)
#define ADC_CCR_DUAL_REG_SIMULT 0x06u
#define ADC_CCR_MDMA   (3u << 14)

static bool adc_dual(Stm32g4Adc12State *s)
{
    return (s->ccr & 0x1F) == ADC_CCR_DUAL_REG_SIMULT;
}

static unsigned adc_channel(Stm32g4Adc *a)
{
    return ((a->regs[ADC_SQR1 / 4] >> 6) & 0x1F) % STM32G4_ADC_CHANNELS;
}

static void adc_update_irq(Stm32g4Adc12State *s)
{
    qemu_set_irq(s->irq, (s->adc[0].isr & s->adc[0].ier) || (s->adc[1].isr & s->adc[1].ier));
}

static void adc_convert(Stm32g4Adc12State *s, unsigned i)
{
    Stm32g4Adc *a = &s->adc[i];

    a->conversions++;
    if (a->isr & ADC_ISR_EOC) {
        a->isr |= ADC_ISR_OVR;  /* the last result was not read */
        if (!(a->cfgr & ADC_CFGR_OVRMOD)) {
            a->isr |= ADC_ISR_EOS;
            return;             /* OVRMOD = 0: DR keeps the old result */
        }
    }
    a->dr = a->input[adc_channel(a)];
    a->isr |= ADC_ISR_EOC | ADC_ISR_EOS;
}

/* A DMA request of ADC i: at once, or (inside a register access, where the DMA's read of DR/CDR
 * would re-enter this device) from the bottom half. */
static void adc_request(Stm32g4Adc12State *s, unsigned i, bool deferred)
{
    if (deferred) {
        s->dma_pending[i]++;
        qemu_bh_schedule(s->dma_bh);
    } else {
        qemu_irq_pulse(s->dma[i]);
    }
}

static void adc_dma_bh(void *opaque)
{
    Stm32g4Adc12State *s = opaque;

    for (unsigned i = 0; i < 2; i++) {
        while (s->dma_pending[i]) {
            s->dma_pending[i]--;
            qemu_irq_pulse(s->dma[i]);
        }
    }
}

/* One conversion started by software (deferred) or a trigger: ADC i, or the pair in dual mode */
static void adc_start(Stm32g4Adc12State *s, unsigned i, bool deferred)
{
    if (adc_dual(s) && i == 0) {
        adc_convert(s, 0);
        adc_convert(s, 1);
        if (s->ccr & ADC_CCR_MDMA) {
            adc_request(s, 0, deferred);
        }
    } else {
        adc_convert(s, i);
        if (!adc_dual(s) && (s->adc[i].cfgr & ADC_CFGR_DMAEN)) {
            adc_request(s, i, deferred);
        }
    }
}

static bool adc_triggered(Stm32g4Adc *a, int n)
{
    return (a->cr & ADC_CR_ADSTART) && (a->cfgr & ADC_CFGR_EXTEN) && (int)((a->cfgr >> 5) & 0x1F) == n;
}

static void adc_trigger(void *opaque, int n, int level)
{
    Stm32g4Adc12State *s = opaque;
    bool was = (s->trigger_level >> n) & 1;

    s->trigger_level = level ? s->trigger_level | (1u << n) : s->trigger_level & ~(1u << n);
    if (!level || was) {
        return;  /* rising edges only */
    }
    if (adc_dual(s)) {
        if (adc_triggered(&s->adc[0], n)) {
            adc_start(s, 0, false);
        }
    } else {
        for (unsigned i = 0; i < 2; i++) {
            if (adc_triggered(&s->adc[i], n)) {
                adc_start(s, i, false);
            }
        }
    }
    adc_update_irq(s);
}

static void adc_write_cr(Stm32g4Adc12State *s, unsigned i, uint32_t value)
{
    Stm32g4Adc *a = &s->adc[i];
    const uint32_t kept = ADC_CR_ADEN | ADC_CR_ADSTART;
    const uint32_t actions = ADC_CR_ADCAL | ADC_CR_ADSTP | ADC_CR_ADDIS | ADC_CR_ADEN | ADC_CR_ADSTART;

    /* calibration ends at once, stop and disable act at once */
    a->cr = (a->cr & kept) | (value & ~actions);
    if (value & ADC_CR_ADDIS) {
        a->cr &= ~(ADC_CR_ADEN | ADC_CR_ADSTART);
        a->isr &= ~ADC_ISR_ADRDY;
        return;
    }
    if ((value & ADC_CR_ADEN) && !(a->cr & ADC_CR_ADEN)) {
        a->cr |= ADC_CR_ADEN;
        a->isr |= ADC_ISR_ADRDY;
    }
    if (value & ADC_CR_ADSTP) {
        a->cr &= ~ADC_CR_ADSTART;
        return;
    }
    if (!(value & ADC_CR_ADSTART) || !(a->cr & ADC_CR_ADEN)) {
        return;
    }
    a->cr |= ADC_CR_ADSTART;
    if (a->cfgr & ADC_CFGR_EXTEN) {
        return;  /* waits for the trigger */
    }
    adc_start(s, i, true);
    if (!(a->cfgr & ADC_CFGR_CONT)) {
        a->cr &= ~ADC_CR_ADSTART;  /* one conversion, done */
    }
}

static uint64_t adc_read(void *opaque, hwaddr addr, unsigned size)
{
    Stm32g4Adc12State *s = opaque;

    if (addr >= 0x300) {
        switch (addr) {
        case ADC_CSR:
            return (s->adc[0].isr & 0x7FF) | ((s->adc[1].isr & 0x7FF) << 16);
        case ADC_CCR:
            return s->ccr;
        case ADC_CDR: {
            uint32_t pair = (s->adc[1].dr << 16) | s->adc[0].dr;
            s->adc[0].isr &= ~ADC_ISR_EOC;
            s->adc[1].isr &= ~ADC_ISR_EOC;
            adc_update_irq(s);
            return pair;
        }
        default:
            return 0;
        }
    }
    if (addr >= 0x200) {
        return 0;
    }
    Stm32g4Adc *a = &s->adc[addr / 0x100];
    hwaddr reg = addr % 0x100;
    switch (reg) {
    case ADC_ISR:  return a->isr;
    case ADC_IER:  return a->ier;
    case ADC_CR:   return a->cr;
    case ADC_CFGR: return a->cfgr;
    case ADC_DR:
        a->isr &= ~ADC_ISR_EOC;  /* reading DR clears EOC */
        adc_update_irq(s);
        if ((a->cr & ADC_CR_ADSTART) && (a->cfgr & ADC_CFGR_CONT) && !(a->cfgr & ADC_CFGR_EXTEN)) {
            a->dr = a->input[adc_channel(a)];  /* continuous: always the latest conversion */
        }
        return a->dr;
    default:
        return a->regs[reg / 4];
    }
}

static void adc_write(void *opaque, hwaddr addr, uint64_t value64, unsigned size)
{
    Stm32g4Adc12State *s = opaque;
    uint32_t value = value64;

    if (addr >= 0x300) {
        if (addr == ADC_CCR) {
            uint32_t dual = value & 0x1F;
            s->ccr = value;
            if (dual && dual != ADC_CCR_DUAL_REG_SIMULT) {
                qemu_log_mask(LOG_UNIMP, "%s: CCR.DUAL 0x%x: only regular simultaneous is modelled\n", __func__, dual);
            }
        }
        return;
    }
    if (addr >= 0x200) {
        return;
    }
    unsigned i = addr / 0x100;
    Stm32g4Adc *a = &s->adc[i];
    hwaddr reg = addr % 0x100;
    switch (reg) {
    case ADC_ISR:  a->isr &= ~value; break;
    case ADC_IER:  a->ier = value; break;
    case ADC_CR:   adc_write_cr(s, i, value); break;
    case ADC_CFGR: a->cfgr = value; break;
    case ADC_SQR1:
        a->regs[reg / 4] = value;
        if (value & 0xF) {
            qemu_log_mask(LOG_UNIMP, "%s: ADC%u: sequences longer than one not modelled\n", __func__, i + 1);
        }
        break;
    case ADC_CFGR2:
        a->regs[reg / 4] = value;
        if (value & 1) {
            qemu_log_mask(LOG_UNIMP, "%s: ADC%u: oversampling not modelled\n", __func__, i + 1);
        }
        break;
    default:
        a->regs[reg / 4] = value;
        break;
    }
    adc_update_irq(s);
}

static const MemoryRegionOps adc_ops = {
    .read = adc_read,
    .write = adc_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl = { .min_access_size = 4, .max_access_size = 4 },
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void adc_reset(DeviceState *dev)
{
    Stm32g4Adc12State *s = STM32G4_ADC12(dev);

    for (unsigned i = 0; i < 2; i++) {
        Stm32g4Adc *a = &s->adc[i];
        memset(a, 0, sizeof(*a));
        a->cr = ADC_CR_DEEPPWD;
        for (unsigned c = 0; c < STM32G4_ADC_CHANNELS; c++) {
            a->input[c] = 1000u * (i + 1) + c;
        }
        s->dma_pending[i] = 0;
    }
    s->ccr = 0;
    s->trigger_level = 0;
    qemu_set_irq(s->irq, 0);
}

static void adc_init(Object *obj)
{
    Stm32g4Adc12State *s = STM32G4_ADC12(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);

    memory_region_init_io(&s->iomem, obj, &adc_ops, s, TYPE_STM32G4_ADC12, 0x400);
    sysbus_init_mmio(sbd, &s->iomem);
    sysbus_init_irq(sbd, &s->irq);
    sysbus_init_irq(sbd, &s->dma[0]);
    sysbus_init_irq(sbd, &s->dma[1]);
    qdev_init_gpio_in_named(DEVICE(obj), adc_trigger, "trigger", STM32G4_ADC_TRIGGERS);
    s->dma_bh = qemu_bh_new(adc_dma_bh, s);
}

static void adc_class_init(ObjectClass *klass, const void *data)
{
    device_class_set_legacy_reset(DEVICE_CLASS(klass), adc_reset);
}

/* ======================================================================================== */
/* DMA                                                                                       */
/* ======================================================================================== */

#define DMA_ISR  0x00
#define DMA_IFCR 0x04

#define DMA_CCR_EN      (1u << 0)
#define DMA_CCR_TCIE    (1u << 1)
#define DMA_CCR_HTIE    (1u << 2)
#define DMA_CCR_TEIE    (1u << 3)
#define DMA_CCR_DIR     (1u << 4)
#define DMA_CCR_CIRC    (1u << 5)
#define DMA_CCR_PINC    (1u << 6)
#define DMA_CCR_MINC    (1u << 7)
#define DMA_CCR_MEM2MEM (1u << 14)
#define DMA_GIF  1u
#define DMA_TCIF 2u
#define DMA_HTIF 4u
#define DMA_TEIF 8u

static void dma_update_irq(Stm32g4DmaState *s)
{
    for (unsigned n = 0; n < STM32G4_DMA_CHANNELS; n++) {
        uint32_t f = (s->isr >> (4 * n)) & 0xE;
        uint32_t en = (s->ch[n].ccr & (DMA_CCR_TCIE | DMA_CCR_HTIE | DMA_CCR_TEIE));
        /* CCR TCIE/HTIE/TEIE (bits 1-3) line up with ISR TCIF/HTIF/TEIF (bits 1-3) */
        qemu_set_irq(s->irq[n], (f & en) != 0);
    }
}

static void dma_flag(Stm32g4DmaState *s, unsigned n, uint32_t flags)
{
    s->isr |= (flags | DMA_GIF) << (4 * n);
}

static unsigned dma_bytes(uint32_t field)
{
    return field == 2 ? 4 : field == 1 ? 2 : 1;
}

/* One data item of channel n; false on a bus error (the channel is then disabled) */
static bool dma_item(Stm32g4DmaState *s, unsigned n)
{
    Stm32g4DmaChannel *c = &s->ch[n];
    unsigned psize = dma_bytes((c->ccr >> 8) & 3), msize = dma_bytes((c->ccr >> 10) & 3);
    bool to_periph = (c->ccr & DMA_CCR_DIR) != 0;
    uint32_t src = to_periph ? c->maddr : c->paddr, dst = to_periph ? c->paddr : c->maddr;
    unsigned ssize = to_periph ? msize : psize, dsize = to_periph ? psize : msize;
    uint8_t buf[4] = { 0 };
    MemTxResult r;

    r = address_space_read(&address_space_memory, src, MEMTXATTRS_UNSPECIFIED, buf, ssize);
    if (r == MEMTX_OK) {
        r = address_space_write(&address_space_memory, dst, MEMTXATTRS_UNSPECIFIED, buf, dsize);
    }
    if (r != MEMTX_OK) {
        c->ccr &= ~DMA_CCR_EN;
        dma_flag(s, n, DMA_TEIF);
        return false;
    }
    c->transfers++;
    if (c->ccr & DMA_CCR_PINC) {
        c->paddr += psize;
    }
    if (c->ccr & DMA_CCR_MINC) {
        c->maddr += msize;
    }
    c->cndtr--;
    if (c->cndtr == c->reload / 2) {
        dma_flag(s, n, DMA_HTIF);
    }
    if (c->cndtr == 0) {
        dma_flag(s, n, DMA_TCIF);
        if (c->ccr & DMA_CCR_CIRC) {
            c->cndtr = c->reload;
            c->paddr = c->cpar;
            c->maddr = c->cmar;
        }
    }
    return true;
}

static void dma_request(void *opaque, int line, int level)
{
    Stm32g4DmaState *s = opaque;

    if (line < 1 || line > STM32G4_DMA_CHANNELS) {
        return;
    }
    Stm32g4DmaChannel *c = &s->ch[line - 1];
    bool was = c->request;
    c->request = level;
    if (!level || was) {
        return;
    }
    if ((c->ccr & DMA_CCR_EN) && !(c->ccr & DMA_CCR_MEM2MEM) && c->cndtr) {
        dma_item(s, line - 1);
        dma_update_irq(s);
    }
}

static void dma_write_ccr(Stm32g4DmaState *s, unsigned n, uint32_t value)
{
    Stm32g4DmaChannel *c = &s->ch[n];
    bool enable = (value & DMA_CCR_EN) && !(c->ccr & DMA_CCR_EN);

    c->ccr = value & 0x7FFF;
    if (!enable) {
        return;
    }
    c->paddr = c->cpar;
    c->maddr = c->cmar;
    c->reload = c->cndtr;
    if (c->ccr & DMA_CCR_MEM2MEM) {
        while (c->cndtr && (c->ccr & DMA_CCR_EN)) {
            if (!dma_item(s, n) || (c->ccr & DMA_CCR_CIRC)) {
                break;
            }
        }
    }
}

static uint64_t dma_read(void *opaque, hwaddr addr, unsigned size)
{
    Stm32g4DmaState *s = opaque;

    if (addr == DMA_ISR) {
        return s->isr;
    }
    if (addr >= 0x08 && addr < 0x08 + 0x14 * STM32G4_DMA_CHANNELS) {
        Stm32g4DmaChannel *c = &s->ch[(addr - 0x08) / 0x14];
        switch ((addr - 0x08) % 0x14) {
        case 0x00: return c->ccr;
        case 0x04: return c->cndtr;
        case 0x08: return c->cpar;
        case 0x0C: return c->cmar;
        }
    }
    return 0;
}

static void dma_write(void *opaque, hwaddr addr, uint64_t value64, unsigned size)
{
    Stm32g4DmaState *s = opaque;
    uint32_t value = value64;

    if (addr == DMA_IFCR) {
        for (unsigned n = 0; n < STM32G4_DMA_CHANNELS; n++) {
            uint32_t clear = (value >> (4 * n)) & 0xF;
            if (clear & DMA_GIF) {
                clear = 0xF;  /* CGIFx clears all four */
            }
            s->isr &= ~(clear << (4 * n));
        }
        dma_update_irq(s);
        return;
    }
    if (addr >= 0x08 && addr < 0x08 + 0x14 * STM32G4_DMA_CHANNELS) {
        unsigned n = (addr - 0x08) / 0x14;
        Stm32g4DmaChannel *c = &s->ch[n];
        switch ((addr - 0x08) % 0x14) {
        case 0x00: dma_write_ccr(s, n, value); break;
        case 0x04: if (!(c->ccr & DMA_CCR_EN)) { c->cndtr = value & 0xFFFF; } break;
        case 0x08: if (!(c->ccr & DMA_CCR_EN)) { c->cpar = value; } break;
        case 0x0C: if (!(c->ccr & DMA_CCR_EN)) { c->cmar = value; } break;
        }
        dma_update_irq(s);
    }
}

static const MemoryRegionOps dma_ops = {
    .read = dma_read,
    .write = dma_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl = { .min_access_size = 4, .max_access_size = 4 },
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void dma_reset(DeviceState *dev)
{
    Stm32g4DmaState *s = STM32G4_DMA(dev);

    s->isr = 0;
    memset(s->ch, 0, sizeof(s->ch));
    for (unsigned n = 0; n < STM32G4_DMA_CHANNELS; n++) {
        qemu_set_irq(s->irq[n], 0);
    }
}

static void dma_init(Object *obj)
{
    Stm32g4DmaState *s = STM32G4_DMA(obj);

    memory_region_init_io(&s->iomem, obj, &dma_ops, s, TYPE_STM32G4_DMA, 0x400);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    for (unsigned n = 0; n < STM32G4_DMA_CHANNELS; n++) {
        sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq[n]);
    }
    /* request input n = channel n (1..6); input 0 unused */
    qdev_init_gpio_in(DEVICE(obj), dma_request, STM32G4_DMA_CHANNELS + 1);
}

static void dma_class_init(ObjectClass *klass, const void *data)
{
    device_class_set_legacy_reset(DEVICE_CLASS(klass), dma_reset);
}

/* ======================================================================================== */
/* DMAMUX                                                                                    */
/* ======================================================================================== */

#define DMAMUX_REQ_ID 0x7Fu

static void dmamux_input(void *opaque, int n, int level)
{
    Stm32g4DmamuxState *s = opaque;

    if (n <= 0 || n >= STM32G4_DMAMUX_REQUESTS) {
        return;
    }
    s->level[n] = level;
    for (unsigned c = 0; c < STM32G4_DMAMUX_CHANNELS; c++) {
        if ((s->cxcr[c] & DMAMUX_REQ_ID) == (uint32_t)n) {
            qemu_set_irq(s->out[c], level);
        }
    }
}

static uint64_t dmamux_read(void *opaque, hwaddr addr, unsigned size)
{
    Stm32g4DmamuxState *s = opaque;

    if (addr < 4 * STM32G4_DMAMUX_CHANNELS) {
        return s->cxcr[addr / 4];
    }
    return 0;  /* CSR, CFR, RGxCR, RGSR: not modelled */
}

static void dmamux_write(void *opaque, hwaddr addr, uint64_t value64, unsigned size)
{
    Stm32g4DmamuxState *s = opaque;
    uint32_t value = value64;

    if (addr < 4 * STM32G4_DMAMUX_CHANNELS) {
        unsigned c = addr / 4;
        s->cxcr[c] = value;
        if (value & ~DMAMUX_REQ_ID) {
            qemu_log_mask(LOG_UNIMP, "%s: channel %u: synchronization/events 0x%x not modelled\n", __func__, c, value);
        }
        unsigned req = value & DMAMUX_REQ_ID;
        qemu_set_irq(s->out[c], req != 0 && s->level[req]);
        return;
    }
    if (value) {
        qemu_log_mask(LOG_UNIMP, "%s: write 0x%x to unmodelled offset 0x%" HWADDR_PRIx "\n", __func__, value, addr);
    }
}

static const MemoryRegionOps dmamux_ops = {
    .read = dmamux_read,
    .write = dmamux_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl = { .min_access_size = 4, .max_access_size = 4 },
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void dmamux_reset(DeviceState *dev)
{
    Stm32g4DmamuxState *s = STM32G4_DMAMUX(dev);

    memset(s->cxcr, 0, sizeof(s->cxcr));
    memset(s->level, 0, sizeof(s->level));
}

static void dmamux_init(Object *obj)
{
    Stm32g4DmamuxState *s = STM32G4_DMAMUX(obj);

    memory_region_init_io(&s->iomem, obj, &dmamux_ops, s, TYPE_STM32G4_DMAMUX, 0x400);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    qdev_init_gpio_in(DEVICE(obj), dmamux_input, STM32G4_DMAMUX_REQUESTS);
    qdev_init_gpio_out_named(DEVICE(obj), s->out, "out", STM32G4_DMAMUX_CHANNELS);
}

static void dmamux_class_init(ObjectClass *klass, const void *data)
{
    device_class_set_legacy_reset(DEVICE_CLASS(klass), dmamux_reset);
}

static const TypeInfo stm32g4_daq_types[] = {
    {
        .name          = TYPE_STM32G4_BASIC_TIMER,
        .parent        = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(Stm32g4BasicTimerState),
        .instance_init = tim_init,
        .class_init    = tim_class_init,
    },
    {
        .name          = TYPE_STM32G4_ADC12,
        .parent        = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(Stm32g4Adc12State),
        .instance_init = adc_init,
        .class_init    = adc_class_init,
    },
    {
        .name          = TYPE_STM32G4_DMA,
        .parent        = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(Stm32g4DmaState),
        .instance_init = dma_init,
        .class_init    = dma_class_init,
    },
    {
        .name          = TYPE_STM32G4_DMAMUX,
        .parent        = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(Stm32g4DmamuxState),
        .instance_init = dmamux_init,
        .class_init    = dmamux_class_init,
    },
};

DEFINE_TYPES(stm32g4_daq_types)
