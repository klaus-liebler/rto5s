// SPDX-License-Identifier: MIT
//
// ams TCS34725 colour sensor (datasheet DS000390) as an I2C device for Renode. Compiled at run time
// by fcu_rev3.resc:
//   color: Sensors.TCS34725 @ i2c1 0x29
// The four counts are settable in the monitor (sysbus.i2c1.color Red 1200, Green, Blue, Clear).
//   * the command byte (bit 7 set) selects the register (bits 0-4), bits 5-6 = 01 auto-increment
//   * ID (0x12) reads 0x44
//   * ENABLE (0x00), ATIME (0x01), CONTROL (0x0F) and the others keep what is written
//   * CDATAL..BDATAH (0x14..0x1B, little-endian): the counts, while ENABLE has PON and AEN set (else 0);
//     STATUS (0x13).AVALID then reads 1
// Not modelled: integration time (the counts are there at once), interrupts and persistence, wait time.
using System;
using System.Collections.Generic;
using Antmicro.Renode.Peripherals.I2C;

namespace Antmicro.Renode.Peripherals.Sensors
{
    public class TCS34725 : II2CPeripheral
    {
        public TCS34725(int clear = 0, int red = 0, int green = 0, int blue = 0)
        {
            Clear = clear;
            Red = red;
            Green = green;
            Blue = blue;
            Reset();
        }

        public int Clear { get; set; }
        public int Red { get; set; }
        public int Green { get; set; }
        public int Blue { get; set; }

        public void Reset()
        {
            registers.Clear();
            pointer = 0;
            increment = false;
        }

        public void Write(byte[] data)
        {
            if(data.Length == 0)
            {
                return;
            }
            if((data[0] & Command) != 0)
            {
                pointer = (byte)(data[0] & 0x1F);
                increment = (data[0] & 0x60) == AutoIncrement;
            }
            for(var i = 1; i < data.Length; i++)
            {
                registers[pointer] = data[i];
                if(increment) pointer = (byte)((pointer + 1) & 0x1F);
            }
        }

        public byte[] Read(int count = 1)
        {
            var r = new byte[Math.Max(count, 0)];
            for(var i = 0; i < r.Length; i++)
            {
                r[i] = Register(pointer);
                if(increment) pointer = (byte)((pointer + 1) & 0x1F);
            }
            return r;
        }

        public void FinishTransmission()
        {
        }

        private bool Measuring => registers.TryGetValue(Enable, out var e) && (e & (Pon | Aen)) == (Pon | Aen);

        private byte Register(byte reg)
        {
            switch(reg)
            {
                case Id: return 0x44;
                case Status: return (byte)(Measuring ? 1 : 0);
            }
            if(reg >= Cdatal && reg <= Cdatal + 7)
            {
                if(!Measuring) return 0;
                var counts = new[] { Clear, Red, Green, Blue };
                var v = (ushort)Math.Max(0, Math.Min(0xFFFF, counts[(reg - Cdatal) / 2]));
                return (reg - Cdatal) % 2 == 0 ? (byte)v : (byte)(v >> 8);
            }
            return registers.TryGetValue(reg, out var x) ? x : (byte)0;
        }

        private const byte Command = 0x80, AutoIncrement = 0x20;
        private const byte Enable = 0x00, Status = 0x13, Id = 0x12, Cdatal = 0x14, Pon = 0x01, Aen = 0x02;

        private readonly Dictionary<byte, byte> registers = new Dictionary<byte, byte>();
        private byte pointer;
        private bool increment;
    }
}
