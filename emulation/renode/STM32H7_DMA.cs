// SPDX-License-Identifier: EUPL-1.2
//
// STM32H743 DMA1/DMA2, the eight streams of one controller (RM0433 chapter DMA; registers and bits:
// SVD STM32H743 v2.4; IRQ numbers: stm32h743xx.h), for Renode. Compiled at run time by
// fcu_rev3.resc:
//   dma1: DMA.STM32H7_DMA @ sysbus 0x40020000
//       [0-7] -> nvic@[11-17, 47]       // DMA1_Stream0..7
//   dmamux1:
//       [0-7] -> dma1@[0-7]             // input s: the request of stream s (from DMAMUX1)
//
// What the rto5s driver (stm32h7/dma.hpp) uses, as on the STM32H743:
//   * per stream SxCR (EN, DMEIE, TEIE, HTIE, TCIE, DIR, CIRC, PINC, MINC, PSIZE, MSIZE, PL), SxNDTR,
//     SxPAR, SxM0AR, SxFCR; LISR/HISR flags (FEIF, DMEIF, TEIF, HTIF, TCIF per stream at bit 0, 6,
//     16, 22), LIFCR/HIFCR write 1 to clear
//   * peripheral-to-memory / memory-to-peripheral: a rising edge on the stream's request input moves
//     one data item (PSIZE from the source in that direction, MSIZE to the destination; direct mode:
//     the widths are equal, otherwise zero-extended or truncated), the incrementing addresses advance,
//     NDTR counts down; half: HTIF; 0: TCIF and the stream stops (EN = 0), or with CIRC starts over
//     with the programmed NDTR and addresses
//   * memory-to-memory (DIR = 10): the whole block moves when the stream is enabled
//   * EN = 0 stops at once (reads back 0)
//   * a bus access to nothing (unmapped) sets TEIF and stops the stream
//   * interrupt of stream s = its flags & the enables (FEIF with SxFCR.FEIE)
// Not modelled: FIFO mode (FCR.DMDIS: logged), double buffer (DBM/M1AR), bursts, peripheral flow
// control (PFCTRL), priorities between streams (requests are served at once).
using System.Collections.Generic;
using Antmicro.Renode.Core;
using Antmicro.Renode.Logging;
using Antmicro.Renode.Peripherals.Bus;

namespace Antmicro.Renode.Peripherals.DMA
{
    public class STM32H7_DMA : IDoubleWordPeripheral, IKnownSize, IGPIOReceiver, INumberedGPIOOutput
    {
        public STM32H7_DMA(IMachine machine)
        {
            this.machine = machine;
            var irqs = new Dictionary<int, IGPIO>();
            for(var i = 0; i < Streams; i++)
            {
                stream[i] = new Stream();
                irqs[i] = new GPIO();
            }
            Connections = irqs;
            Reset();
        }

        public long Size => 0x400;
        public IReadOnlyDictionary<int, IGPIO> Connections { get; }

        /// Data items moved since reset, per stream (for tests and the monitor).
        public ulong Transfers(int s) => stream[s].Transfers;

        public void Reset()
        {
            foreach(var s in stream)
            {
                s.Reset();
            }
            requestLevel = new bool[Streams];
            UpdateIrqs();
        }

        public void OnGPIO(int number, bool value)
        {
            if(number < 0 || number >= Streams)
            {
                return;
            }
            var was = requestLevel[number];
            requestLevel[number] = value;
            if(!value || was)
            {
                return;
            }
            var s = stream[number];
            if(s.Enabled && !s.MemoryToMemory)
            {
                MoveOne(number);
                UpdateIrqs();
            }
        }

        public uint ReadDoubleWord(long offset)
        {
            switch(offset)
            {
                case 0x00: return Isr(0);
                case 0x04: return Isr(4);
                case 0x08: case 0x0C: return 0;
            }
            var s = StreamOf(offset, out var reg);
            if(s == null)
            {
                return 0;
            }
            switch(reg)
            {
                case 0x00: return s.Cr;
                case 0x04: return s.Ndtr;
                case 0x08: return s.Par;
                case 0x0C: return s.M0ar;
                case 0x10: return s.M1ar;
                case 0x14: return s.Fcr | FcrFsEmpty;
                default: return 0;
            }
        }

        public void WriteDoubleWord(long offset, uint value)
        {
            switch(offset)
            {
                case 0x08: ClearFlags(0, value); UpdateIrqs(); return;
                case 0x0C: ClearFlags(4, value); UpdateIrqs(); return;
                case 0x00: case 0x04: return;  // LISR/HISR: read only
            }
            var s = StreamOf(offset, out var reg);
            if(s == null)
            {
                return;
            }
            var index = (int)((offset - 0x10) / 0x18);
            switch(reg)
            {
                case 0x00: WriteCr(index, value); break;
                case 0x04: if(!s.Enabled) { s.Ndtr = value & 0xFFFF; s.Programmed = s.Ndtr; } break;
                case 0x08: if(!s.Enabled) s.Par = value; break;
                case 0x0C: s.M0ar = value; break;
                case 0x10: s.M1ar = value; break;
                case 0x14:
                    s.Fcr = value & 0x87;
                    if((value & FcrDmdis) != 0) this.Log(LogLevel.Warning, "stream {0}: FIFO mode not modelled (direct mode is)", index);
                    break;
            }
            UpdateIrqs();
        }

        private void WriteCr(int index, uint value)
        {
            var s = stream[index];
            var enable = (value & CrEn) != 0 && !s.Enabled;
            s.Cr = value;
            if(!enable)
            {
                return;
            }
            if((value & (CrDbm | CrPfctrl)) != 0)
            {
                this.Log(LogLevel.Warning, "stream {0}: double buffer / peripheral flow control not modelled", index);
            }
            if(s.Ndtr == 0)
            {
                s.Cr &= ~CrEn;
                return;
            }
            s.PeripheralAddress = s.Par;
            s.MemoryAddress = s.M0ar;
            if(s.MemoryToMemory)
            {
                while(s.Enabled)
                {
                    MoveOne(index);
                }
            }
            else if(requestLevel[index])
            {
                MoveOne(index);  // the request was already up when the stream was enabled
            }
        }

        private void MoveOne(int index)
        {
            var s = stream[index];
            var psize = 1u << (int)((s.Cr >> 11) & 3);
            var msize = 1u << (int)((s.Cr >> 13) & 3);
            var dir = (s.Cr >> 6) & 3;
            // DIR 00 (P2M) and 10 (M2M) read at PAR and write at M0AR; 01 (M2P) the other way (RM0433)
            var fromPeripheral = dir != 1;
            var source = fromPeripheral ? s.PeripheralAddress : s.MemoryAddress;
            var destination = fromPeripheral ? s.MemoryAddress : s.PeripheralAddress;
            var sourceSize = fromPeripheral ? psize : msize;
            var destinationSize = fromPeripheral ? msize : psize;
            var bus = machine.GetSystemBus(this);
            if(bus.WhatIsAt(source) == null || bus.WhatIsAt(destination) == null)
            {
                s.Flags |= FlagTe;
                s.Cr &= ~CrEn;
                this.Log(LogLevel.Warning, "stream {0}: transfer error at 0x{1:X} -> 0x{2:X}", index, source, destination);
                return;
            }
            ulong data;
            switch(sourceSize)
            {
                case 1: data = bus.ReadByte(source); break;
                case 2: data = bus.ReadWord(source); break;
                default: data = bus.ReadDoubleWord(source); break;
            }
            switch(destinationSize)
            {
                case 1: bus.WriteByte(destination, (byte)data); break;
                case 2: bus.WriteWord(destination, (ushort)data); break;
                default: bus.WriteDoubleWord(destination, (uint)data); break;
            }
            ++s.Transfers;
            if((s.Cr & CrPinc) != 0) s.PeripheralAddress += psize;
            if((s.Cr & CrMinc) != 0) s.MemoryAddress += msize;
            s.Ndtr = s.Ndtr > 0 ? s.Ndtr - 1 : 0;
            if(s.Programmed >= 2 && s.Ndtr == s.Programmed / 2)
            {
                s.Flags |= FlagHt;
            }
            if(s.Ndtr == 0)
            {
                s.Flags |= FlagTc;
                if((s.Cr & CrCirc) != 0 && !s.MemoryToMemory)
                {
                    s.Ndtr = s.Programmed;
                    s.PeripheralAddress = s.Par;
                    s.MemoryAddress = s.M0ar;
                }
                else
                {
                    s.Cr &= ~CrEn;
                }
            }
        }

        private uint Isr(int first)
        {
            uint v = 0;
            for(var i = 0; i < 4; i++)
            {
                v |= stream[first + i].Flags << Shift[i];
            }
            return v;
        }

        private void ClearFlags(int first, uint value)
        {
            for(var i = 0; i < 4; i++)
            {
                stream[first + i].Flags &= ~((value >> Shift[i]) & FlagsAll);
            }
        }

        private Stream StreamOf(long offset, out long reg)
        {
            var index = (offset - 0x10) / 0x18;
            reg = (offset - 0x10) % 0x18;
            if(offset < 0x10 || index >= Streams)
            {
                this.Log(LogLevel.Warning, "access to unmodelled offset 0x{0:X}", offset);
                return null;
            }
            return stream[index];
        }

        private void UpdateIrqs()
        {
            for(var i = 0; i < Streams; i++)
            {
                Connections[i].Set(stream[i].Interrupt);
            }
        }

        private class Stream
        {
            public uint Cr, Ndtr, Par, M0ar, M1ar, Fcr, Flags, Programmed, PeripheralAddress, MemoryAddress;
            public ulong Transfers;
            public bool Enabled => (Cr & CrEn) != 0;
            public bool MemoryToMemory => ((Cr >> 6) & 3) == 2;
            public bool Interrupt =>
                ((Flags & FlagTc) != 0 && (Cr & CrTcie) != 0) || ((Flags & FlagHt) != 0 && (Cr & CrHtie) != 0) ||
                ((Flags & FlagTe) != 0 && (Cr & CrTeie) != 0) || ((Flags & FlagDme) != 0 && (Cr & CrDmeie) != 0) ||
                ((Flags & FlagFe) != 0 && (Fcr & FcrFeie) != 0);

            public void Reset()
            {
                Cr = Ndtr = Par = M0ar = M1ar = Flags = Programmed = PeripheralAddress = MemoryAddress = 0;
                Fcr = FcrReset;
                Transfers = 0;
            }
        }

        private const int Streams = 8;
        private static readonly int[] Shift = { 0, 6, 16, 22 };
        private const uint FlagFe = 1u << 0, FlagDme = 1u << 2, FlagTe = 1u << 3, FlagHt = 1u << 4, FlagTc = 1u << 5, FlagsAll = 0x3D;
        private const uint CrEn = 1u << 0, CrDmeie = 1u << 1, CrTeie = 1u << 2, CrHtie = 1u << 3, CrTcie = 1u << 4, CrPfctrl = 1u << 5,
                           CrCirc = 1u << 8, CrPinc = 1u << 9, CrMinc = 1u << 10, CrDbm = 1u << 18;
        private const uint FcrDmdis = 1u << 2, FcrFeie = 1u << 7, FcrReset = 0x21, FcrFsEmpty = 4u << 3;

        private readonly IMachine machine;
        private readonly Stream[] stream = new Stream[Streams];
        private bool[] requestLevel;
    }
}
