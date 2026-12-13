// SPDX-License-Identifier: EUPL-1.2
//
// The EtherCAT checks against fcu_hwtest's slave (apps/hwtest/main.cpp), from the PC's adapter on
// the FCU's EtherCAT port A: what a master (TwinCAT, SOEM) does to bring a slave up, and what the
// slave must refuse (ETG.1000.6 AL state machine, ETG.1000.6 CoE), then cyclic process data in OP
// through the LAN9253 and the slave's SyncManager watchdog.
using System.Buffers.Binary;
using System.Diagnostics;

namespace Rto5s.HwTest;

sealed class EtherCatSuite(Options o, Results r, ConsoleLog console)
{
    const uint ProductCode = 0x0054_4857;  // fcu_hwtest's ("THW")
    const ushort Inputs = 0x6000, Outputs = 0x7000, Parameters = 0x8000;

    public void Run()
    {
        if (!r.Add("EtherCAT slave running on the FCU", console.WaitFor("HWTEST ECAT READY", TimeSpan.FromSeconds(10)) != null,
                   "ecat.esc/ready/phys passed (HWTEST ECAT READY)"))
            return;
        using var m = new EtherCatMaster(o.EthercatAdapter!, o.Verbose ? line => Console.WriteLine("    " + line) : null);
        try
        {
            Bus(m);
            var sii = Sii(m);
            States(m);
            Coe(m, sii);
            ProcessData(m);
            Boot(m);
            Errors(m);
        }
        catch (EtherCatException e)
        {
            r.Add("EtherCAT run completed", false, e.Message);
        }
    }

    void Bus(EtherCatMaster m)
    {
        // after the FCU's reset the PC's adapter needs a moment for the link
        int count = 0;
        var until = DateTime.UtcNow.AddSeconds(10);
        while (true)
        {
            try { count = m.InitBus(); break; }
            catch (EtherCatException) when (DateTime.UtcNow < until) { Thread.Sleep(500); }
        }
        r.Add("one slave on the bus (BRD), station address 0x1001", count == 1, $"{count} slave(s), adapter {m.Adapter}");
        var id = m.Read(0x0000, 10);
        int fmmus = id[4], sms = id[5], ram = id[6];
        r.Add("ESC identity: LAN9253 (type C0h), 8 FMMUs, 8 SyncManagers", id[0] == 0xC0 && fmmus == 8 && sms == 8,
              $"type {id[0]:X2}h rev {id[1]}, {fmmus} FMMUs, {sms} SyncManagers, {ram} KB process RAM");
        var dl = m.R16(Ecat.DlStatus);
        r.Add("DL status: PDI operational, port 0 link up", (dl & 0x0001) != 0 && (dl & 0x0010) != 0,
              $"DL status {dl:X4}h (port 1 link {((dl & 0x0020) != 0 ? "up" : "down")})");
        var pdi = m.R8(Ecat.PdiControl);
        r.Add("PDI: SPI, EtherCAT Direct Mapped (82h)", pdi == 0x82, $"PDI control {pdi:X2}h");
    }

    ushort[] Sii(EtherCatMaster m)
    {
        var w = m.ReadSii();
        var crc = EtherCatMaster.ConfigCrc(w);
        r.Add("SII from the slave's EEPROM emulation: configuration area CRC", crc == (w[7] & 0xFF),
              $"{w.Length} words, CRC {w[7] & 0xFF:X2}h (computed {crc:X2}h), PDI control {w[0] & 0xFF:X2}h");
        uint product = (uint)(w[10] | w[11] << 16);
        var strings = EtherCatMaster.SiiStrings(w);
        r.Add("SII identity and strings", product == ProductCode && strings.Contains("FCU hardware test"),
              $"vendor {w[8] | w[9] << 16:X8}h, product {product:X8}h, revision {w[12] | w[13] << 16}; strings: {string.Join(", ", strings)}");
        var sms = m.SyncManagers;
        r.Add("SII SyncManagers: mailbox 1000h/1080h (128 bytes), process data 1100h/1400h",
              sms.Count == 4 && sms[0] == (0x1000, 128, 0x26) && sms[1] == (0x1080, 128, 0x22) && sms[2].Start == 0x1100 && sms[3].Start == 0x1400,
              string.Join("; ", sms.Select((s, n) => $"SM{n} {s.Start:X4}h {s.Length} bytes control {s.Control:X2}h")));
        return w;
    }

    void States(EtherCatMaster m)
    {
        var init = m.RequestState(Ecat.Init);
        r.Add("AL INIT", init.Ok, $"AL status {init.Status:X4}h");
        m.ConfigureSm(0, enable: false);
        m.ConfigureSm(1, enable: false);
        var refused = m.RequestState(Ecat.PreOp);
        r.Add("PRE-OP without the mailbox SyncManagers refused (0016h)", !refused.Ok && refused.Code == 0x0016,
              refused.Ok ? "accepted" : $"AL status {refused.Status:X4}h, code {refused.Code:X4}h");
        var skip = m.RequestState(Ecat.Op);
        r.Add("INIT -> OP refused (0011h, invalid state change)", !skip.Ok && skip.Code == 0x0011,
              skip.Ok ? "accepted" : $"code {skip.Code:X4}h");
        m.ConfigureMailbox();
        var preop = m.RequestState(Ecat.PreOp);
        r.Add("AL PRE-OP with the mailbox SyncManagers", preop.Ok, $"AL status {preop.Status:X4}h");
    }

    void Coe(EtherCatMaster m, ushort[] sii)
    {
        var vendor = m.SdoRead32(0x1018, 1);
        var product = m.SdoRead32(0x1018, 2);
        var revision = m.SdoRead32(0x1018, 3);
        r.Add("CoE SDO upload: identity 1018h equals the SII's",
              vendor == (uint)(sii[8] | sii[9] << 16) && product == (uint)(sii[10] | sii[11] << 16) && revision == (uint)(sii[12] | sii[13] << 16),
              $"vendor {vendor:X8}h, product {product:X8}h, revision {revision}");
        var name = System.Text.Encoding.ASCII.GetString(m.SdoRead(0x1008, 0));
        r.Add("CoE SDO upload, normal transfer: device name 1008h", name == "FCU hardware test", $"\"{name}\"");
        var objects = m.ObjectList();
        r.Add("CoE SDO information: object list", objects.Count == 13 && objects.Contains(0x1A00) && objects.Contains(Parameters),
              $"{objects.Count} objects: {string.Join(" ", objects.Select(x => x.ToString("X4")))}");
        Expect(m, "SDO upload of an object that does not exist aborted (06020000h)", () => m.SdoRead(0x5555, 0), 0x0602_0000);
        Expect(m, "SDO download to a read-only entry aborted (06010002h)", () => m.SdoWrite(Inputs, 1, [1, 0]), 0x0601_0002);
        Expect(m, "SDO upload of a subindex that does not exist aborted (06090011h)", () => m.SdoRead(Outputs, 9), 0x0609_0011);
        const uint pattern = 0xA5C3_1E79;
        m.SdoWrite(Parameters, 1, BitConverter.GetBytes(pattern));
        var back = m.SdoRead32(Parameters, 1);
        r.Add("CoE SDO download, read back (8000h:01, UDINT)", back == pattern, $"wrote {pattern:X8}h, read {back:X8}h");
    }

    void Expect(EtherCatMaster m, string name, Action call, uint code)
    {
        try
        {
            call();
            r.Add(name, false, "no abort");
        }
        catch (SdoAbort a)
        {
            r.Add(name, a.Code == code, $"abort {a.Code:X8}h");
        }
    }

    void ProcessData(EtherCatMaster m)
    {
        int outBytes = m.AssignedBytes(0x1C12), inBytes = m.AssignedBytes(0x1C13);
        r.Add("PDO assignment over CoE: 2 bytes out, 4 bytes in", outBytes == 2 && inBytes == 4, $"{outBytes} bytes out (1C12h), {inBytes} bytes in (1C13h)");
        m.ConfigureSm(2, outBytes + 2);
        m.ConfigureSm(3, inBytes);
        var wrong = m.RequestState(Ecat.SafeOp);
        r.Add("SAFE-OP with a wrong output SyncManager length refused (001Dh)", !wrong.Ok && wrong.Code == 0x001D,
              wrong.Ok ? "accepted" : $"code {wrong.Code:X4}h");
        m.ConfigureSm(2, outBytes);
        m.ConfigureFmmus(outBytes, inBytes);
        var safeop = m.RequestState(Ecat.SafeOp);
        r.Add("AL SAFE-OP (SyncManagers 2/3 and FMMUs set)", safeop.Ok, $"AL status {safeop.Status:X4}h");
        if (!safeop.Ok) return;

        var outputs = new byte[outBytes];
        m.Exchange(outputs, inBytes);  // valid outputs before OP
        m.WriteAlControl(Ecat.Op);
        ushort al = 0;
        var until = DateTime.UtcNow.AddSeconds(2);
        while (DateTime.UtcNow < until && (al & 0x1F) != Ecat.Op)
        {
            m.Exchange(outputs, inBytes);  // the watchdog stays fed while the slave takes OP
            al = m.R16(Ecat.AlStatus);
        }
        if (!r.Add("AL OP with cyclic process data", (al & 0x1F) == Ecat.Op, $"AL status {al:X4}h"))
            return;

        // the slave echoes 7000h:01 into 6000h:01 in its next pass (1 ms): every value must come back,
        // and the pass counter must move
        const int cycles = 2000;
        int echoed = 0, stale = 0;
        ushort firstPasses = 0, lastPasses = 0;
        var latencies = new List<double>();
        var sw = Stopwatch.StartNew();
        var worstGap = TimeSpan.Zero;
        var last = sw.Elapsed;
        for (int i = 0; i < cycles; ++i)
        {
            var value = (ushort)(0x1000 + i);
            BinaryPrimitives.WriteUInt16LittleEndian(outputs, value);
            var t0 = sw.Elapsed;
            byte[] inputs;
            int tries = 0;
            do
            {
                inputs = m.Exchange(outputs, inBytes);
                ++tries;
            } while (BinaryPrimitives.ReadUInt16LittleEndian(inputs) != value && sw.Elapsed - t0 < TimeSpan.FromMilliseconds(50));
            if (BinaryPrimitives.ReadUInt16LittleEndian(inputs) == value) { ++echoed; latencies.Add((sw.Elapsed - t0).TotalMilliseconds); }
            else ++stale;
            var passes = BinaryPrimitives.ReadUInt16LittleEndian(inputs.AsSpan(2));
            if (i == 0) firstPasses = passes;
            lastPasses = passes;
            var now = sw.Elapsed;
            if (now - last > worstGap) worstGap = now - last;
            last = now;
        }
        latencies.Sort();
        double P(double q) => latencies.Count == 0 ? 0 : latencies[(int)Math.Min(latencies.Count - 1, q * latencies.Count)];
        r.Add($"process data in OP: {cycles} output values echoed back through RxPDO and TxPDO", stale == 0,
              $"{echoed} echoed, {stale} not within 50 ms; round trip median {P(0.5):F1} ms, 99 % {P(0.99):F1} ms, " +
              $"{sw.Elapsed.TotalSeconds:F1} s, longest gap {worstGap.TotalMilliseconds:F0} ms; frames late from the adapter: {m.LateFrames}");
        int moved = (ushort)(lastPasses - firstPasses);
        r.Add("slave passes counted in the TxPDO (6000h:02)", moved > 0, $"{moved} passes in {sw.Elapsed.TotalSeconds:F1} s");

        // no more cycles: the SyncManager watchdog (100 ms) must take the slave to SAFE-OP + error
        // 001Bh and put the outputs to 0
        Thread.Sleep(500);
        al = m.R16(Ecat.AlStatus);
        var code = m.R16(Ecat.AlStatusCode);
        r.Add("SyncManager watchdog: SAFE-OP with error 001Bh after the cycles stop", al == (Ecat.SafeOp | 0x10) && code == 0x001B,
              $"AL status {al:X4}h, code {code:X4}h");
        m.WriteAlControl(Ecat.SafeOp | 0x10);  // acknowledge
        Thread.Sleep(20);
        var output = m.SdoRead16(Outputs, 1);
        var echo = m.SdoRead16(Inputs, 1);
        r.Add("outputs to 0 by the watchdog (7000h:01 and its echo 6000h:01)", output == 0 && echo == 0, $"7000h:01 = {output}, 6000h:01 = {echo}");
        var irq = m.SdoRead16(Inputs, 3);
        r.Add("IRQ line (PC14) low while an AL event was pending", irq > 0, $"seen {irq} times");
    }

    void Boot(EtherCatMaster m)
    {
        var init = m.RequestState(Ecat.Init);
        r.Add("back to INIT", init.Ok, $"AL status {init.Status:X4}h");
        var boot = m.RequestState(Ecat.Boot);
        r.Add("BOOT refused (0013h, bootstrap not supported)", !boot.Ok && boot.Code == 0x0013, boot.Ok ? "accepted" : $"code {boot.Code:X4}h");
    }

    void Errors(EtherCatMaster m)
    {
        var e = m.Read(0x0300, 20);  // RX error counters (port 0: 0300h invalid frame, 0301h RX error), forwarded 0308h, lost link 0310h
        int port0 = e[0] + e[1] + e[8] + e[16];
        r.Add("no frame errors or lost links on port 0", port0 == 0,
              $"invalid frames {e[0]}, RX errors {e[1]}, forwarded RX errors {e[8]}, lost links {e[16]}; processing unit errors {e[12]}, PDI errors {e[13]}");
    }
}
