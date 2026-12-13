// SPDX-License-Identifier: EUPL-1.2
//
// STM32 true random number generator (RM0433 chapter "True random number generator": CR, SR, DR;
// the H5's and G4's RNG has the same three registers, rtos/port/stm32/rng.hpp) for Renode, used
// instead of Renode's own STM32_RNG: that model returns 31-bit values (bit 31 is never set), which
// the hardware test (apps/hwtest, case rng: no stuck bit) rightly reports. Compiled at run time by
// stm32h743.resc and fcu_rev3.resc, used by stm32h743.repl:
//   rng: Miscellaneous.STM32_TRNG @ sysbus 0x48021800
//       -> nvic@80
//
//   CR   RNGEN (bit 2), IE (bit 3), CED (bit 5): read back as written
//   SR   DRDY (bit 0) while RNGEN is set; CECS, SECS, CEIS, SEIS stay 0 (no clock or seed error)
//   DR   32 pseudo-random bits per read (fixed seed: runs repeat)
// IRQ: IE and DRDY.
using System;
using Antmicro.Renode.Core;
using Antmicro.Renode.Peripherals.Bus;

namespace Antmicro.Renode.Peripherals.Miscellaneous
{
    public class STM32_TRNG : IDoubleWordPeripheral, IKnownSize
    {
        public STM32_TRNG(IMachine machine)
        {
            random = new Random(0x5EED);  // a fixed seed: runs repeat
            IRQ = new GPIO();
            Reset();
        }

        public long Size => 0x400;
        public GPIO IRQ { get; }

        public void Reset()
        {
            cr = 0;
            IRQ.Unset();
        }

        public uint ReadDoubleWord(long offset)
        {
            switch(offset)
            {
            case 0x0:
                return cr;
            case 0x4:
                return Enabled ? 1u : 0u;
            case 0x8:
                if(!Enabled)
                {
                    return 0;
                }
                var bytes = new byte[4];
                random.NextBytes(bytes);
                return BitConverter.ToUInt32(bytes, 0);
            default:
                return 0;
            }
        }

        public void WriteDoubleWord(long offset, uint value)
        {
            if(offset == 0x0)
            {
                cr = value & (RngEn | Ie | Ced);
                IRQ.Set(Enabled && (cr & Ie) != 0);
            }
            // SR: the error flags are never set, nothing to clear
        }

        private bool Enabled => (cr & RngEn) != 0;

        private const uint RngEn = 1u << 2, Ie = 1u << 3, Ced = 1u << 5;
        private readonly Random random;
        private uint cr;
    }
}
