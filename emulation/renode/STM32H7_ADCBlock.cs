// SPDX-License-Identifier: EUPL-1.2
//
// STM32H743 ADC block: one or two ADCs and their common registers (ADC1/ADC2 + ADC12_Common at
// 0x40022000, ADC3 + ADC3_Common at 0x58026000; RM0433 chapter ADC; registers and bits: SVD
// STM32H743 v2.4; IRQ numbers: stm32h743xx.h), for Renode. Compiled at run time by fcu_rev3.resc:
//   adc12: Analog.STM32H7_ADCBlock @ sysbus <0x40022000, +0x400>
//       IRQ -> nvic@18
//   adc3: Analog.STM32H7_ADCBlock @ sysbus <0x58026000, +0x400>
//       IRQ -> nvic@127
// The analog inputs are values the user (a test, the plant panel) sets in the monitor:
//   adc12 SetInput 0 18 2048        // ADC (0: ADC1/ADC3, 1: ADC2) channel 18 converts to 2048
//
// What the rto5s driver (stm32h7/adc.hpp) uses, as on the STM32H743:
//   * CR: ADVREGEN, ADCAL (the calibration ends at once: reads 0), ADEN (sets ISR.ADRDY), ADSTART
//     (one regular conversion of SQR1.SQ1: DR = the input, ISR.EOC; with CFGR.CONT ADSTART stays set
//     and DR always reads the latest input), ADSTP (clears ADSTART), ADDIS
//   * ISR: write 1 to clear; IRQ = ISR & IER
//   * CFGR, SMPR1/2, PCSEL, SQR1, common CCR keep what is written
// Not modelled: conversion time, sequences longer than one (SQR1.L), injected channels, DMA,
// oversampling, offsets, watchdogs, dual mode, resolutions other than 16 bit (the input is the
// 16-bit result as set).
using Antmicro.Renode.Core;
using Antmicro.Renode.Logging;
using Antmicro.Renode.Peripherals.Bus;

namespace Antmicro.Renode.Peripherals.Analog
{
    public class STM32H7_ADCBlock : IDoubleWordPeripheral, IKnownSize
    {
        public STM32H7_ADCBlock()
        {
            IRQ = new GPIO();
            for(var i = 0; i < 2; i++)
            {
                adc[i] = new Converter();
            }
            Reset();
        }

        public long Size => 0x400;
        public GPIO IRQ { get; }

        /// The value ADC `index` (0 or 1) converts for `channel` (0..19).
        public void SetInput(int index, int channel, uint value)
        {
            adc[index].Input[channel] = value & 0xFFFF;
        }

        public uint GetInput(int index, int channel) => adc[index].Input[channel];

        public void Reset()
        {
            foreach(var a in adc)
            {
                a.Reset();
            }
            ccr = 0;
            IRQ.Set(false);
        }

        public uint ReadDoubleWord(long offset)
        {
            if(offset >= 0x300)
            {
                switch(offset - 0x300)
                {
                    case 0x08: return ccr;
                    default: return 0;  // CSR, CDR
                }
            }
            var a = adc[offset / 0x100];
            switch(offset % 0x100)
            {
                case 0x00: return a.Isr;
                case 0x04: return a.Ier;
                case 0x08: return a.Cr;
                case 0x0C: return a.Cfgr;
                case 0x14: return a.Smpr1;
                case 0x18: return a.Smpr2;
                case 0x1C: return a.Pcsel;
                case 0x30: return a.Sqr1;
                case 0x40:
                    a.Isr &= ~IsrEoc;  // reading DR clears EOC
                    UpdateIrq();
                    return a.Input[a.Channel];
                default: return 0;
            }
        }

        public void WriteDoubleWord(long offset, uint value)
        {
            if(offset >= 0x300)
            {
                if(offset - 0x300 == 0x08) ccr = value;
                return;
            }
            var index = (int)(offset / 0x100);
            var a = adc[index];
            switch(offset % 0x100)
            {
                case 0x00: a.Isr &= ~value; break;
                case 0x04: a.Ier = value; break;
                case 0x08: WriteCr(index, value); break;
                case 0x0C: a.Cfgr = value; break;
                case 0x14: a.Smpr1 = value; break;
                case 0x18: a.Smpr2 = value; break;
                case 0x1C: a.Pcsel = value; break;
                case 0x30:
                    a.Sqr1 = value;
                    if((value & 0xF) != 0) this.Log(LogLevel.Warning, "ADC {0}: sequences longer than one not modelled", index);
                    break;
                default:
                    if(value != 0) this.Log(LogLevel.Warning, "ADC {0}: write 0x{1:X} to unmodelled offset 0x{2:X}", index, value, offset % 0x100);
                    break;
            }
            UpdateIrq();
        }

        private void WriteCr(int index, uint value)
        {
            var a = adc[index];
            a.Cr = value & ~(CrAdcal | CrAdstp | CrAddis);  // calibration ends at once, stop/disable act at once
            if((value & CrAddis) != 0)
            {
                a.Cr &= ~(CrAden | CrAdstart);
                a.Isr &= ~IsrAdrdy;
            }
            if((value & CrAden) != 0)
            {
                a.Isr |= IsrAdrdy;
            }
            if((value & CrAdstp) != 0)
            {
                a.Cr &= ~CrAdstart;
            }
            if((value & CrAdstart) != 0 && (a.Cr & CrAden) != 0)
            {
                if((a.Isr & IsrEoc) != 0)
                {
                    a.Isr |= IsrOvr;  // the last result was not read
                }
                a.Isr |= IsrEoc | IsrEos;
                if((a.Cfgr & CfgrCont) == 0)
                {
                    a.Cr &= ~CrAdstart;  // one conversion, done
                }
            }
        }

        private void UpdateIrq()
        {
            IRQ.Set((adc[0].Isr & adc[0].Ier) != 0 || (adc[1].Isr & adc[1].Ier) != 0);
        }

        private class Converter
        {
            public uint Isr, Ier, Cr, Cfgr, Smpr1, Smpr2, Pcsel, Sqr1;
            public readonly uint[] Input = new uint[20];
            public int Channel => (int)((Sqr1 >> 6) & 0x1F) % 20;

            public void Reset()
            {
                Isr = Ier = Cr = Cfgr = Smpr1 = Smpr2 = Pcsel = Sqr1 = 0;
            }
        }

        private const uint CrAden = 1u << 0, CrAddis = 1u << 1, CrAdstart = 1u << 2, CrAdstp = 1u << 4, CrAdcal = 1u << 31;
        private const uint IsrAdrdy = 1u << 0, IsrEoc = 1u << 2, IsrEos = 1u << 3, IsrOvr = 1u << 4;
        private const uint CfgrCont = 1u << 13;

        private readonly Converter[] adc = new Converter[2];
        private uint ccr;
    }
}
