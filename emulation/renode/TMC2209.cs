// SPDX-License-Identifier: MIT
//
// Trinamic (ADI) TMC2209 stepper drivers on one single-wire UART (datasheet rev. 1.09), with the
// axes they move, for Renode. One instance is the line with its drivers (nodes); compiled at run
// time by fcu_rev3.resc:
//   tmc: Sensors.TMC2209 @ gpioPortD 6     // registered at the DIAG pin of driver 0: sysbus.gpioPortD.tmc
//       uart: uart5                        // the MCU's UART on the line (TX and RX on one wire)
//       nodes: "2,0"                       // UART node addresses (MS1/MS2) of driver 0, 1, ...
//       startPosition: 1600                // microsteps (1/16) from the negative end stop, every axis
//       0 -> gpioPortD@6                   // DIAG of driver 0 (push-pull)
//       1 -> gpioPortE@4                   // DIAG of driver 1
//   tim2: Ch1 -> tmc@0                     // input 2i: STEP of driver i, 2i+1: DIR, 8: EN (all drivers)
//   gpioPortD: 5 -> tmc@1 ...
//
// The line, as the datasheet describes it (4.1): write datagrams (sync 0x05, node, register | 0x80,
// 4 data bytes MSB first, CRC-8 x^8+x^2+x+1) and read requests (sync, node, register, CRC) answered
// by the addressed driver (sync, 0xFF, register, 4 data bytes, CRC); TX and RX share the wire, so
// every byte the MCU sends comes back first (the echo). A bad CRC or another node: no answer.
// Registers: GCONF, GSTAT (reset flag after power-on, write 1 to clear), IFCNT (counts writes),
// IOIN (VERSION 0x21), IHOLD_IRUN, TPOWERDOWN, TPWMTHRS, TCOOLTHRS, VACTUAL, SGTHRS, SG_RESULT,
// COOLCONF, CHOPCONF (reset 0x10000053), DRV_STATUS (no errors), PWMCONF (reset 0xC10D0024) keep or
// report what the axis does; others read 0.
//
// The axis (the plant: no physics beyond this): position in 1/256 steps, from 0 (the negative end
// stop) to travelSteps full steps (the positive end stop). It moves with every STEP edge (DEDGE: both
// edges) in the DIR direction (high: positive) and with VACTUAL (v = VACTUAL x 12 MHz / 2^24
// microsteps of MRES per second), while EN is low; GCONF.shaft inverts both. VACTUAL's direction as
// measured on the FCU revision 3 board: with DIR low, a negative VACTUAL moves the way of positive
// steps (VACTUAL's sign is opposite to the STEP/DIR direction). With DIR high the model assumes the
// pin flips it (positive VACTUAL = positive steps): not measured, the datasheet speaks of VACTUAL's
// sign only - the FCU firmware drives DIR low for its homing. At an end stop the motor stalls:
// SG_RESULT reads 0 and - while VACTUAL drives into it and SGTHRS is set - DIAG is high; otherwise
// SG_RESULT reads 400.
// Readable in the monitor: tmc Position 0 (microsteps of MRES), tmc AtEndStop 0, tmc SetPosition 0 3200.
using System;
using System.Collections.Generic;
using System.Linq;
using Antmicro.Renode.Core;
using Antmicro.Renode.Logging;
using Antmicro.Renode.Peripherals.Timers;
using Antmicro.Renode.Peripherals.UART;
using Antmicro.Renode.Time;

namespace Antmicro.Renode.Peripherals.Sensors
{
    public class TMC2209 : IPeripheral, IGPIOReceiver, INumberedGPIOOutput
    {
        public TMC2209(IMachine machine, IUART uart, string nodes = "0", int startPosition = 1600, int travelSteps = 20000)
        {
            line = uart;
            line.CharReceived += OnLine;  // a byte the MCU sends
            nodeAddress = nodes.Split(',').Select(s => int.Parse(s.Trim())).ToArray();
            this.startPosition = startPosition;
            this.travelSteps = travelSteps;
            driver = nodeAddress.Select(_ => new Driver()).ToArray();
            var diag = new Dictionary<int, IGPIO>();
            for(var i = 0; i < driver.Length; i++)
            {
                diag[i] = new GPIO();
            }
            Connections = diag;
            motion = new LimitTimer(machine.ClockSource, 1000000, this, "motion", limit: TickMicroseconds, direction: Direction.Ascending,
                                    enabled: true, workMode: WorkMode.Periodic, eventEnabled: true, autoUpdate: true);
            motion.LimitReached += Tick;
            Reset();
        }

        public IReadOnlyDictionary<int, IGPIO> Connections { get; }

        /// Position of axis `index` in microsteps of its MRES (0: at the negative end stop).
        public int Position(int index) => (int)(driver[index].Position256 / (256 / driver[index].Microsteps));

        /// Sets the position of axis `index` in microsteps of its MRES (the plant moved by hand).
        public void SetPosition(int index, int microsteps)
        {
            var d = driver[index];
            d.Position256 = Math.Max(0, Math.Min((double)travelSteps * 256, microsteps * (256.0 / d.Microsteps)));
            UpdateDiag();
        }

        public bool AtEndStop(int index) => AtNegativeEnd(driver[index]) || AtPositiveEnd(driver[index]);
        public bool Enabled => !enablePin;
        /// Microsteps per full step (MRES) of axis `index`.
        public int Microsteps(int index) => driver[index].Microsteps;
        /// Internal step generator speed of axis `index` in microsteps per second, positive towards the
        /// positive end stop (0: STEP/DIR control).
        public double Velocity(int index) => driver[index].VactualMicrosteps * (dirLevel[index] ? 1 : -1);

        public void Reset()
        {
            rx.Clear();
            foreach(var d in driver)
            {
                d.Reset(startPosition);
            }
            stepLevel = new bool[driver.Length];
            dirLevel = new bool[driver.Length];
            enablePin = true;  // EN pulled up: disabled until the MCU drives it low
            UpdateDiag();
        }

        private void OnLine(byte value)
        {
            line.WriteChar(value);  // the echo: TX and RX share the wire
            if(rx.Count == 0 && value != Sync)
            {
                return;  // not a datagram start
            }
            rx.Add(value);
            if(rx.Count == 4 && (rx[2] & 0x80) == 0)
            {
                ReadRequest();
                rx.Clear();
            }
            else if(rx.Count == 8)
            {
                WriteDatagram();
                rx.Clear();
            }
        }

        public void OnGPIO(int number, bool value)
        {
            if(number == EnInput)
            {
                enablePin = value;
                return;
            }
            var i = number / 2;
            if(i < 0 || i >= driver.Length)
            {
                return;
            }
            if(number % 2 == 1)
            {
                dirLevel[i] = value;
                UpdateDiag();  // DIR also turns VACTUAL's direction
                return;
            }
            if(stepLevel[i] == value)
            {
                return;
            }
            stepLevel[i] = value;
            var d = driver[i];
            // DEDGE: both edges step; without it only the rising edge
            if(!enablePin && ((d.Chopconf & ChopconfDedge) != 0 || value))
            {
                var forward = dirLevel[i] ^ ((d.Gconf & GconfShaft) != 0);
                Move(d, (forward ? 1 : -1) * (256.0 / d.Microsteps));
                UpdateDiag();
            }
        }

        private void ReadRequest()
        {
            if(Crc(rx, 3) != rx[3])
            {
                this.Log(LogLevel.Warning, "read request with a bad CRC");
                return;
            }
            var i = Array.IndexOf(nodeAddress, (int)rx[1]);
            if(i < 0)
            {
                return;
            }
            var reg = rx[2];
            var value = Read(driver[i], reg);
            var reply = new List<byte> { Sync, 0xFF, reg, (byte)(value >> 24), (byte)(value >> 16), (byte)(value >> 8), (byte)value };
            reply.Add(Crc(reply, 7));
            foreach(var b in reply)
            {
                line.WriteChar(b);
            }
        }

        private void WriteDatagram()
        {
            if(Crc(rx, 7) != rx[7])
            {
                this.Log(LogLevel.Warning, "write datagram with a bad CRC");
                return;
            }
            var i = Array.IndexOf(nodeAddress, (int)rx[1]);
            if(i < 0)
            {
                return;
            }
            var d = driver[i];
            var reg = rx[2] & 0x7F;
            var value = ((uint)rx[3] << 24) | ((uint)rx[4] << 16) | ((uint)rx[5] << 8) | rx[6];
            d.Ifcnt = (d.Ifcnt + 1) & 0xFF;
            switch(reg)
            {
                case Gconf: d.Gconf = value & 0x3FF; break;
                case Gstat: d.Gstat &= ~(value & 7); break;
                case Vactual: d.Vactual = value & 0xFFFFFF; break;
                case Chopconf: d.Chopconf = value; break;
                default: d.Registers[reg] = value; break;
            }
            UpdateDiag();
        }

        private uint Read(Driver d, byte reg)
        {
            switch(reg)
            {
                case Gconf: return d.Gconf;
                case Gstat: return d.Gstat;
                case Ifcnt: return d.Ifcnt;
                case Ioin: return (uint)Version << 24 | (enablePin ? 1u : 0u);
                case Vactual: return d.Vactual;
                case SgResult: return AtNegativeEnd(d) || AtPositiveEnd(d) ? 0u : SgResultFree;
                case Chopconf: return d.Chopconf;
                case DrvStatus: return 0;
                case Pwmconf: return d.Registers.TryGetValue(Pwmconf, out var p) ? p : PwmconfReset;
                default: return d.Registers.TryGetValue(reg, out var v) ? v : 0u;
            }
        }

        private void Tick()
        {
            if(enablePin)
            {
                return;
            }
            for(var i = 0; i < driver.Length; i++)
            {
                var d = driver[i];
                var v = Velocity(i);
                if(v != 0)
                {
                    Move(d, v * (256.0 / d.Microsteps) * TickMicroseconds / 1e6);
                }
            }
            UpdateDiag();
        }

        private static bool AtNegativeEnd(Driver d) => d.Position256 <= 0;
        private bool AtPositiveEnd(Driver d) => d.Position256 >= (double)travelSteps * 256;

        private void Move(Driver d, double delta256)
        {
            d.Position256 = Math.Max(0, Math.Min((double)travelSteps * 256, d.Position256 + delta256));
        }

        private void UpdateDiag()
        {
            for(var i = 0; i < driver.Length; i++)
            {
                var d = driver[i];
                var sgthrs = d.Registers.TryGetValue(Sgthrs, out var t) ? t : 0;
                var v = Velocity(i);
                var stall = !enablePin && sgthrs != 0 && ((AtNegativeEnd(d) && v < 0) || (AtPositiveEnd(d) && v > 0));
                Connections[i].Set(stall);
            }
        }

        private static byte Crc(IList<byte> bytes, int count)
        {
            byte crc = 0;
            for(var i = 0; i < count; i++)
            {
                var b = bytes[i];
                for(var j = 0; j < 8; j++)
                {
                    crc = ((crc >> 7) ^ (b & 0x01)) != 0 ? (byte)((crc << 1) ^ 0x07) : (byte)(crc << 1);
                    b >>= 1;
                }
            }
            return crc;
        }

        private class Driver
        {
            public uint Gconf, Gstat, Ifcnt, Vactual, Chopconf;
            public double Position256;
            public readonly Dictionary<int, uint> Registers = new Dictionary<int, uint>();

            public int Microsteps => 256 >> (int)Math.Min(8, (Chopconf >> 24) & 0xF);
            /// VACTUAL as microsteps (of MRES) per second, signed, with GCONF.shaft (the motion: Velocity()).
            public double VactualMicrosteps
            {
                get
                {
                    var raw = (int)(Vactual << 8) >> 8;  // 24-bit two's complement
                    var v = raw * ClockHz / (double)(1 << 24);
                    return (Gconf & GconfShaft) != 0 ? -v : v;
                }
            }

            public void Reset(int startMicrosteps)
            {
                Gconf = Ifcnt = Vactual = 0;
                Gstat = 1;  // reset flag
                Chopconf = ChopconfReset;
                Registers.Clear();
                Position256 = startMicrosteps * (256.0 / 16);
            }
        }

        private const byte Sync = 0x05, Version = 0x21;
        private const int Gconf = 0x00, Gstat = 0x01, Ifcnt = 0x02, Ioin = 0x06, Vactual = 0x22, Sgthrs = 0x40, SgResult = 0x41,
                          Chopconf = 0x6C, DrvStatus = 0x6F, Pwmconf = 0x70;
        private const uint GconfShaft = 1u << 3, ChopconfDedge = 1u << 29, ChopconfReset = 0x10000053, PwmconfReset = 0xC10D0024,
                           SgResultFree = 400;
        private const double ClockHz = 12000000;
        private const int EnInput = 8, TickMicroseconds = 1000;

        private readonly IUART line;
        private readonly int[] nodeAddress;
        private readonly int startPosition, travelSteps;
        private readonly Driver[] driver;
        private readonly LimitTimer motion;
        private readonly List<byte> rx = new List<byte>();
        private bool[] stepLevel, dirLevel;
        private bool enablePin;
    }
}
