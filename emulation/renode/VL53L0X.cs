// SPDX-License-Identifier: MIT
//
// ST VL53L0X time-of-flight distance sensor as an I2C device for Renode, as far as single ranging
// with the power-on defaults goes (register map: ST's VL53L0X API, vl53l0x_device.h). Compiled at
// run time by fcu_rev3.resc:
//   tof1: Sensors.VL53L0X @ i2c1 0x30
//       distanceMillimeters: 120
// The distance is settable in the monitor (sysbus.i2c1.tof1 DistanceMillimeters 300).
//   * IDENTIFICATION_MODEL_ID (0xC0) reads 0xEE
//   * SYSRANGE_START (0x00) = 1 starts a measurement; RESULT_INTERRUPT_STATUS (0x13) reads 0x04
//     ("new sample ready") once it is done - after measureMicroseconds (default 30 ms); RESULT_RANGE
//     (0x1E, 16 bit, MSB first) holds the distance
//   * SYSTEM_INTERRUPT_CLEAR (0x0B) clears the status
//   * a write sets the register pointer (1 byte) and the registers from there (auto-increment); a
//     read returns the registers from the pointer on; other registers keep what is written
using System;
using System.Collections.Generic;
using Antmicro.Renode.Core;
using Antmicro.Renode.Peripherals.I2C;
using Antmicro.Renode.Peripherals.Timers;
using Antmicro.Renode.Time;

namespace Antmicro.Renode.Peripherals.Sensors
{
    public class VL53L0X : II2CPeripheral
    {
        public VL53L0X(IMachine machine, int distanceMillimeters = 500, int measureMicroseconds = 30000)
        {
            DistanceMillimeters = distanceMillimeters;
            MeasureMicroseconds = measureMicroseconds;
            measurement = new LimitTimer(machine.ClockSource, 1000000, this, "measurement", limit: 1, direction: Direction.Ascending,
                                         enabled: false, workMode: WorkMode.OneShot, eventEnabled: true);
            measurement.LimitReached += () =>
            {
                range = pending;
                status = NewSampleReady;
            };
            Reset();
        }

        public int DistanceMillimeters { get; set; }
        public int MeasureMicroseconds { get; set; }
        /// Measurements started since reset.
        public ulong Measurements { get; private set; }

        public void Reset()
        {
            registers.Clear();
            measurement.Enabled = false;
            pointer = 0;
            status = 0;
            range = 0;
            Measurements = 0;
        }

        public void Write(byte[] data)
        {
            if(data.Length == 0)
            {
                return;
            }
            pointer = data[0];
            for(var i = 1; i < data.Length; i++)
            {
                var reg = (byte)(pointer + i - 1);
                registers[reg] = data[i];
                if(reg == SysrangeStart && (data[i] & 1) != 0)
                {
                    Start();
                }
                if(reg == SystemInterruptClear && data[i] != 0)
                {
                    status = 0;
                }
            }
        }

        public byte[] Read(int count = 1)
        {
            var r = new byte[Math.Max(count, 0)];
            for(var i = 0; i < r.Length; i++)
            {
                r[i] = Register((byte)(pointer + i));
            }
            return r;
        }

        public void FinishTransmission()
        {
        }

        private void Start()
        {
            ++Measurements;
            status = 0;
            pending = (ushort)Math.Max(0, Math.Min(0xFFFF, DistanceMillimeters));
            measurement.Enabled = false;
            measurement.Value = 0;
            measurement.Limit = (ulong)Math.Max(1, MeasureMicroseconds);
            measurement.Enabled = true;
        }

        private byte Register(byte reg)
        {
            switch(reg)
            {
                case ModelId: return 0xEE;
                case ResultInterruptStatus: return status;
                case ResultRange: return (byte)(range >> 8);
                case ResultRange + 1: return (byte)range;
                default: return registers.TryGetValue(reg, out var v) ? v : (byte)0;
            }
        }

        private const byte SysrangeStart = 0x00, SystemInterruptClear = 0x0B, ResultInterruptStatus = 0x13, ResultRange = 0x1E,
                           ModelId = 0xC0, NewSampleReady = 0x04;

        private readonly LimitTimer measurement;
        private readonly Dictionary<byte, byte> registers = new Dictionary<byte, byte>();
        private byte pointer, status;
        private ushort range, pending;
    }
}
