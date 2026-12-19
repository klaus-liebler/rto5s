// SPDX-License-Identifier: MIT
//
// A USART of the STM32 in half-duplex mode with a 1-Wire bus on its TX pin, for Renode: the firmware's
// native 1-Wire master (port/stm32 onewire_usart.hpp) against devices that check the timing.
//   onewire: UART.STM32_OneWireUSART @ sysbus 0x40005000
//       frequency: 125000000            // kernel clock
//       firstGeneration: false          // true: SR/DR register layout and CRL/CRH GPIO (STM32F1)
//       gpio: gpioPortC                 // the TX pin, whose mode registers the model watches: in a
//                                       // platform description loaded after the GPIO port's
//       gpioPin: 12
//       alternateFunction: 8            // expected AFR value (ignored with firstGeneration)
//       IRQ -> nvic@62
//       RxDma -> gpdma1@29
//       TxDma -> gpdma1@30
//
// Renode's own USART models have no DMA requests, no bit timing and no wire. This one has
//   * registers as in the SVDs: CR1 (UE, RE, TE, TCIE, RXNEIE, TXEIE), CR2 (stored), CR3 (HDSEL, DMAR,
//     DMAT), BRR; ISR/ICR/RDR/TDR or SR/DR with TXE, TC, RXNE, ORE, FE. 8N1, no FIFO, 16x oversampling
//   * frames with their real length (BRR kernel clocks per bit). After TE the transmitter first sends an
//     idle frame. RXNE comes in the middle of the stop bit, TC at its end when no byte follows
//   * DMA requests as levels: TXE & DMAT, RXNE & DMAR
//   * the line: wired AND of the transmitter, the devices and the pull-up resistor. The receiver hears
//     the line, sampled in the middle of each bit
// What the firmware writes to the GPIO port is recorded on the way (Renode's GPIO models do not keep
// OTYPER, for example). The pin must be an open-drain alternate function (with the given number) while the USART sends; a
// push-pull output driving high is the strong pullup.
//
// The bus (times: DS18B20 datasheet, AC electrical characteristics). Counted from the first falling edge
// the line is shorted to ground for 5 ms, then empty; from 20 ms on the devices are there:
//     28-060504030201  DS18B20  external supply   25.0625 degC   presence after 15 us for 60 us
//     28-060504030281  DS18B20  external supply  -10.125 degC    presence after 30 us for 120 us
//     28-860504030201  DS18B20  parasite power   125 degC        presence after 60 us for 240 us
//     3A-665544332211  another family (ROM commands only)
// Each device follows the protocol bit by bit: Search, Read, Match, Skip ROM; Convert T, Write and Read
// Scratchpad, Read Power Supply. It checks every slot: low 1..15 us for a 1 and for reading, 60..120 us
// for a 0, at least 60 us from falling edge to falling edge and 1 us high in between, 480 us high after a
// reset pulse of 480..960 us. A violation is logged and the device ignores the bus until the next reset,
// so the firmware's test fails. A 0 is held for 16..59 us after the falling edge (tRDV: valid for 15 us).
// The temperature register has 85 degC until a conversion is complete. A conversion takes
// 93.75 ms x 2^(bits - 9). The parasite-powered device converts only if the strong pullup is on 10 us
// after the command's last slot and stays on, with no edge on the line, for the whole conversion; else it
// keeps its old temperature.
// The same bus for the ESP32-S3 is in QEMU: emulation/qemu-esp32/patches (hw/misc/onewire_bus.c).
using System;
using System.Collections.Generic;
using Antmicro.Renode.Core;
using Antmicro.Renode.Logging;
using Antmicro.Renode.Peripherals.Bus;
using Antmicro.Renode.Peripherals.Timers;
using Antmicro.Renode.Time;

namespace Antmicro.Renode.Peripherals.UART
{
    public class STM32_OneWireUSART : IDoubleWordPeripheral, IBytePeripheral, IKnownSize
    {
        public STM32_OneWireUSART(IMachine machine, long frequency, IBusPeripheral gpio, int gpioPin,
                                  bool firstGeneration = false, int alternateFunction = 0)
        {
            this.machine = machine;
            this.frequency = frequency;
            this.gpioPin = gpioPin;
            this.firstGeneration = firstGeneration;
            this.alternateFunction = alternateFunction;
            IRQ = new GPIO();
            RxDma = new GPIO();
            TxDma = new GPIO();
            frame = OneShot("frame", OnFrame);
            supply = OneShot("supply", OnSupply);
            devices = new[]
            {
                new Device(this, new byte[] { 0x28, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06 }, false, 0x0191, 15, 60, 16),
                new Device(this, new byte[] { 0x28, 0x81, 0x02, 0x03, 0x04, 0x05, 0x06 }, false, 0xFF5E, 30, 120, 30),
                new Device(this, new byte[] { 0x28, 0x01, 0x02, 0x03, 0x04, 0x05, 0x86 }, true, 0x07D0, 60, 240, 45),
                new Device(this, new byte[] { 0x3A, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66 }, false, 0, 30, 110, 59),
            };
            machine.GetSystemBus(this).SetHookBeforePeripheralWrite<uint>(gpio, OnGpioWrite);
            Reset();
        }

        public long Size => 0x400;
        public GPIO IRQ { get; }
        public GPIO RxDma { get; }
        public GPIO TxDma { get; }

        /// Broken timing rules since reset (for the monitor).
        public int Violations { get; private set; }

        public void Reset()
        {
            frame.Enabled = supply.Enabled = false;
            cr1 = cr2 = cr3 = brr = 0;
            phase = Phase.Idle;
            txe = tc = true;
            rxne = ore = fe = preamble = false;
            firstEdge = -1;
            Array.Clear(port, 0, port.Length);
            lows.Clear();
            foreach(var d in devices)
            {
                d.PowerOn();
            }
            Violations = 0;
            Update();
        }

        // ---- registers ---------------------------------------------------------------------------

        public uint ReadDoubleWord(long offset)
        {
            switch(Register(offset))
            {
                case Reg.Cr1: return cr1;
                case Reg.Cr2: return cr2;
                case Reg.Cr3: return cr3;
                case Reg.Brr: return brr;
                case Reg.Status: return Status;
                case Reg.Rdr: return ReadData();
                default: return 0;
            }
        }

        public void WriteDoubleWord(long offset, uint value)
        {
            switch(Register(offset))
            {
                case Reg.Cr1: WriteCr1(value); break;
                case Reg.Cr2: cr2 = value; break;
                case Reg.Cr3: cr3 = value; break;
                case Reg.Brr:
                    if(Enabled) this.Log(LogLevel.Warning, "BRR written while UE = 1");
                    brr = value & 0xFFFF;
                    break;
                case Reg.Status:  // the first generation's SR: TC and RXNE clear by writing 0
                    if(firstGeneration && (value & Tc) == 0) tc = false;
                    if(firstGeneration && (value & Rxne) == 0) rxne = false;
                    break;
                case Reg.Icr:
                    if((value & Tc) != 0) tc = false;
                    if((value & Ore) != 0) ore = false;
                    if((value & Fe) != 0) fe = false;
                    break;
                case Reg.Rdr:  // the first generation's DR
                    if(firstGeneration) WriteData((byte)value);
                    break;
                case Reg.Tdr: WriteData((byte)value); break;
                default:
                    this.Log(LogLevel.Warning, "write 0x{0:X} to unmodelled offset 0x{1:X}", value, offset);
                    break;
            }
            Update();
        }

        public byte ReadByte(long offset) => (byte)ReadDoubleWord(offset);
        public void WriteByte(long offset, byte value) => WriteDoubleWord(offset, value);

        private Reg Register(long offset)
        {
            if(firstGeneration)
            {
                switch(offset)
                {
                    case 0x00: return Reg.Status;
                    case 0x04: return Reg.Rdr;
                    case 0x08: return Reg.Brr;
                    case 0x0C: return Reg.Cr1;
                    case 0x10: return Reg.Cr2;
                    case 0x14: return Reg.Cr3;
                    default: return Reg.None;
                }
            }
            switch(offset)
            {
                case 0x00: return Reg.Cr1;
                case 0x04: return Reg.Cr2;
                case 0x08: return Reg.Cr3;
                case 0x0C: return Reg.Brr;
                case 0x1C: return Reg.Status;
                case 0x20: return Reg.Icr;
                case 0x24: return Reg.Rdr;
                case 0x28: return Reg.Tdr;
                default: return Reg.None;
            }
        }

        private uint Status => (txe ? Txe : 0) | (tc ? Tc : 0) | (rxne ? Rxne : 0) | (ore ? Ore : 0) | (fe ? Fe : 0);

        private void WriteCr1(uint value)
        {
            var wasSending = Enabled && (cr1 & Te) != 0;
            cr1 = value;
            if(!Enabled)
            {
                if(phase != Phase.Idle)
                {
                    this.Log(LogLevel.Warning, "UE = 0 during a frame");
                }
                frame.Enabled = false;
                phase = Phase.Idle;
                txe = tc = true;
                rxne = ore = fe = false;
                return;
            }
            if((cr1 & Te) != 0 && !wasSending)
            {
                preamble = true;  // one idle frame before the first byte
            }
        }

        private uint ReadData()
        {
            rxne = false;
            if(firstGeneration)
            {
                ore = fe = false;
            }
            Update();
            return received;
        }

        private void WriteData(byte value)
        {
            if(!Enabled || (cr1 & Te) == 0 || (cr3 & Hdsel) == 0 || brr < 16)
            {
                this.Log(LogLevel.Warning, "data written without UE, TE, HDSEL or BRR: lost");
                return;
            }
            data = value;
            txe = tc = false;
            if(phase == Phase.Idle)
            {
                phase = Phase.Start;  // the byte moves to the shift register with the next bit clock
                After(preamble ? 10 * BitTime : BitTime / 16);
                preamble = false;
            }
        }

        private void Update()
        {
            TxDma.Set(txe && Enabled && (cr3 & Dmat) != 0);
            RxDma.Set(rxne && (cr3 & Dmar) != 0);
            IRQ.Set((tc && (cr1 & Tcie) != 0) || (rxne && (cr1 & Rxneie) != 0) || (txe && (cr1 & Txeie) != 0));
        }

        // ---- frames ------------------------------------------------------------------------------

        private void OnFrame()
        {
            frame.Enabled = false;
            switch(phase)
            {
                case Phase.Start:
                    StartFrame();
                    break;
                case Phase.Shifting:  // the middle of the stop bit
                    if((cr1 & Re) != 0)
                    {
                        ore |= rxne;
                        if(!rxne) received = shiftIn;
                        fe |= !shiftStop;
                        rxne = true;
                    }
                    phase = Phase.Stop;
                    After(BitTime / 2);
                    break;
                case Phase.Stop:
                    if(txe)
                    {
                        phase = Phase.Idle;
                        tc = true;
                    }
                    else
                    {
                        StartFrame();
                    }
                    break;
            }
            Update();
        }

        private void StartFrame()
        {
            var t0 = Now;
            CheckPin();
            var bits = (uint)data << 1 | 1u << 9;  // start bit, data from bit 0, stop bit
            for(var i = 0; i < 10; i++)
            {
                if((bits >> i & 1) != 0) continue;
                var first = i;
                while((bits >> (i + 1) & 1) == 0) i++;
                MasterLow(t0 + first * BitTime, t0 + (i + 1) * BitTime);
            }
            shiftIn = 0;
            for(var i = 0; i < 8; i++)
            {
                if(!LineLow(t0 + (2 * i + 3) * BitTime / 2)) shiftIn |= (byte)(1 << i);
            }
            shiftStop = !LineLow(t0 + 19 * BitTime / 2);
            txe = true;
            phase = Phase.Shifting;
            After(19 * BitTime / 2);
        }

        private void After(long ns)
        {
            Arm(frame, ns);
        }

        // ---- the pin -----------------------------------------------------------------------------

        /// Every write to the GPIO port: keeps the registers, BSRR and BRR change ODR.
        private uint OnGpioWrite(uint value, long offset)
        {
            var odr = firstGeneration ? 0x0C : 0x14;
            if(offset == odr + 4)
            {
                port[odr / 4] = port[odr / 4] & ~(value >> 16) | value & 0xFFFF;
            }
            else if(offset == odr + (firstGeneration ? 8 : 0x14))
            {
                port[odr / 4] &= ~(value & 0xFFFF);
            }
            else if(offset >= 0 && offset < 4 * port.Length)
            {
                port[offset / 4] = value;
            }
            return value;
        }

        private uint Gpio(int offset) => port[offset / 4];

        private void CheckPin()
        {
            bool ok;
            if(firstGeneration)
            {
                ok = (Nibble & 0xC) == 0xC && (Nibble & 3) != 0;  // CNF 11, an output speed
            }
            else
            {
                ok = (Gpio(0x00) >> (2 * gpioPin) & 3) == 2 && (Gpio(0x04) >> gpioPin & 1) == 1 &&
                     (Gpio(gpioPin < 8 ? 0x20 : 0x24) >> (4 * (gpioPin % 8)) & 0xF) == alternateFunction;
            }
            if(!ok)
            {
                Violation("the pin is no open-drain alternate function of the USART while it sends");
                foreach(var d in devices) d.Ignore();
            }
        }

        private uint Nibble => Gpio(gpioPin < 8 ? 0x00 : 0x04) >> (4 * (gpioPin % 8)) & 0xF;

        private bool StrongPullup
        {
            get
            {
                if(firstGeneration)
                {
                    return (Nibble & 0xC) == 0 && (Nibble & 3) != 0 && (Gpio(0x0C) >> gpioPin & 1) == 1;
                }
                return (Gpio(0x00) >> (2 * gpioPin) & 3) == 1 && (Gpio(0x04) >> gpioPin & 1) == 0 &&
                       (Gpio(0x14) >> gpioPin & 1) == 1;
            }
        }

        private string PinState => firstGeneration ? $"CNF/MODE {Nibble:X}, ODR {Gpio(0x0C) >> gpioPin & 1}"
            : $"MODER {Gpio(0x00) >> (2 * gpioPin) & 3}, OTYPER {Gpio(0x04) >> gpioPin & 1}, ODR {Gpio(0x14) >> gpioPin & 1}";

        // ---- the bus -----------------------------------------------------------------------------

        private void MasterLow(long start, long end)
        {
            if(firstEdge < 0)
            {
                firstEdge = start;
            }
            lows.RemoveAll(l => l.End < start - 2000000);
            lows.Add(new Low { Start = start, End = end });
            if(start < firstEdge + ConnectedAfter)
            {
                return;
            }
            foreach(var d in devices)
            {
                d.Pulse(start, end);
            }
        }

        private bool LineLow(long t)
        {
            if(t < firstEdge + ShortedFor)
            {
                return true;
            }
            return lows.Exists(l => t >= l.Start && t < l.End);
        }

        /// A parasite-powered device converts from `from` on: look at the pin after tSPON, then every 50 us.
        private void NeedSupply(long from)
        {
            Arm(supply, from + SupplyOnWithin - Now);
        }

        private void OnSupply()
        {
            supply.Enabled = false;
            var now = Now;
            var strong = StrongPullup;
            var more = false;
            foreach(var d in devices)
            {
                more |= d.Supplied(now, strong);
            }
            if(more)
            {
                Arm(supply, 50000);
            }
        }

        private void Violation(string text)
        {
            ++Violations;
            this.Log(LogLevel.Warning, "1-Wire: {0}", text);
        }

        private LimitTimer OneShot(string name, Action action)
        {
            var t = new LimitTimer(machine.ClockSource, 1000000000, this, name, limit: 1, direction: Direction.Ascending,
                                   enabled: false, workMode: WorkMode.OneShot, eventEnabled: true, autoUpdate: true);
            t.LimitReached += action;
            return t;
        }

        private static void Arm(LimitTimer t, long ns)
        {
            t.Enabled = false;
            t.Limit = (ulong)Math.Max(1, ns);
            t.Value = 0;
            t.Enabled = true;
        }

        private long Now => (long)(machine.ElapsedVirtualTime.TimeElapsed.TotalMicroseconds * 1000);
        private long BitTime => brr * 1000000000L / frequency;
        private bool Enabled => (cr1 & (firstGeneration ? 1u << 13 : 1u << 0)) != 0;

        private class Low
        {
            public long Start, End;
        }

        /// One device on the bus.
        private class Device
        {
            public Device(STM32_OneWireUSART bus, byte[] rom, bool parasite, ushort temperature, int presenceAfterUs,
                          int presenceUs, int holdUs)
            {
                this.bus = bus;
                this.parasite = parasite;
                this.temperature = temperature;
                presenceAfter = presenceAfterUs * 1000;
                presence = presenceUs * 1000;
                hold = holdUs * 1000;
                this.rom = new byte[8];
                rom.CopyTo(this.rom, 0);
                this.rom[7] = Crc(this.rom, 7);
            }

            public void PowerOn()
            {
                scratchpad = new byte[] { 0x50, 0x05, 0x4B, 0x46, 0x7F, 0xFF, 0x0C, 0x10, 0 };  // 85 degC, 12 bits
                state = State.Ignoring;
                converting = false;
                nextSlot = 0;
            }

            public void Ignore() => state = State.Ignoring;

            /// The master pulls the line low from `s` to `e`.
            public void Pulse(long s, long e)
            {
                Settle(s);
                if(parasite && converting)
                {
                    bus.Violation("the line moves during a parasite-powered conversion");
                    converting = false;
                }
                var width = e - s;
                if(width >= 480000)
                {
                    if(width > 960000) bus.Violation($"reset pulse of {width} ns (at most 960 us)");
                    Pull(e + presenceAfter, e + presenceAfter + presence);
                    nextSlot = e + 480000;
                    Enter(State.RomCommand);
                    return;
                }
                if(state == State.Ignoring)
                {
                    return;
                }
                if(s < nextSlot)
                {
                    Broken($"falling edge {nextSlot - s} ns too early");
                    return;
                }
                nextSlot = Math.Max(s + 60000, e + 1000);
                if(width < 1000)
                {
                    Broken($"low for only {width} ns");
                    return;
                }
                if(Sending)
                {
                    if(width > 15000)
                    {
                        Broken($"read slot low for {width} ns (at most 15 us)");
                        return;
                    }
                    if(!Send(s))
                    {
                        Pull(s, s + hold);
                        nextSlot = Math.Max(nextSlot, s + hold + 1000);
                    }
                    return;
                }
                if(width > 15000 && (width < 60000 || width > 120000))
                {
                    Broken($"write slot low for {width} ns (1..15 us or 60..120 us)");
                    return;
                }
                Receive(width <= 15000, Math.Max(e, s + 60000));
            }

            /// The strong pullup as the pin has it now; true: look again.
            public bool Supplied(long now, bool strong)
            {
                if(!parasite || !converting)
                {
                    return false;
                }
                if(!strong)
                {
                    bus.Log(LogLevel.Info, "1-Wire: no strong pullup for the parasite-powered conversion ({0})", bus.PinState);
                    converting = false;
                    return false;
                }
                Settle(now);
                return converting;
            }

            private void Broken(string text)
            {
                bus.Violation($"{rom[0]:X2}-{rom[1]:X2}..{rom[6]:X2} {state}: {text}");
                state = State.Ignoring;
            }

            private void Pull(long from, long to) => bus.lows.Add(new Low { Start = from, End = to });

            private void Enter(State s)
            {
                state = s;
                count = 0;
                value = 0;
            }

            private bool Sending => state == State.ReadRom || state == State.SearchId || state == State.SearchComplement ||
                                    state == State.ReadScratchpad || state == State.PowerSupply || state == State.Converting;

            private static bool Bit(byte[] bytes, int n) => (bytes[n / 8] >> (n % 8) & 1) != 0;

            private bool Send(long t)
            {
                switch(state)
                {
                    case State.SearchId:
                        state = State.SearchComplement;
                        return Bit(rom, count);
                    case State.SearchComplement:
                        state = State.SearchDirection;
                        return !Bit(rom, count);
                    case State.PowerSupply:
                        return !parasite;
                    case State.Converting:
                        Settle(t);
                        return !converting;
                }
                var bytes = state == State.ReadRom ? rom : scratchpad;
                var bit = count >= 8 * bytes.Length || Bit(bytes, count);
                ++count;
                if(state == State.ReadRom && count == 64) Enter(State.Function);
                return bit;
            }

            private void Receive(bool bit, long end)
            {
                switch(state)
                {
                    case State.SearchDirection:
                    case State.MatchRom:
                        if(bit != Bit(rom, count))
                        {
                            state = State.Ignoring;
                            return;
                        }
                        ++count;
                        if(state == State.SearchDirection) state = State.SearchId;
                        if(count == 64) Enter(State.Function);
                        return;
                }
                value |= (bit ? 1 : 0) << (count % 8);
                if(++count % 8 != 0)
                {
                    return;
                }
                var b = (byte)value;
                value = 0;
                if(state == State.RomCommand)
                {
                    switch(b)
                    {
                        case 0xF0: Enter(State.SearchId); break;
                        case 0x33: Enter(State.ReadRom); break;
                        case 0x55: Enter(State.MatchRom); break;
                        case 0xCC: Enter(State.Function); break;
                        default: state = State.Ignoring; break;
                    }
                }
                else if(state == State.WriteScratchpad)
                {
                    scratchpad[1 + count / 8] = count == 24 ? (byte)(b & 0x60 | 0x1F) : b;
                    if(count == 24) state = State.Ignoring;
                }
                else if(rom[0] != 0x28)
                {
                    state = State.Ignoring;  // no function commands modelled
                }
                else
                {
                    Function(b, end);
                }
            }

            private void Function(byte command, long end)
            {
                switch(command)
                {
                    case 0x44:
                        converting = true;
                        doneAt = end + (93750000L << (scratchpad[4] >> 5 & 3));
                        Enter(parasite ? State.Ignoring : State.Converting);
                        if(parasite) bus.NeedSupply(end);
                        break;
                    case 0x4E: Enter(State.WriteScratchpad); break;
                    case 0xBE:
                        scratchpad[8] = Crc(scratchpad, 8);
                        Enter(State.ReadScratchpad);
                        break;
                    case 0xB4: Enter(State.PowerSupply); break;
                    default: state = State.Ignoring; break;
                }
            }

            private void Settle(long t)
            {
                if(converting && t >= doneAt)
                {
                    converting = false;
                    scratchpad[0] = (byte)temperature;
                    scratchpad[1] = (byte)(temperature >> 8);
                }
            }

            private static byte Crc(byte[] bytes, int n)
            {
                var crc = 0;
                for(var i = 0; i < 8 * n; i++)
                {
                    var mix = ((crc & 1) != 0) != Bit(bytes, i);
                    crc = crc >> 1 ^ (mix ? 0x8C : 0);
                }
                return (byte)crc;
            }

            private enum State
            {
                Ignoring, RomCommand, ReadRom, MatchRom, SearchId, SearchComplement, SearchDirection, Function,
                WriteScratchpad, ReadScratchpad, PowerSupply, Converting
            }

            private readonly STM32_OneWireUSART bus;
            private readonly byte[] rom;
            private readonly bool parasite;
            private readonly ushort temperature;
            private readonly long presenceAfter, presence, hold;
            private byte[] scratchpad;
            private State state;
            private int count, value;
            private long nextSlot, doneAt;
            private bool converting;
        }

        private enum Reg { None, Cr1, Cr2, Cr3, Brr, Status, Icr, Rdr, Tdr }
        private enum Phase { Idle, Start, Shifting, Stop }

        private const uint Fe = 1u << 1, Ore = 1u << 3, Rxne = 1u << 5, Tc = 1u << 6, Txe = 1u << 7;
        private const uint Re = 1u << 2, Te = 1u << 3, Rxneie = 1u << 5, Tcie = 1u << 6, Txeie = 1u << 7;
        private const uint Hdsel = 1u << 3, Dmar = 1u << 6, Dmat = 1u << 7;
        private const long ShortedFor = 5000000, ConnectedAfter = 20000000, SupplyOnWithin = 10000;  // ns

        private readonly IMachine machine;
        private readonly long frequency;
        private readonly uint[] port = new uint[16];  // the GPIO port's registers as written
        private readonly int gpioPin, alternateFunction;
        private readonly bool firstGeneration;
        private readonly LimitTimer frame, supply;
        private readonly Device[] devices;
        private readonly List<Low> lows = new List<Low>();
        private uint cr1, cr2, cr3, brr;
        private bool txe, tc, rxne, ore, fe, preamble, shiftStop;
        private byte data, received, shiftIn;
        private Phase phase;
        private long firstEdge;
    }
}
