// SPDX-License-Identifier: MIT
//
// WIZnet W5500, Ethernet MAC and PHY on SPI, for Renode (datasheet W5500 v1.1.0). Compiled at run
// time by fcu-w5500.resc and wired in fcu-w5500.repl:
//   w5500: Network.W5500 @ gpioPortE 9      // registered at its INTn pin (monitor name)
//       MISO -> spi1@0
//       INT -> gpioPortE@9
//   spi1:
//       SCK -> w5500@0
//       MOSI -> w5500@1
//   gpioPortD:
//       14 -> w5500@2                       // SCSn
//   gpioPortE:
//       11 -> w5500@3                       // RSTn
//
// The chip sees only pins: SCSn low starts an SPI frame (SPI mode 0: MOSI sampled at the rising SCK
// edge, MISO changed at the falling one), three bytes of address and control, then data with the
// address counting up. It is a network interface of Renode: "connector Connect sysbus.gpioPortE.w5500 switch".
//
// Modelled (what socket 0 in MACRAW mode needs):
//   * common registers MR (RST, the rest stored), SHAR, IR, IMR, SIR, SIMR, PHYCFGR (LNK, SPD, DPX;
//     RST), VERSIONR = 4; the registers of all eight sockets are stored, socket 0 works
//   * Sn_CR OPEN, CLOSE, SEND, RECV; Sn_IR RECV and SENDOK, Sn_IMR, INTn = low while one is set and
//     enabled; Sn_SR, Sn_TX_FSR/RD/WR, Sn_RX_RSR/RD/WR with free-running 16-bit pointers
//   * buffers of Sn_TXBUF_SIZE/Sn_RXBUF_SIZE KB; a frame that does not fit the receive buffer is lost
//   * MACRAW: the 2-byte length (itself included) in front of a received frame, no FCS; MFEN (own
//     address, broadcast, multicast), BCASTB, MMB
//   * SEND takes the time of the frame on a 100 Mbit/s wire (preamble, FCS and gap included)
//   * RSTn low resets; the PHY reports the link LinkDelay ms after a reset
// Checked and logged as warnings, counted in Violations: RSTn low for less than 500 us, SPI within
// 1 ms after the reset (PLL lock), a SEND while one is running, transmit frames below 60 bytes,
// a frame larger than the transmit buffer.
// Not modelled: the TCP/IP engine (other sockets, TCP, UDP, ARP, ping), PPPoE, Wake on LAN, PHY modes,
// interrupt assert wait time, fixed length SPI modes, the SPI timing limits.
// Monitor: "sysbus.gpioPortE.w5500 Link false" pulls the cable.
using System;
using Antmicro.Renode.Core;
using Antmicro.Renode.Core.Structure;
using Antmicro.Renode.Logging;
using Antmicro.Renode.Network;
using Antmicro.Renode.Peripherals.Timers;
using Antmicro.Renode.Time;

namespace Antmicro.Renode.Peripherals.Network
{
    public class W5500 : IPeripheral, IGPIOReceiver, IMACInterface
    {
        public W5500(IMachine machine, uint linkDelay = 500)
        {
            this.machine = machine;
            LinkDelay = linkDelay;
            MISO = new GPIO();
            INT = new GPIO();
            transmission = new LimitTimer(machine.ClockSource, 100000000, this, "transmission", limit: 1,
                                          direction: Direction.Ascending, enabled: false, workMode: WorkMode.OneShot,
                                          eventEnabled: true, autoUpdate: true);
            transmission.LimitReached += OnSent;
            negotiation = new LimitTimer(machine.ClockSource, 1000, this, "negotiation", limit: Math.Max(1u, linkDelay),
                                         direction: Direction.Ascending, enabled: false, workMode: WorkMode.OneShot,
                                         eventEnabled: true, autoUpdate: true);
            negotiation.LimitReached += () => negotiated = true;
            Reset();
        }

        public GPIO MISO { get; }
        /// INTn: low while an event waits.
        public GPIO INT { get; }
        public uint LinkDelay { get; }

        /// The cable.
        public bool Link { get; set; } = true;
        public ulong FramesReceived { get; private set; }
        public ulong FramesSent { get; private set; }
        public ulong FramesDropped { get; private set; }
        public ulong Violations { get; private set; }

        public MACAddress MAC
        {
            get { return MACAddress.FromBytes(common, Shar); }
            set { }  // SHAR belongs to the firmware
        }
        public event Action<EthernetFrame> FrameReady;

        public void Reset()
        {
            resetLow = resetDriven = false;
            selected = false;
            sck = false;
            FramesReceived = FramesSent = FramesDropped = Violations = 0;
            ready = 0;
            ResetRegisters();
            ResetPhy();
            MISO.Set(true);
        }

        public void OnGPIO(int number, bool value)
        {
            lock(sync)
            {
                switch(number)
                {
                    case 0: OnClock(value); break;
                    case 1: mosi = value; break;
                    case 2: OnSelect(!value); break;
                    case 3: OnReset(!value); break;
                }
            }
        }

        // ---- pins ----------------------------------------------------------------------------

        private void OnReset(bool low)
        {
            if(low == resetLow)
            {
                return;
            }
            resetLow = low;
            if(low)
            {
                resetAt = Now;
                ResetRegisters();
                ResetPhy();
                return;
            }
            // until the firmware drives the pin for the first time Renode's GPIO reports low
            if(resetDriven && Now - resetAt < 500)
            {
                Violation("RSTn low for only {0:F0} us (at least 500)", Now - resetAt);
            }
            resetDriven = true;
            ready = Now + 1000;
        }

        private void OnSelect(bool active)
        {
            if(active == selected)
            {
                return;
            }
            selected = active;
            bits = 0;
            position = 0;
            shiftIn = 0;
            shiftOut = 0x01;  // the first bytes out: 1, 2, 3 (datasheet 2.2)
            if(active)
            {
                if(resetLow || Now < ready)
                {
                    Violation("SPI access during the reset or before the PLL has locked");
                }
                MISO.Set((shiftOut & 0x80) != 0);
            }
            else
            {
                MISO.Set(true);
            }
        }

        private void OnClock(bool value)
        {
            if(value == sck)
            {
                return;
            }
            sck = value;
            if(!selected)
            {
                return;
            }
            if(value)
            {
                shiftIn = (byte)(shiftIn << 1 | (mosi ? 1 : 0));
                ++bits;
                return;
            }
            if(bits == 8)
            {
                bits = 0;
                shiftOut = OnByte(shiftIn);
            }
            else
            {
                shiftOut <<= 1;
            }
            MISO.Set((shiftOut & 0x80) != 0);
        }

        /// A byte has come in; returns the next one to go out.
        private byte OnByte(byte b)
        {
            switch(position)
            {
                case 0: address = (ushort)(b << 8); position = 1; return 0x02;
                case 1: address |= b; position = 2; return 0x03;
                case 2:
                    control = b;
                    position = 3;
                    if((control & 3) != 0)
                    {
                        Violation("fixed length SPI mode {0} is not modelled", control & 3);
                    }
                    return IsWrite ? (byte)0 : ReadData(address);
            }
            if(IsWrite)
            {
                WriteData(address++, b);
                return 0;
            }
            return ReadData(++address);
        }

        private bool IsWrite => (control & 4) != 0;

        // ---- registers and buffers -------------------------------------------------------------

        private byte ReadData(ushort a)
        {
            var block = control >> 3;
            switch(block & 3)
            {
                case 0:
                    if(block != 0)
                    {
                        return 0;
                    }
                    if(a == Phycfgr)
                    {
                        return (byte)(phycfgr | (LinkUp ? 7 : 0));
                    }
                    if(a == Sir)
                    {
                        return (byte)(socket[0][SnIr] != 0 ? 1 : 0);
                    }
                    return a < common.Length ? common[a] : (byte)0;
                case 1:
                    UpdateSizes();
                    return a < socket[0].Length ? socket[block >> 2][a] : (byte)0;
                case 2:
                    return (block >> 2) == 0 && TxSize != 0 ? tx[a % TxSize] : (byte)0;
                default:
                    return (block >> 2) == 0 && RxSize != 0 ? rx[a % RxSize] : (byte)0;
            }
        }

        private void WriteData(ushort a, byte b)
        {
            var block = control >> 3;
            if(block == 0)
            {
                if(a == 0 && (b & 0x80) != 0)
                {
                    ResetRegisters();
                }
                else if(a == Phycfgr)
                {
                    phycfgr = (byte)(b & 0xF8);
                    if((b & 0x80) == 0)
                    {
                        ResetPhy();
                    }
                }
                else if(a < common.Length && a != 0x39 && a != Sir)
                {
                    common[a] = b;
                }
            }
            else if((block & 3) == 1)
            {
                var s = socket[block >> 2];
                if(a >= s.Length)
                {
                    return;
                }
                if(a == SnIr)
                {
                    s[a] &= (byte)~b;
                }
                else if(a == SnCr)
                {
                    if((block >> 2) == 0)
                    {
                        Command(b);  // Sn_CR stays 0: taken at once
                    }
                    else
                    {
                        this.Log(LogLevel.Warning, "socket {0} is not modelled (command 0x{1:X2})", block >> 2, b);
                    }
                }
                else
                {
                    s[a] = b;
                }
            }
            else if(block == 2 && TxSize != 0)
            {
                tx[a % TxSize] = b;
            }
            UpdateInterrupt();
        }

        private void Command(byte command)
        {
            var s = socket[0];
            switch(command)
            {
                case 0x01:  // OPEN
                    if((s[0] & 0x0F) != 0x04)
                    {
                        this.Log(LogLevel.Warning, "Sn_MR 0x{0:X2}: only MACRAW is modelled", s[0]);
                        break;
                    }
                    foreach(var pointer in new[] { TxRd, TxWr, RxRd, RxWr })
                    {
                        Set16(pointer, 0);
                    }
                    s[SnSr] = 0x42;
                    break;
                case 0x10:  // CLOSE
                    s[SnSr] = 0;
                    transmission.Enabled = false;
                    sending = null;
                    break;
                case 0x20: Send(); break;
                case 0x40: break;   // RECV: RX_RSR follows RX_RD (UpdateSizes)
                default: this.Log(LogLevel.Warning, "command 0x{0:X2} is not modelled", command); break;
            }
            if(command == 0x01 || command == 0x40)
            {
                taken = Get16(RxRd);
            }
        }

        private void Send()
        {
            if(socket[0][SnSr] != 0x42)
            {
                Violation("SEND on a closed socket");
                return;
            }
            if(sending != null)
            {
                Violation("SEND while a frame is being sent");
                return;
            }
            var begin = Get16(TxRd);
            var length = (ushort)(Get16(TxWr) - begin);
            if(length > TxSize || length < 60)
            {
                Violation("SEND of {0} bytes", length);
                if(length > TxSize || length < 14)
                {
                    return;
                }
            }
            sending = new byte[length];
            for(var i = 0; i < length; ++i)
            {
                sending[i] = tx[(begin + i) % TxSize];
            }
            transmission.Limit = (ulong)((length + 4 + 8 + 12) * 8);  // FCS, preamble, gap
            transmission.Value = 0;
            transmission.Enabled = true;
        }

        private void OnSent()
        {
            byte[] frame;
            lock(sync)
            {
                transmission.Enabled = false;
                frame = sending;
                sending = null;
                if(frame == null)
                {
                    return;
                }
                Set16(TxRd, Get16(TxWr));
                socket[0][SnIr] |= 0x10;
                UpdateInterrupt();
            }
            if(LinkUp && EthernetFrame.TryCreateEthernetFrame(frame, true, out var packet))
            {
                ++FramesSent;
                FrameReady?.Invoke(packet);
            }
        }

        public void ReceiveFrame(EthernetFrame frame)
        {
            lock(sync)
            {
                var bytes = frame.Bytes;
                var length = EthernetFrame.CheckCRC(bytes) ? bytes.Length - 4 : bytes.Length;
                if(socket[0][SnSr] != 0x42 || !LinkUp || !Passes(bytes))
                {
                    return;
                }
                var write = Get16(RxWr);
                if((ushort)(write - taken) + length + 2 > RxSize)
                {
                    ++FramesDropped;
                    this.Log(LogLevel.Info, "receive buffer full: frame of {0} bytes lost", length);
                    return;
                }
                rx[write++ % RxSize] = (byte)((length + 2) >> 8);
                rx[write++ % RxSize] = (byte)(length + 2);
                for(var i = 0; i < length; ++i)
                {
                    rx[write++ % RxSize] = bytes[i];
                }
                Set16(RxWr, write);
                ++FramesReceived;
                socket[0][SnIr] |= 0x04;
                UpdateInterrupt();
            }
        }

        private bool Passes(byte[] f)
        {
            var mode = socket[0][0];
            var broadcast = true;
            var own = true;
            for(var i = 0; i < 6; ++i)
            {
                broadcast = broadcast && f[i] == 0xFF;
                own = own && f[i] == common[Shar + i];
            }
            if(broadcast)
            {
                return (mode & 0x40) == 0;
            }
            if((f[0] & 1) != 0)
            {
                return (mode & 0x20) == 0;
            }
            return own || (mode & 0x80) == 0;
        }

        /// Sn_RX_RSR and Sn_TX_FSR from the pointers (RX_RD counts from the RECV command on).
        private void UpdateSizes()
        {
            Set16(RxRsr, (ushort)(Get16(RxWr) - taken));
            Set16(TxFsr, (ushort)(TxSize - (ushort)(Get16(TxWr) - Get16(TxRd))));
        }

        private void UpdateInterrupt()
        {
            INT.Set((socket[0][SnIr] & socket[0][SnImr]) == 0 || (common[Simr] & 1) == 0);
        }

        private void ResetRegisters()
        {
            Array.Clear(common, 0, common.Length);
            common[0x19] = 0x07;  // RTR 2000
            common[0x1A] = 0xD0;
            common[0x1B] = 0x08;  // RCR
            common[0x39] = 0x04;  // VERSIONR
            foreach(var s in socket)
            {
                Array.Clear(s, 0, s.Length);
                s[0x1E] = s[0x1F] = 2;  // 2 KB each way
                s[SnImr] = 0xFF;
            }
            sending = null;
            transmission.Enabled = false;
            taken = 0;
            UpdateInterrupt();
        }

        private void ResetPhy()
        {
            phycfgr = 0xB8;
            negotiated = false;
            negotiation.Enabled = false;
            negotiation.Value = 0;
            negotiation.Enabled = true;
        }

        private bool LinkUp => Link && negotiated && !resetLow;
        private int TxSize => socket[0][0x1F] * 1024;
        private int RxSize => socket[0][0x1E] * 1024;
        private ushort Get16(int a) => (ushort)(socket[0][a] << 8 | socket[0][a + 1]);
        private void Set16(int a, int v)
        {
            socket[0][a] = (byte)(v >> 8);
            socket[0][a + 1] = (byte)v;
        }

        /// Virtual time in us.
        private double Now => machine.ElapsedVirtualTime.TimeElapsed.TotalMicroseconds;

        private void Violation(string text, params object[] args)
        {
            ++Violations;
            this.Log(LogLevel.Warning, text, args);
        }

        private const int Shar = 0x09, Sir = 0x17, Simr = 0x18, Phycfgr = 0x2E;
        private const int SnCr = 0x01, SnIr = 0x02, SnSr = 0x03, TxFsr = 0x20, TxRd = 0x22, TxWr = 0x24, RxRsr = 0x26,
                          RxRd = 0x28, RxWr = 0x2A, SnImr = 0x2C;

        private readonly IMachine machine;
        private readonly object sync = new object();
        private readonly LimitTimer transmission, negotiation;
        private readonly byte[] common = new byte[0x40];
        private readonly byte[][] socket =
        {
            new byte[0x30], new byte[0x30], new byte[0x30], new byte[0x30],
            new byte[0x30], new byte[0x30], new byte[0x30], new byte[0x30],
        };
        private readonly byte[] tx = new byte[16384], rx = new byte[16384];
        private byte[] sending;
        private byte phycfgr;
        private ushort taken;  // RX_RD at the last OPEN or RECV
        private bool negotiated;
        private bool sck, mosi, selected, resetLow, resetDriven;
        private double resetAt, ready;
        private byte shiftIn, shiftOut, control;
        private int bits, position;
        private ushort address;
    }
}
