// SPDX-License-Identifier: EUPL-1.2
//
// STM32G431 ADC1 + ADC2 with their common registers (0x50000000, ADC2 at +0x100, ADC12_COMMON at
// +0x300; RM0440 chapter ADC; registers and bits: SVD STM32G431 v1.8 and ST's stm32g431xx.h;
// trigger and DMA values: stm32g4xx_ll_adc.h, stm32g4xx_ll_dmamux.h), for Renode. Compiled at run
// time by stm32g431.resc:
//   adc12: Analog.STM32G4_ADC12 @ sysbus <0x50000000, +0x400>
//       IRQ -> nvic@18
//       DmaAdc1 -> dmamux1@5        // LL_DMAMUX_REQ_ADC1
//       DmaAdc2 -> dmamux1@36       // LL_DMAMUX_REQ_ADC2
//   tim6:
//       Trgo -> adc12@13            // trigger input n = the EXTSEL value (TIM6_TRGO = 13)
// The analog inputs are values the user (a test, the plant panel) sets in the monitor, 12 bit:
//   adc12 SetInput 0 2 2048         // ADC (0: ADC1, 1: ADC2) channel 2 converts to 2048
// Until set, ADC1 channel c reads 1000 + c and ADC2 channel c 2000 + c (the same as QEMU's
// stm32g4_adc12.c), so a test can tell the ADCs and channels apart.
//
// What the rto5s drivers (stm32/adc.hpp, stm32g4/adc_dual.hpp) use, as on the STM32G431:
//   * CR: ADVREGEN, DEEPPWD, ADCAL (the calibration ends at once: reads 0), ADEN (sets ISR.ADRDY),
//     ADDIS (clears ADEN, ADSTART), ADSTART, ADSTP (clears ADSTART)
//   * software start (CFGR.EXTEN = 0): ADSTART converts SQR1.SQ1 once (EOC, EOS; ADSTART clears),
//     with CFGR.CONT ADSTART stays set and DR always reads the latest input
//   * hardware start (EXTEN != 0): with ADSTART set, a rising edge on trigger input CFGR.EXTSEL
//     converts once; ADSTART stays set
//   * dual regular simultaneous mode (CCR.DUAL = 00110): ADC1's start and trigger convert both ADCs;
//     with CCR.MDMA != 0 each pair makes one DMA request on DmaAdc1, and CDR reads
//     ADC2 DR << 16 | ADC1 DR (MDMA 10, 12 bit). Without dual mode CFGR.DMAEN requests per ADC
//   * EOC set again before DR (or CDR) was read: OVR; OVRMOD = 1 overwrites, 0 keeps the old result
//   * ISR: write 1 to clear; IRQ = ISR & IER of either ADC; CSR mirrors both ISRs (bits 0-10, 16-26)
//   * the other registers keep what is written
// Not modelled: conversion time (a conversion is done at its trigger), sequences longer than one
// (SQR1.L), injected channels, oversampling, offsets, watchdogs, the other dual modes,
// resolutions other than 12 bit.
using System.Collections.Generic;
using Antmicro.Renode.Core;
using Antmicro.Renode.Logging;
using Antmicro.Renode.Peripherals.Bus;

namespace Antmicro.Renode.Peripherals.Analog
{
    public class STM32G4_ADC12 : IDoubleWordPeripheral, IKnownSize, IGPIOReceiver
    {
        public STM32G4_ADC12()
        {
            IRQ = new GPIO();
            DmaAdc1 = new GPIO();
            DmaAdc2 = new GPIO();
            for(var i = 0; i < 2; i++)
            {
                adc[i] = new Converter(1000u * (uint)(i + 1));
            }
            Reset();
        }

        public long Size => 0x400;
        public GPIO IRQ { get; }
        public GPIO DmaAdc1 { get; }
        public GPIO DmaAdc2 { get; }

        /// The value ADC `index` (0: ADC1, 1: ADC2) converts for `channel` (0..18), 12 bit.
        public void SetInput(int index, int channel, uint value)
        {
            adc[index].Input[channel] = value & 0xFFF;
        }

        public uint GetInput(int index, int channel) => adc[index].Input[channel];

        /// Conversions of ADC `index` since reset (for tests).
        public ulong Conversions(int index) => adc[index].Conversions;

        public void Reset()
        {
            foreach(var a in adc)
            {
                a.Reset();
            }
            ccr = 0;
            triggerLevel.Clear();
            IRQ.Set(false);
        }

        public void OnGPIO(int number, bool value)
        {
            triggerLevel.TryGetValue(number, out var was);
            triggerLevel[number] = value;
            if(!value || was)
            {
                return;  // rising edges only (EXTEN = 01; other edges are not modelled)
            }
            if(Dual)
            {
                if(Triggered(adc[0], number))
                {
                    ConvertPair();
                }
            }
            else
            {
                for(var i = 0; i < 2; i++)
                {
                    if(Triggered(adc[i], number))
                    {
                        Convert(i);
                        if((adc[i].Cfgr & CfgrDmaen) != 0)
                        {
                            Pulse(i == 0 ? DmaAdc1 : DmaAdc2);
                        }
                    }
                }
            }
            UpdateIrq();
        }

        public uint ReadDoubleWord(long offset)
        {
            if(offset >= 0x300)
            {
                switch(offset - 0x300)
                {
                    case 0x00: return (adc[0].Isr & 0x7FF) | ((adc[1].Isr & 0x7FF) << 16);
                    case 0x08: return ccr;
                    case 0x0C:
                        var pair = (adc[1].Dr << 16) | adc[0].Dr;
                        adc[0].Isr &= ~IsrEoc;
                        adc[1].Isr &= ~IsrEoc;
                        UpdateIrq();
                        return pair;
                    default: return 0;
                }
            }
            var a = adc[offset / 0x100];
            var reg = offset % 0x100;
            switch(reg)
            {
                case 0x00: return a.Isr;
                case 0x04: return a.Ier;
                case 0x08: return a.Cr;
                case 0x0C: return a.Cfgr;
                case 0x40:
                    a.Isr &= ~IsrEoc;  // reading DR clears EOC
                    UpdateIrq();
                    if((a.Cr & CrAdstart) != 0 && (a.Cfgr & CfgrCont) != 0 && (a.Cfgr & CfgrExten) == 0)
                    {
                        a.Dr = a.Input[a.Channel];  // continuous: always the latest conversion
                    }
                    return a.Dr;
                default:
                    a.Other.TryGetValue(reg, out var v);
                    return v;
            }
        }

        public void WriteDoubleWord(long offset, uint value)
        {
            if(offset >= 0x300)
            {
                if(offset - 0x300 == 0x08)
                {
                    ccr = value;
                    var dual = value & 0x1F;
                    if(dual != 0 && dual != DualRegSimult)
                    {
                        this.Log(LogLevel.Warning, "CCR.DUAL 0x{0:X}: only regular simultaneous (00110) is modelled", dual);
                    }
                }
                return;
            }
            var index = (int)(offset / 0x100);
            var a = adc[index];
            var reg = offset % 0x100;
            switch(reg)
            {
                case 0x00: a.Isr &= ~value; break;
                case 0x04: a.Ier = value; break;
                case 0x08: WriteCr(index, value); break;
                case 0x0C: a.Cfgr = value; break;
                case 0x30:
                    a.Other[reg] = value;
                    if((value & 0xF) != 0) this.Log(LogLevel.Warning, "ADC {0}: sequences longer than one not modelled", index + 1);
                    break;
                case 0x10:
                    a.Other[reg] = value;
                    if((value & 1) != 0) this.Log(LogLevel.Warning, "ADC {0}: oversampling not modelled", index + 1);
                    break;
                default: a.Other[reg] = value; break;
            }
            UpdateIrq();
        }

        private bool Dual => (ccr & 0x1F) == DualRegSimult;

        private static bool Triggered(Converter a, int number)
        {
            return (a.Cr & CrAdstart) != 0 && (a.Cfgr & CfgrExten) != 0 && (int)((a.Cfgr >> 5) & 0x1F) == number;
        }

        private void WriteCr(int index, uint value)
        {
            var a = adc[index];
            a.Cr = (a.Cr & (CrAden | CrAdstart)) | (value & ~(CrAdcal | CrAdstp | CrAddis | CrAden | CrAdstart));
            if((value & CrAddis) != 0)
            {
                a.Cr &= ~(CrAden | CrAdstart);
                a.Isr &= ~IsrAdrdy;
                return;
            }
            if((value & CrAden) != 0 && (a.Cr & CrAden) == 0)
            {
                a.Cr |= CrAden;
                a.Isr |= IsrAdrdy;
            }
            if((value & CrAdstp) != 0)
            {
                a.Cr &= ~CrAdstart;
                return;
            }
            if((value & CrAdstart) == 0 || (a.Cr & CrAden) == 0)
            {
                return;
            }
            a.Cr |= CrAdstart;
            if((a.Cfgr & CfgrExten) != 0)
            {
                return;  // waits for the trigger
            }
            if(Dual && index == 0)
            {
                ConvertPair();
            }
            else
            {
                Convert(index);
            }
            if((a.Cfgr & CfgrCont) == 0)
            {
                a.Cr &= ~CrAdstart;  // one conversion, done
            }
        }

        private void ConvertPair()
        {
            Convert(0);
            Convert(1);
            if((ccr & CcrMdma) != 0)
            {
                Pulse(DmaAdc1);
            }
        }

        private void Convert(int index)
        {
            var a = adc[index];
            a.Conversions++;
            if((a.Isr & IsrEoc) != 0)
            {
                a.Isr |= IsrOvr;  // the last result was not read
                if((a.Cfgr & CfgrOvrmod) == 0)
                {
                    a.Isr |= IsrEos;
                    return;  // OVRMOD = 0: DR keeps the old result
                }
            }
            a.Dr = a.Input[a.Channel];
            a.Isr |= IsrEoc | IsrEos;
        }

        private static void Pulse(GPIO line)
        {
            line.Set(true);
            line.Set(false);
        }

        private void UpdateIrq()
        {
            IRQ.Set((adc[0].Isr & adc[0].Ier) != 0 || (adc[1].Isr & adc[1].Ier) != 0);
        }

        private class Converter
        {
            public Converter(uint inputBase)
            {
                this.inputBase = inputBase;
            }

            public uint Isr, Ier, Cr, Cfgr, Dr;
            public ulong Conversions;
            public readonly uint[] Input = new uint[19];
            public readonly Dictionary<long, uint> Other = new Dictionary<long, uint>();
            public int Channel
            {
                get
                {
                    Other.TryGetValue(0x30, out var sqr1);
                    return (int)((sqr1 >> 6) & 0x1F) % 19;
                }
            }

            public void Reset()
            {
                Isr = Ier = Dr = Cfgr = 0;
                Cr = CrDeeppwd;
                Conversions = 0;
                Other.Clear();
                for(var c = 0; c < Input.Length; c++)
                {
                    Input[c] = inputBase + (uint)c;
                }
            }

            private readonly uint inputBase;
        }

        private const uint CrAden = 1u << 0, CrAddis = 1u << 1, CrAdstart = 1u << 2, CrAdstp = 1u << 4,
                           CrDeeppwd = 1u << 29, CrAdcal = 1u << 31;
        private const uint IsrAdrdy = 1u << 0, IsrEoc = 1u << 2, IsrEos = 1u << 3, IsrOvr = 1u << 4;
        private const uint CfgrDmaen = 1u << 0, CfgrExten = 3u << 10, CfgrOvrmod = 1u << 12, CfgrCont = 1u << 13;
        private const uint DualRegSimult = 0b00110, CcrMdma = 3u << 14;

        private readonly Converter[] adc = new Converter[2];
        private readonly Dictionary<int, bool> triggerLevel = new Dictionary<int, bool>();
        private uint ccr;
    }
}
