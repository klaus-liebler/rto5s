// SPDX-License-Identifier: EUPL-1.2
//
// Nooploop TOFSense-F/F2 laser rangefinder (Waveshare TOF Laser Range Sensor Mini = TOFSense-F2 Mini)
// in I2C mode as an I2C device for Renode (protocol NLink_TOFSense_IIC_Frame0, TOFSense-F User Manual
// V2.0, 7.3.4). Compiled at run time by fcu_rev3.resc:
//   tof1: Sensors.TOFSenseF @ i2c4 0x09
//       id: 1
//       distanceMillimeters: 100
// The module measures by itself: the registers always hold the current values, settable in the monitor
// (sysbus.i2c4.tof1 DistanceMillimeters 300, Valid false, SignalStrength 50).
//   * 32-bit registers, little-endian: 0x00 product version, 0x04 hardware/bootloader version, 0x08
//     firmware version, 0x0C [2:0] interface mode (3 = I2C) [15:8] ID, 0x20 system time (ms),
//     0x24 distance (mm), 0x28 [15:0] distance status (1 = valid) [31:16] signal strength,
//     0x2C [7:0] range precision (cm) [23:8] refresh rate (Hz) [31:24] filter factor
//   * a write sets the register pointer (first byte); a read returns the bytes from the pointer on
//     (auto-increment, also across a STOP between the write and the read); unmapped bytes read 0xFF
//   * writes to the registers are not modelled (the firmware only reads)
using System;
using Antmicro.Renode.Core;
using Antmicro.Renode.Peripherals.I2C;

namespace Antmicro.Renode.Peripherals.Sensors
{
    public class TOFSenseF : II2CPeripheral
    {
        public TOFSenseF(IMachine machine, int id = 0, int distanceMillimeters = 500, int signalStrength = 1000, bool valid = true)
        {
            this.machine = machine;
            Id = id;
            DistanceMillimeters = distanceMillimeters;
            SignalStrength = signalStrength;
            Valid = valid;
            Reset();
        }

        public int Id { get; set; }
        public int DistanceMillimeters { get; set; }
        public int SignalStrength { get; set; }
        public bool Valid { get; set; }
        /// Reads of the distance register since reset.
        public ulong DistanceReads { get; private set; }

        public void Reset()
        {
            pointer = 0;
            DistanceReads = 0;
        }

        public void Write(byte[] data)
        {
            if(data.Length > 0)
            {
                pointer = data[0];
            }
        }

        public byte[] Read(int count = 1)
        {
            if(pointer == Distance)
            {
                ++DistanceReads;
            }
            var r = new byte[Math.Max(count, 0)];
            for(var i = 0; i < r.Length; i++)
            {
                r[i] = Register((byte)(pointer + i));
            }
            pointer = (byte)(pointer + r.Length);
            return r;
        }

        public void FinishTransmission()
        {
        }

        private byte Register(byte address)
        {
            var word = Word((byte)(address & ~3));
            return word.HasValue ? (byte)(word.Value >> (8 * (address & 3))) : (byte)0xFF;
        }

        private uint? Word(byte address)
        {
            switch(address)
            {
                case 0x00: return 0x0001;  // product version
                case 0x04: return 0x0001_0001;  // bootloader, hardware version
                case 0x08: return 0x0001_0109;  // firmware 1.1.9
                case Config: return InterfaceI2c | ((uint)(Id & 0xFF) << 8) | (1u << 3);  // query output
                case 0x20: return (uint)(machine.ElapsedVirtualTime.TimeElapsed.TotalMicroseconds / 1000);
                case Distance: return (uint)Math.Max(0, DistanceMillimeters);
                case Status: return (Valid ? 1u : 0u) | ((uint)Math.Max(0, Math.Min(0xFFFF, SignalStrength)) << 16);
                case 0x2C: return 1u | (50u << 8) | (5u << 24);  // 1 cm, 50 Hz, filter 5
                default: return null;
            }
        }

        private const byte Config = 0x0C, Distance = 0x24, Status = 0x28;
        private const uint InterfaceI2c = 3;

        private readonly IMachine machine;
        private byte pointer;
    }
}
