// SPDX-License-Identifier: EUPL-1.2
//
// WCH CH224Q USB-PD sink controller, its I2C interface (datasheet CH224DS1-EN V2.0, 5.2.3), for Renode.
// Compiled at run time by fcu_rev3.resc:
//   usbpd: Sensors.CH224Q @ i2c3 0x22
//       status: 0x08                  // register 0x09: PD handshaken
//       currentMilliamps: 3000        // register 0x50 (50 mA steps)
// The adapter side is settable in the monitor (sysbus.i2c3.usbpd Status 0x28, CurrentMilliamps 5000).
//   * a write sets the register pointer (1 byte) and the registers from there; a read returns the
//     registers from the pointer on (continuous reads, as the CH224Q allows)
//   * 0x09 status and 0x50 current: read only, what is set; 0x0A voltage request, 0x51/0x52 AVS,
//     0x53 PPS: write only, kept (VoltageRequest shows the last request); 0x60..0x8F the power data
//     (SetPowerData), zero by default
// Not modelled: the negotiation itself (a request changes no voltage: the INA226 model's bus voltage is
// set separately), the CFG pins.
using System;
using System.Collections.Generic;
using Antmicro.Renode.Peripherals.I2C;

namespace Antmicro.Renode.Peripherals.Sensors
{
    public class CH224Q : II2CPeripheral
    {
        public CH224Q(int status = 0x08, int currentMilliamps = 3000)
        {
            Status = status;
            CurrentMilliamps = currentMilliamps;
            Reset();
        }

        /// Register 0x09: bit 0 BC, 1 QC2, 2 QC3, 3 PD, 4 EPR handshaken, 5 EPR offered, 6 AVS offered.
        public int Status { get; set; }
        /// The PD contract's maximum current (register 0x50 in 50 mA steps).
        public int CurrentMilliamps { get; set; }
        /// The last value written to the voltage request register 0x0A (0 = 5 V .. 4 = 20 V, 6 PPS, 7 AVS).
        public int VoltageRequest => written.TryGetValue(VoltageRegister, out var v) ? v : 0;

        /// The adapter's power data at 0x60.. (up to 48 bytes, e.g. its SRCCAP).
        public void SetPowerData(byte[] data)
        {
            for(var i = 0; i < PowerDataBytes; i++)
            {
                powerData[i] = data != null && i < data.Length ? data[i] : (byte)0;
            }
        }

        public void Reset()
        {
            written.Clear();
            pointer = 0;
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
                written[(byte)(pointer + i - 1)] = data[i];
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

        private byte Register(byte reg)
        {
            if(reg == StatusRegister) return (byte)Status;
            if(reg == CurrentRegister) return (byte)Math.Min(255, Math.Max(0, CurrentMilliamps / 50));
            if(reg >= PowerData && reg < PowerData + PowerDataBytes) return powerData[reg - PowerData];
            return 0;  // write-only registers read 0
        }

        private const byte StatusRegister = 0x09, VoltageRegister = 0x0A, CurrentRegister = 0x50, PowerData = 0x60;
        private const int PowerDataBytes = 0x30;

        private readonly Dictionary<byte, byte> written = new Dictionary<byte, byte>();
        private readonly byte[] powerData = new byte[PowerDataBytes];
        private byte pointer;
    }
}
