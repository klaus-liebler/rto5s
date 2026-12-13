// SPDX-License-Identifier: EUPL-1.2
//
// STM32H743 DMAMUX1, the request router in front of DMA1/DMA2 (RM0433 chapter DMAMUX; registers and
// bits: SVD STM32H743 v2.4; request numbers: ST's stm32h7xx_ll_dmamux.h LL_DMAMUX1_REQ_*), for
// Renode. Compiled at run time by fcu_rev3.resc:
//   dmamux1: DMA.STM32H7_DMAMUX @ sysbus 0x40020800
//       [0-7] -> dma1@[0-7]          // channel c: DMA1 stream c (channels 8-15: DMA2 streams 0-7)
//   tim2:
//       DmaUpdate -> dmamux1@22      // input = the request number (TIM2_UP = 22)
//
// As on the STM32H743: CxCR.DMAREQ_ID (bits 0-6) connects request input n to channel x; a channel
// passes the level of its request to its output, i.e. to the stream of the same number.
// Not modelled: synchronization (SE, SYNC_ID, NBREQ), event generation (EGE), the request
// generators (RGxCR), overrun flags (CSR/CFR).
using System.Collections.Generic;
using Antmicro.Renode.Core;
using Antmicro.Renode.Logging;
using Antmicro.Renode.Peripherals.Bus;

namespace Antmicro.Renode.Peripherals.DMA
{
    public class STM32H7_DMAMUX : IDoubleWordPeripheral, IKnownSize, IGPIOReceiver, INumberedGPIOOutput
    {
        public STM32H7_DMAMUX()
        {
            var outputs = new Dictionary<int, IGPIO>();
            for(var i = 0; i < Channels; i++)
            {
                outputs[i] = new GPIO();
            }
            Connections = outputs;
            Reset();
        }

        public long Size => 0x400;
        public IReadOnlyDictionary<int, IGPIO> Connections { get; }

        public void Reset()
        {
            ccr = new uint[Channels];
            level = new bool[RequestCount];
            foreach(var o in Connections.Values)
            {
                o.Set(false);
            }
        }

        public void OnGPIO(int number, bool value)
        {
            if(number <= 0 || number >= RequestCount)
            {
                return;
            }
            level[number] = value;
            for(var c = 0; c < Channels; c++)
            {
                if(Request(c) == number)
                {
                    Connections[c].Set(value);
                }
            }
        }

        public uint ReadDoubleWord(long offset)
        {
            if(offset >= 0 && offset < 4 * Channels)
            {
                return ccr[offset / 4];
            }
            return 0;  // CSR, CFR, RGxCR, RGSR: not modelled
        }

        public void WriteDoubleWord(long offset, uint value)
        {
            if(offset >= 0 && offset < 4 * Channels)
            {
                var c = (int)(offset / 4);
                ccr[c] = value;
                if((value & ~DmareqIdMask) != 0)
                {
                    this.Log(LogLevel.Warning, "channel {0}: synchronization/events 0x{1:X} not modelled", c, value);
                }
                Connections[c].Set(Request(c) != 0 && level[Request(c)]);
                return;
            }
            if(value != 0)
            {
                this.Log(LogLevel.Warning, "write 0x{0:X} to unmodelled offset 0x{1:X}", value, offset);
            }
        }

        private int Request(int channel) => (int)(ccr[channel] & DmareqIdMask);

        private const int Channels = 16, RequestCount = 128;
        private const uint DmareqIdMask = 0x7F;
        private uint[] ccr;
        private bool[] level;
    }
}
