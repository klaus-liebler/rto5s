// SPDX-License-Identifier: EUPL-1.2
//
// STM32H743 EXTI, the GPIO lines 0-15, together with SYSCFG (which selects the port of each line)
// (RM0433 chapters EXTI and SYSCFG; registers and bits: SVD STM32H743 v2.4; IRQ numbers:
// stm32h743xx.h), for Renode. Compiled at run time by fcu_rev3.resc:
//   exti: IRQControllers.STM32H7_EXTI_SYSCFG @ sysbus <0x58000000, +0x800>   // EXTI 0x58000000, SYSCFG 0x58000400
//       [0-6] -> nvic@[6-10, 23, 40]     // EXTI0..4, EXTI9_5, EXTI15_10
//   gpioPortA:
//       [0-15] -> exti@[0-15]            // input = port x 16 + pin (A = 0 .. K = 10)
//
// As on the STM32H743:
//   * SYSCFG_EXTICR1-4 (0x408..0x414) pick the port of each line, 4 bits per line (0 = PA .. 10 = PK)
//   * RTSR1/FTSR1 select the edges; an edge on the selected pin sets CPUPR1 (also while the line is
//     masked), SWIER1 sets it too; CPUPR1: write 1 to clear; CPUIMR1 unmasks the interrupt
//   * the interrupt outputs: lines 0-4 one each, 5-9 and 10-15 or'ed (EXTI9_5, EXTI15_10)
//   * the other SYSCFG registers (PMCR, CCCSR, ...) keep what is written; CCCSR.READY reads 1
// Not modelled: lines 16 and up (internal events), event outputs (EMR), the second CPU's registers,
// the D3 pending/wakeup logic.
using System.Collections.Generic;
using Antmicro.Renode.Core;
using Antmicro.Renode.Logging;
using Antmicro.Renode.Peripherals.Bus;

namespace Antmicro.Renode.Peripherals.IRQControllers
{
    public class STM32H7_EXTI_SYSCFG : IDoubleWordPeripheral, IKnownSize, IGPIOReceiver, INumberedGPIOOutput
    {
        public STM32H7_EXTI_SYSCFG()
        {
            var outputs = new Dictionary<int, IGPIO>();
            for(var i = 0; i < Outputs; i++)
            {
                outputs[i] = new GPIO();
            }
            Connections = outputs;
            Reset();
        }

        public long Size => 0x800;
        public IReadOnlyDictionary<int, IGPIO> Connections { get; }

        /// Edges on the selected pin of each line since reset (enabled edges or not).
        public ulong Edges(int line) => edges[line];

        public void Reset()
        {
            rtsr = ftsr = pr = 0;
            imr = ImrReset;
            exticr = new uint[4];
            syscfg = new Dictionary<long, uint>();
            level = new bool[Ports * Lines];
            edges = new ulong[Lines];
            Update();
        }

        public void OnGPIO(int number, bool value)
        {
            if(number < 0 || number >= level.Length || level[number] == value)
            {
                return;
            }
            level[number] = value;
            var line = number % Lines;
            if(Port(line) != number / Lines)
            {
                return;
            }
            ++edges[line];
            var bit = 1u << line;
            if((value && (rtsr & bit) != 0) || (!value && (ftsr & bit) != 0))
            {
                pr |= bit;
            }
            Update();
        }

        public uint ReadDoubleWord(long offset)
        {
            switch(offset)
            {
                case 0x00: return rtsr;
                case 0x04: return ftsr;
                case 0x08: return 0;     // SWIER1
                case 0x80: return imr;   // CPUIMR1
                case 0x88: return pr;    // CPUPR1
                case 0x408: case 0x40C: case 0x410: case 0x414: return exticr[(offset - 0x408) / 4];
                case 0x420: return Syscfg(offset) | CccsrReady;  // CCCSR: compensation cell ready
                default:
                    if(offset >= 0x400)
                    {
                        return Syscfg(offset);
                    }
                    return 0;
            }
        }

        public void WriteDoubleWord(long offset, uint value)
        {
            switch(offset)
            {
                case 0x00: rtsr = value & LineMask; break;
                case 0x04: ftsr = value & LineMask; break;
                case 0x08: pr |= value & LineMask; break;  // SWIER1: software trigger
                case 0x80: imr = value; break;  // lines 16 and up: kept, not modelled
                case 0x88: pr &= ~value; break;
                case 0x408: case 0x40C: case 0x410: case 0x414: exticr[(offset - 0x408) / 4] = value & 0xFFFF; break;
                default:
                    if(offset >= 0x400)
                    {
                        syscfg[offset] = value;
                    }
                    else if(offset != 0x84 && offset != 0x0C)  // CPUEMR1, D3PMR1: events not modelled
                    {
                        this.Log(LogLevel.Warning, "write 0x{0:X} to unmodelled EXTI offset 0x{1:X}", value, offset);
                    }
                    break;
            }
            Update();
        }

        private uint Syscfg(long offset) => syscfg.TryGetValue(offset, out var v) ? v : 0;

        private int Port(int line) => (int)((exticr[line / 4] >> (4 * (line % 4))) & 0xF);

        private void Update()
        {
            var pending = pr & imr;
            for(var i = 0; i < 5; i++)
            {
                Connections[i].Set((pending & (1u << i)) != 0);
            }
            Connections[5].Set((pending & 0x03E0) != 0);  // EXTI9_5
            Connections[6].Set((pending & 0xFC00) != 0);  // EXTI15_10
        }

        private const int Lines = 16, Ports = 11, Outputs = 7;
        private const uint LineMask = 0xFFFF, CccsrReady = 1u << 8, ImrReset = 0xFFC00000;  // CPUIMR1 reset: SVD v2.4
        private uint rtsr, ftsr, pr, imr;
        private uint[] exticr;
        private Dictionary<long, uint> syscfg;
        private bool[] level;
        private ulong[] edges;
    }
}
