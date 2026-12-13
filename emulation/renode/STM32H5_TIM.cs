// SPDX-License-Identifier: EUPL-1.2
//
// STM32H5 general-purpose timers TIM2-5, TIM15-17 (RM0481 chapters TIM; registers and bits:
// SVD STM32H563 v1.8), up-counting, for Renode. Compiled at run time by fcu.resc:
//   tim3: Timers.STM32H5_TIM @ sysbus 0x40000400
//       frequency: 250000000      // timer kernel clock
//       counterWidth: 16
//       channels: 4
//       IRQ -> nvic@46
//       DmaUpdate -> gpdma1@81    // request lines (GPDMA1_REQUEST_*)
//       Ch1 -> step_probe@0       // compare output 1 (the pin in its AF mode)
//       Trgo -> adc12@0           // trigger output TRGO (CR2.MMS = 010: a pulse per update event)
//       dcrOffset: 0x48           // TIMx_DCR (DMAR at +4): 0x3DC on the H5/G4 (default), 0x48 on the H7
//       eventBatch: 64            // see below (default 1: every event at its time)
//
// Why an own model: Renode's STM32 timer model has no compare outputs, no DMA requests and no
// one-pulse mode, and its period is ARR ticks instead of ARR + 1. rto5s generates step pulses
// and LED bit streams with the timer alone (compare output, ARR fed by DMA), so the model has
// to do what the hardware does, in virtual time and event by event:
//   * CNT counts kernel clock / (PSC + 1) from 0 to ARR, then an update event: CNT = 0; with
//     ARPE (and OCxPE) the preloaded ARR (CCRx) become active, PSC always; UIF, update DMA
//     request (UDE), one-pulse mode (OPM) stops the counter (CEN = 0); UDIS suppresses it
//   * EGR.UG re-initialises the counter (update event; URS: without UIF and DMA request),
//     EGR.CCxG raises the compare flag and DMA request of channel x
//   * compare match CNT == CCRx: CCxIF, CCx DMA request (CCxDE), and the output reference:
//     frozen, active/inactive on match, toggle, forced inactive/active, PWM mode 1/2
//     (OCxM including bit 3 = 0); a match happens when CNT changes to CCRx - when the update
//     makes CNT 0, or a tick does; writing CNT never matches
//   * outputs ChX = reference XOR CCxP while CCxE (and BDTR.MOE on TIM15-17); disabled: low
//   * IRQ = (SR & DIER) for UIF, CC1IF-CC4IF, TIF
//   * trigger output TRGO with CR2.MMS = 010 (update): a pulse on Trgo with every update event
//     (from the counter and from EGR.UG, as RM0481/RM0440 describe it; URS does not suppress it).
//     The other master modes are logged
//   * 16-bit accesses reach the register (zero-extended), as the STM32H7 DMA makes them
//   * DMA burst: DCR.DBA (first register, in words from CR1) and DBL (registers - 1); each access
//     to DMAR reaches register DBA + n, n counting 0..DBL and starting over (writing DCR restarts
//     it) - the DMA serves DMAR with one data item per request. DBSS (H5) is not looked at: the
//     request that serves DMAR is wired to the DMA like any other
//   * eventBatch > 1, only while nothing can observe the timing - no interrupt enabled (DIER UIE,
//     CCxIE, TIE) and no compare output connected: one emulator event handles that many timer events
//     one after the other (compare matches, updates, their DMA requests in the same order), the
//     emulator event comes after that many times the distance to the next timer event. A timer that
//     runs on its own and feeds a DMA (a WS2812 bit stream without an LED model) then costs a few
//     thousand instead of 800000 emulator events per second; the DMA sees every request, the bit
//     timing is not kept. No code runs during such an emulator event, so no DMA stream can start or
//     stop in it: a timer period whose DMA requests wrote nothing into the timer means the rest of the
//     batch would not either - the batch ends there (the counter just goes on). Use it where the
//     timer's DMA requests serve the timer's own registers (CCRx, ARR, DMAR)
// Not modelled: down/center counting, input capture, slave/trigger modes, encoder, RCR, break,
// complementary outputs, dithering, UIFREMAP (all logged when used).
using System;
using System.Linq;
using Antmicro.Renode.Core;
using Antmicro.Renode.Logging;
using Antmicro.Renode.Peripherals.Bus;
using Antmicro.Renode.Peripherals.Timers;
using Antmicro.Renode.Time;

namespace Antmicro.Renode.Peripherals.Timers
{
    public class STM32H5_TIM : IDoubleWordPeripheral, IWordPeripheral, IKnownSize
    {
        public STM32H5_TIM(IMachine machine, long frequency, int counterWidth = 16, int channels = 4, long dcrOffset = 0x3DC,
                           int eventBatch = 1)
        {
            this.dcrOffset = dcrOffset;
            this.eventBatch = Math.Max(1, eventBatch);
            if(counterWidth != 16 && counterWidth != 32)
            {
                throw new ArgumentException("counterWidth is 16 or 32");
            }
            this.channels = channels;
            advanced = channels <= 2;  // TIM15-17: outputs need BDTR.MOE
            max = counterWidth == 32 ? 0xFFFFFFFFUL : 0xFFFFUL;
            IRQ = new GPIO();
            Ch1 = new GPIO();
            Ch2 = new GPIO();
            Ch3 = new GPIO();
            Ch4 = new GPIO();
            DmaUpdate = new GPIO();
            DmaCc1 = new GPIO();
            DmaCc2 = new GPIO();
            DmaCc3 = new GPIO();
            DmaCc4 = new GPIO();
            Trgo = new GPIO();
            outputs = new[] { Ch1, Ch2, Ch3, Ch4 };
            ccDma = new[] { DmaCc1, DmaCc2, DmaCc3, DmaCc4 };
            clock = new LimitTimer(machine.ClockSource, (ulong)frequency, this, "counter", limit: 1,
                                   direction: Direction.Ascending, enabled: false, workMode: WorkMode.OneShot,
                                   eventEnabled: true, autoUpdate: false);
            clock.LimitReached += OnEvent;
            Reset();
        }

        public long Size => 0x400;

        // half-word accesses (the STM32H7 DMA moves 16-bit items into CCRx/DMAR): the register, zero-extended
        public ushort ReadWord(long offset) => (ushort)ReadDoubleWord(offset);
        public void WriteWord(long offset, ushort value) => WriteDoubleWord(offset, value);
        public GPIO IRQ { get; }
        public GPIO Ch1 { get; }
        public GPIO Ch2 { get; }
        public GPIO Ch3 { get; }
        public GPIO Ch4 { get; }
        public GPIO DmaUpdate { get; }
        public GPIO DmaCc1 { get; }
        public GPIO DmaCc2 { get; }
        public GPIO DmaCc3 { get; }
        public GPIO DmaCc4 { get; }
        public GPIO Trgo { get; }

        /// Update events since reset (for tests and the monitor).
        public ulong Updates { get; private set; }

        public void Reset()
        {
            clock.Enabled = false;
            cr1 = cr2 = dier = sr = ccmr1 = ccmr2 = ccer = bdtr = dcr = burstIndex = 0;
            psc = pscActive = 0;
            arr = arrActive = max;
            cntBase = 0;
            ccr = new ulong[4];
            ccrActive = new ulong[4];
            reference = new bool[4];
            level = new bool[4];
            Updates = 0;
            clock.Divider = 1UL;
            foreach(var o in outputs)
            {
                o.Set(false);
            }
            UpdateIrq();
        }

        public uint ReadDoubleWord(long offset)
        {
            if(offset == dcrOffset)
            {
                return dcr;
            }
            if(offset == dcrOffset + 4)
            {
                return ReadDoubleWord(NextBurstRegister());
            }
            switch(offset)
            {
                case 0x00: return cr1;
                case 0x04: return cr2;
                case 0x0C: return dier;
                case 0x10: return sr;
                case 0x14: return 0;
                case 0x18: return ccmr1;
                case 0x1C: return ccmr2;
                case 0x20: return ccer;
                case 0x24: return (uint)Counter;
                case 0x28: return psc;
                case 0x2C: return (uint)arr;
                case 0x34: case 0x38: case 0x3C: case 0x40:
                    return (uint)ccr[(offset - 0x34) / 4];
                case 0x44: return bdtr;
                default:
                    this.Log(LogLevel.Warning, "read from unmodelled offset 0x{0:X}", offset);
                    return 0;
            }
        }

        public void WriteDoubleWord(long offset, uint value)
        {
            if(inEvent)
            {
                ++writesInEvent;  // a DMA request served (eventBatch)
            }
            if(offset == dcrOffset)
            {
                dcr = value;
                burstIndex = 0;
                return;
            }
            if(offset == dcrOffset + 4)
            {
                WriteDoubleWord(NextBurstRegister(), value);
                return;
            }
            switch(offset)
            {
                case 0x00: WriteCr1(value); break;
                case 0x04:
                    cr2 = value;
                    if((value & ~MmsMask) != 0 || ((value & MmsMask) != 0 && (value & MmsMask) != MmsUpdate))
                    {
                        this.Log(LogLevel.Warning, "CR2 0x{0:X}: only MMS = update (TRGO) is modelled", value);
                    }
                    break;
                case 0x08:
                    if(value != 0) this.Log(LogLevel.Warning, "SMCR 0x{0:X}: slave modes not modelled", value);
                    break;
                case 0x0C: dier = value; UpdateIrq(); break;
                case 0x10: sr &= value; UpdateIrq(); break;  // rc_w0
                case 0x14: WriteEgr(value); break;
                case 0x18: ccmr1 = value; ModesChanged(); break;
                case 0x1C: ccmr2 = value; ModesChanged(); break;
                case 0x20: ccer = value; DriveOutputs(); break;
                case 0x24:
                    Freeze();
                    cntBase = value & max;
                    Schedule();
                    break;
                case 0x28: psc = value & 0xFFFF; break;  // takes effect at the next update event
                case 0x2C:
                    arr = value & max;
                    if((cr1 & Arpe) == 0)
                    {
                        Freeze();
                        arrActive = arr;
                        Schedule();
                    }
                    break;
                case 0x30:
                    if(value != 0) this.Log(LogLevel.Warning, "RCR {0}: repetition counter not modelled", value);
                    break;
                case 0x34: case 0x38: case 0x3C: case 0x40:
                {
                    var ch = (int)((offset - 0x34) / 4);
                    ccr[ch] = value & max;
                    if(!Preloaded(ch))
                    {
                        Freeze();
                        ccrActive[ch] = ccr[ch];
                        PwmLevel(ch, cntBase);
                        DriveOutputs();
                        Schedule();
                    }
                    break;
                }
                case 0x44: bdtr = value; DriveOutputs(); break;
                default:
                    this.Log(LogLevel.Warning, "write 0x{0:X} to unmodelled offset 0x{1:X}", value, offset);
                    break;
            }
        }

        /// The register the next DMAR access reaches (DCR.DBA + burst index), and the index advanced.
        private long NextBurstRegister()
        {
            var dba = dcr & 0x1F;
            var dbl = (dcr >> 8) & 0x1F;
            var target = (dba + burstIndex) * 4;
            burstIndex = burstIndex >= dbl ? 0 : burstIndex + 1;
            return target;
        }

        // ---- counter -----------------------------------------------------------------------

        private bool Running => (cr1 & Cen) != 0;

        // while batching, the emulator clock covers `repeats` times the distance to the next timer event
        private ulong Counter => Running && !inEvent ? (cntBase + clock.Value / (ulong)repeats) & max : cntBase;

        /// Stop the clock and keep the counter in cntBase.
        private void Freeze()
        {
            if(Running && !inEvent)
            {
                cntBase = (cntBase + clock.Value / (ulong)repeats) & max;
            }
            clock.Enabled = false;
        }

        /// Arm the clock for the next event: the update (CNT passes ARR) or a compare match.
        private void Schedule()
        {
            if(inEvent)
            {
                return;  // OnEvent schedules when it is done
            }
            clock.Enabled = false;
            if(!Running)
            {
                return;
            }
            var next = NextDistance();
            repeats = Batching ? eventBatch : 1;
            clock.Divider = (ulong)pscActive + 1;
            clock.Value = 0;
            clock.Limit = next * (ulong)repeats;
            clock.Enabled = true;
        }

        /// Ticks from CNT (cntBase) to the next timer event: CNT becomes 0 again (past ARR, or past the
        /// counter's top when CNT is above ARR), or a compare match.
        private ulong NextDistance()
        {
            var cnt = cntBase;
            var next = cnt <= arrActive ? arrActive + 1 - cnt : max + 1 - cnt;
            for(var ch = 0; ch < channels; ch++)
            {
                var c = ccrActive[ch];
                if(c > cnt && c <= arrActive && c - cnt < next)
                {
                    next = c - cnt;
                }
            }
            return next;
        }

        /// eventBatch applies: no interrupt enabled, no compare output connected.
        private bool Batching => eventBatch > 1 && (dier & IrqEnables) == 0 && !outputs.Any(o => o.IsConnected);

        private void OnEvent()
        {
            inEvent = true;
            var writesBefore = writesInEvent;
            for(var r = 0; r < repeats && Running; r++)
            {
                if(TimerEvent(cntBase + NextDistance()) && repeats > 1)
                {
                    if(writesInEvent == writesBefore)
                    {
                        break;  // a whole period without a DMA write: the DMA is idle for this batch
                    }
                    writesBefore = writesInEvent;
                }
            }
            DriveOutputs();
            UpdateIrq();
            inEvent = false;
            Schedule();
        }

        /// The timer event at counter value `cnt`: an update past the top (true), or the compare matches.
        private bool TimerEvent(ulong cnt)
        {
            if(cnt > arrActive || cnt > max)
            {
                cntBase = 0;
                Overflow();
                for(var ch = 0; ch < channels; ch++)
                {
                    if(ccrActive[ch] == 0)
                    {
                        Match(ch);
                    }
                }
                return true;
            }
            else
            {
                cntBase = cnt;
                for(var ch = 0; ch < channels; ch++)
                {
                    if(ccrActive[ch] == cnt)
                    {
                        Match(ch);
                    }
                }
                return false;
            }
        }

        private void Overflow()
        {
            if((cr1 & Udis) != 0)
            {
                return;
            }
            UpdateEvent(true);
            if((cr1 & Opm) != 0)
            {
                cr1 &= ~Cen;  // one-pulse mode: stop at the update event
            }
        }

        /// Shadow registers loaded, UIF and DMA request (unless URS and not from the counter).
        private void UpdateEvent(bool fromCounter)
        {
            ++Updates;
            if((cr2 & MmsMask) == MmsUpdate)
            {
                Trgo.Set(true);
                Trgo.Set(false);
            }
            pscActive = psc;
            arrActive = arr;
            for(var ch = 0; ch < 4; ch++)
            {
                if(Preloaded(ch))
                {
                    ccrActive[ch] = ccr[ch];
                }
                PwmLevel(ch, 0);
            }
            if(fromCounter || (cr1 & Urs) == 0)
            {
                sr |= Uif;
                if((dier & Ude) != 0)
                {
                    DmaUpdate.Set(true);  // the DMA may write ARR/CCR right now (preload)
                    DmaUpdate.Set(false);
                }
            }
        }

        private void Match(int ch)
        {
            sr |= 1u << (ch + 1);
            switch(Mode(ch))
            {
                case 1: reference[ch] = true; break;                // active on match
                case 2: reference[ch] = false; break;               // inactive on match
                case 3: reference[ch] = !reference[ch]; break;      // toggle
                case 6: reference[ch] = false; break;               // PWM 1: CNT >= CCR
                case 7: reference[ch] = true; break;                // PWM 2
            }
            if((dier & (1u << (ch + 9))) != 0)
            {
                ccDma[ch].Set(true);
                ccDma[ch].Set(false);
            }
        }

        /// PWM reference for counter value `cnt` (other modes keep their state).
        private void PwmLevel(int ch, ulong cnt)
        {
            var m = Mode(ch);
            if(m == 6) reference[ch] = cnt < ccrActive[ch];
            else if(m == 7) reference[ch] = cnt >= ccrActive[ch];
        }

        private void WriteCr1(uint value)
        {
            if((value & (Cms | Dir)) != 0) this.Log(LogLevel.Warning, "down/center counting not modelled");
            if((value & (1u << 11 | 1u << 12)) != 0) this.Log(LogLevel.Warning, "UIFREMAP/DITHEN not modelled");
            var was = Running;
            if(was)
            {
                Freeze();
            }
            cr1 = value;
            if((cr1 & Arpe) == 0)
            {
                arrActive = arr;
            }
            Schedule();
        }

        private void WriteEgr(uint value)
        {
            if((value & Ug) != 0)
            {
                Freeze();
                cntBase = 0;
                UpdateEvent(false);
            }
            for(var ch = 0; ch < channels; ch++)
            {
                if((value & (1u << (ch + 1))) != 0)
                {
                    sr |= 1u << (ch + 1);
                    if((dier & (1u << (ch + 9))) != 0)
                    {
                        ccDma[ch].Set(true);
                        ccDma[ch].Set(false);
                    }
                }
            }
            DriveOutputs();
            UpdateIrq();
            Schedule();
        }

        private void ModesChanged()
        {
            Freeze();
            for(var ch = 0; ch < channels; ch++)
            {
                var m = Mode(ch);
                if(m == 4) reference[ch] = false;       // forced inactive
                else if(m == 5) reference[ch] = true;   // forced active
                else if(m > 7) this.Log(LogLevel.Warning, "channel {0}: OCxM {1} not modelled", ch + 1, m);
                PwmLevel(ch, cntBase);
                if(((ch < 2 ? ccmr1 : ccmr2) >> (8 * (ch % 2)) & 3) != 0)
                {
                    this.Log(LogLevel.Warning, "channel {0}: input capture not modelled", ch + 1);
                }
            }
            DriveOutputs();
            Schedule();
        }

        /// OCxM including bit 3 (bit 16/24 of CCMRx).
        private int Mode(int ch)
        {
            var reg = ch < 2 ? ccmr1 : ccmr2;
            var shift = 8 * (ch % 2);
            return (int)((reg >> (shift + 4)) & 7) | (int)(((reg >> (16 + shift)) & 1) << 3);
        }

        private bool Preloaded(int ch)
        {
            var reg = ch < 2 ? ccmr1 : ccmr2;
            return ((reg >> (8 * (ch % 2) + 3)) & 1) != 0;
        }

        private void DriveOutputs()
        {
            var moe = !advanced || (bdtr & Moe) != 0;
            for(var ch = 0; ch < channels; ch++)
            {
                var enabled = ((ccer >> (4 * ch)) & 1) != 0 && moe;
                var inverted = ((ccer >> (4 * ch + 1)) & 1) != 0;
                var l = enabled && (reference[ch] ^ inverted);
                if(l != level[ch])
                {
                    level[ch] = l;
                    outputs[ch].Set(l);
                }
            }
        }

        private void UpdateIrq()
        {
            IRQ.Set((sr & dier & 0x5F) != 0);
        }

        private const uint Cen = 1u << 0, Udis = 1u << 1, Urs = 1u << 2, Opm = 1u << 3, Dir = 1u << 4,
                           Cms = 3u << 5, Arpe = 1u << 7;
        private const uint Uif = 1u << 0, Ug = 1u << 0, Ude = 1u << 8, Moe = 1u << 15;
        private const uint IrqEnables = 0x7F;  // DIER: UIE, CC1IE-CC4IE, COMIE, TIE

        private readonly int channels;
        private readonly bool advanced;
        private readonly ulong max;
        private readonly LimitTimer clock;
        private readonly GPIO[] outputs;
        private readonly GPIO[] ccDma;
        private readonly long dcrOffset;
        private readonly int eventBatch;
        private int repeats = 1;  ///< timer events the scheduled emulator event handles
        private ulong writesInEvent;  ///< register writes during emulator events (DMA served the timer)
        private uint dcr, burstIndex;
        private const uint MmsMask = 7u << 4, MmsUpdate = 2u << 4;
        private uint cr1, cr2, dier, sr, ccmr1, ccmr2, ccer, bdtr, psc, pscActive;
        private ulong arr, arrActive, cntBase;
        private ulong[] ccr, ccrActive;
        private bool[] reference, level;
        private bool inEvent;
    }
}
