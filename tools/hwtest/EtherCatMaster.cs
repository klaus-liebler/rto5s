// SPDX-License-Identifier: EUPL-1.2
//
// A minimal EtherCAT master over raw Ethernet (EtherType 0x88A4) through Npcap's wpcap.dll: what a
// master does on the wire, datagram by datagram (ETG.1000.4), enough to test one slave - station
// address, ESC registers, the SII through the EEPROM interface, AL states, the CoE mailbox (SDO
// upload/download, SDO information) and cyclic process data through FMMUs (LWR/LRD).
//
// The PC's adapter is connected directly to the FCU's EtherCAT port A (IN). The frame comes back from
// the ESC with the locally administered bit set in the source address; Npcap also shows the frame on
// its way out, which is skipped.
using System.Buffers.Binary;
using System.Net.NetworkInformation;
using System.Runtime.InteropServices;

namespace Rto5s.HwTest;

public class EtherCatException(string message) : Exception(message);

/// Raw Ethernet through Npcap (C:\Windows\System32\Npcap\wpcap.dll), immediate mode.
sealed class NpcapLink : IDisposable
{
    const string Lib = "wpcap.dll";
    static NpcapLink()
    {
        NativeLibrary.SetDllImportResolver(typeof(NpcapLink).Assembly, (name, _, _) =>
            name == Lib && NativeLibrary.TryLoad(Path.Combine(Environment.SystemDirectory, "Npcap", Lib), out var h) ? h : IntPtr.Zero);
    }

    [StructLayout(LayoutKind.Sequential)]
    struct BpfProgram { public uint Length; public IntPtr Instructions; }
    [StructLayout(LayoutKind.Sequential)]
    struct PacketHeader { public int Seconds, Microseconds; public uint CapturedLength, Length; }  // timeval: two 32-bit longs on Windows

    [DllImport(Lib)] static extern IntPtr pcap_create(string device, byte[] error);
    [DllImport(Lib)] static extern int pcap_set_snaplen(IntPtr p, int n);
    [DllImport(Lib)] static extern int pcap_set_promisc(IntPtr p, int on);
    [DllImport(Lib)] static extern int pcap_set_immediate_mode(IntPtr p, int on);
    [DllImport(Lib)] static extern int pcap_set_timeout(IntPtr p, int ms);
    [DllImport(Lib)] static extern int pcap_activate(IntPtr p);
    [DllImport(Lib)] static extern int pcap_compile(IntPtr p, ref BpfProgram program, string filter, int optimize, uint netmask);
    [DllImport(Lib)] static extern int pcap_setfilter(IntPtr p, ref BpfProgram program);
    [DllImport(Lib)] static extern void pcap_freecode(ref BpfProgram program);
    [DllImport(Lib)] static extern int pcap_sendpacket(IntPtr p, byte[] data, int size);
    [DllImport(Lib)] static extern int pcap_next_ex(IntPtr p, out IntPtr header, out IntPtr data);
    [DllImport(Lib)] static extern IntPtr pcap_geterr(IntPtr p);
    [DllImport(Lib)] static extern void pcap_close(IntPtr p);

    IntPtr handle;
    public byte[] Mac { get; }
    public string Description { get; }

    public NpcapLink(string adapter)
    {
        var nic = NetworkInterface.GetAllNetworkInterfaces().FirstOrDefault(n =>
                      n.Name.Equals(adapter, StringComparison.OrdinalIgnoreCase) || n.Id.Trim('{', '}').Equals(adapter.Trim('{', '}'), StringComparison.OrdinalIgnoreCase))
                  ?? throw new EtherCatException($"no network adapter named {adapter}");
        Mac = nic.GetPhysicalAddress().GetAddressBytes();
        Description = $"{nic.Name} ({nic.Description})";
        var error = new byte[512];
        try { handle = pcap_create($@"\Device\NPF_{nic.Id}", error); }
        catch (DllNotFoundException) { throw new EtherCatException("Npcap is not installed (wpcap.dll)"); }
        if (handle == IntPtr.Zero)
            throw new EtherCatException($"Npcap: {System.Text.Encoding.ASCII.GetString(error).TrimEnd('\0')}");
        pcap_set_snaplen(handle, 2048);
        pcap_set_promisc(handle, 1);
        pcap_set_immediate_mode(handle, 1);
        pcap_set_timeout(handle, 1);
        var program = new BpfProgram();
        if (pcap_activate(handle) < 0 || pcap_compile(handle, ref program, "ether proto 0x88a4", 1, 0xFFFFFFFF) < 0 ||
            pcap_setfilter(handle, ref program) < 0)
            throw new EtherCatException($"Npcap on {nic.Name}: {Marshal.PtrToStringAnsi(pcap_geterr(handle))}");
        pcap_freecode(ref program);
    }

    public void Send(byte[] frame)
    {
        if (pcap_sendpacket(handle, frame, frame.Length) != 0)
            throw new EtherCatException($"send: {Marshal.PtrToStringAnsi(pcap_geterr(handle))}");
    }

    /// The next EtherCAT frame that is not our own, or null after `timeout`.
    public byte[]? Receive(TimeSpan timeout)
    {
        var deadline = DateTime.UtcNow + timeout;
        do
        {
            if (pcap_next_ex(handle, out var header, out var data) != 1)
                continue;
            var h = Marshal.PtrToStructure<PacketHeader>(header);
            var raw = new byte[h.CapturedLength];
            Marshal.Copy(data, raw, 0, raw.Length);
            if (raw.Length >= 12 && raw.AsSpan(6, 6).SequenceEqual(Mac))
                continue;  // our own frame on its way out
            return raw;
        } while (DateTime.UtcNow < deadline);
        return null;
    }

    public void Dispose()
    {
        if (handle != IntPtr.Zero) pcap_close(handle);
        handle = IntPtr.Zero;
    }
}

public static class Ecat
{
    // datagram commands (ETG.1000.4 table 12)
    public const byte Aprd = 1, Apwr = 2, Fprd = 4, Fpwr = 5, Brd = 7, Lrd = 10, Lwr = 11;
    // ESC registers (ETG.1000.4, LAN9253 DS00003421)
    public const ushort Station = 0x0010, DlStatus = 0x0110, AlControl = 0x0120, AlStatus = 0x0130, AlStatusCode = 0x0134,
                        PdiControl = 0x0140, EepromConfig = 0x0500, EepromStatus = 0x0502, EepromAddress = 0x0504, EepromData = 0x0508;
    public const byte Init = 1, PreOp = 2, Boot = 3, SafeOp = 4, Op = 8;
    public const uint LogicalOutputs = 0x0001_0000, LogicalInputs = 0x0002_0000;
    public static string StateName(int s) => (s & 0x0F) switch { 1 => "INIT", 2 => "PRE-OP", 3 => "BOOT", 4 => "SAFE-OP", 8 => "OP", var x => $"state {x}" };
}

public sealed record Datagram(byte Command, byte Index, ushort Adp, ushort Ado, byte[] Data, ushort Wkc);

/// One slave at station address 0x1001 (the first on the bus).
public sealed class EtherCatMaster : IDisposable
{
    public const ushort StationAddress = 0x1001;
    readonly NpcapLink link;
    readonly Action<string>? trace;
    byte index;
    byte mailboxCounter;
    /// (start, length, control) of the SyncManagers from the SII's category 41.
    public List<(ushort Start, ushort Length, byte Control)> SyncManagers { get; private set; } = [];
    public int LateFrames { get; private set; }
    public string Adapter => link.Description;

    public EtherCatMaster(string adapter, Action<string>? trace = null)
    {
        link = new NpcapLink(adapter);
        this.trace = trace;
    }

    public void Dispose() => link.Dispose();

    static byte[] BuildFrame(byte[] source, Datagram d)
    {
        int body = 10 + d.Data.Length + 2;
        var frame = new byte[Math.Max(60, 14 + 2 + body)];
        frame.AsSpan(0, 6).Fill(0xFF);
        source.CopyTo(frame, 6);
        BinaryPrimitives.WriteUInt16BigEndian(frame.AsSpan(12), 0x88A4);
        BinaryPrimitives.WriteUInt16LittleEndian(frame.AsSpan(14), (ushort)(body | 1 << 12));  // length, type 1 (commands)
        var p = frame.AsSpan(16);
        p[0] = d.Command;
        p[1] = d.Index;
        BinaryPrimitives.WriteUInt16LittleEndian(p[2..], d.Adp);
        BinaryPrimitives.WriteUInt16LittleEndian(p[4..], d.Ado);
        BinaryPrimitives.WriteUInt16LittleEndian(p[6..], (ushort)d.Data.Length);  // one datagram: no "more" bit
        BinaryPrimitives.WriteUInt16LittleEndian(p[8..], 0);
        d.Data.CopyTo(p[10..]);
        return frame;  // working counter 0
    }

    static Datagram? ParseFrame(byte[] f)
    {
        if (f.Length < 28 || BinaryPrimitives.ReadUInt16BigEndian(f.AsSpan(12)) != 0x88A4)
            return null;
        var p = f.AsSpan(16);
        int n = BinaryPrimitives.ReadUInt16LittleEndian(p[6..]) & 0x7FF;
        if (16 + 10 + n + 2 > f.Length)
            return null;
        return new Datagram(p[0], p[1], BinaryPrimitives.ReadUInt16LittleEndian(p[2..]), BinaryPrimitives.ReadUInt16LittleEndian(p[4..]),
                            p.Slice(10, n).ToArray(), BinaryPrimitives.ReadUInt16LittleEndian(p[(10 + n)..]));
    }

    /// One datagram. The ESC answers within microseconds, but a USB adapter with Npcap now and then
    /// holds a received frame back for 100 ms and more: up to five attempts; an answer with an older
    /// index is skipped.
    public Datagram Do(byte command, ushort adp, ushort ado, byte[] data)
    {
        index++;
        var frame = BuildFrame(link.Mac, new Datagram(command, index, adp, ado, data, 0));
        for (int attempt = 0; attempt < 5; ++attempt)
        {
            link.Send(frame);
            var deadline = DateTime.UtcNow.AddMilliseconds(250);
            for (byte[]? reply; (reply = link.Receive(deadline - DateTime.UtcNow)) != null;)
            {
                var d = ParseFrame(reply);
                if (d == null || d.Index != index)
                    continue;  // a late answer to an earlier datagram
                if (attempt > 0) LateFrames++;
                trace?.Invoke($"cmd {command} adp {adp:x4} ado {ado:x4} -> wkc {d.Wkc} {Convert.ToHexString(d.Data.AsSpan(0, Math.Min(16, d.Data.Length)))}");
                return d;
            }
        }
        throw new EtherCatException("no frame came back - cable on port A (IN)? adapter?");
    }

    public byte[] Read(ushort ado, int n)
    {
        var d = Do(Ecat.Fprd, StationAddress, ado, new byte[n]);
        return d.Wkc == 1 ? d.Data : throw new EtherCatException($"FPRD {ado:x4}: working counter {d.Wkc}");
    }
    public void Write(ushort ado, byte[] data)
    {
        var d = Do(Ecat.Fpwr, StationAddress, ado, data);
        if (d.Wkc != 1) throw new EtherCatException($"FPWR {ado:x4}: working counter {d.Wkc}");
    }
    public byte R8(ushort ado) => Read(ado, 1)[0];
    public ushort R16(ushort ado) => BinaryPrimitives.ReadUInt16LittleEndian(Read(ado, 2));
    static byte[] U16(int v) => [(byte)v, (byte)(v >> 8)];
    static byte[] U32(uint v) { var b = new byte[4]; BinaryPrimitives.WriteUInt32LittleEndian(b, v); return b; }

    /// Slaves on the bus (BRD), then station address 0x1001 for the first one (APWR).
    public int InitBus()
    {
        int count = Do(Ecat.Brd, 0, 0x0000, new byte[2]).Wkc;
        if (count > 0 && Do(Ecat.Apwr, 0, Ecat.Station, U16(StationAddress)).Wkc != 1)
            throw new EtherCatException("setting the station address failed");
        return count;
    }

    // ---- SII through the EEPROM interface ------------------------------------------------------
    byte[] EepromRead(uint word)
    {
        var deadline = DateTime.UtcNow.AddSeconds(1);
        while ((R16(Ecat.EepromStatus) & 0x8000) != 0)
            if (DateTime.UtcNow > deadline) throw new EtherCatException("EEPROM interface stays busy");
        Write(Ecat.EepromAddress, U32(word));
        Write(Ecat.EepromStatus, U16(0x0100));  // command: read
        ushort status;
        while (((status = R16(Ecat.EepromStatus)) & 0x8000) != 0)
        {
            if (DateTime.UtcNow > deadline) throw new EtherCatException($"EEPROM read of word {word:x}: no answer from the slave's emulation");
            Thread.Sleep(2);
        }
        if ((status & 0x6000) != 0) throw new EtherCatException($"EEPROM read of word {word:x}: error bits {status:x4}");
        return Read(Ecat.EepromData, (status & 0x40) != 0 ? 8 : 4);
    }

    /// The SII up to the categories' end marker; the SyncManager category into SyncManagers.
    public ushort[] ReadSii(int maxWords = 512)
    {
        Write(Ecat.EepromConfig, [0x02]);  // the EEPROM to EtherCAT
        Write(Ecat.EepromConfig, [0x00]);
        var words = new List<ushort>();
        while (words.Count < maxWords)
        {
            var data = EepromRead((uint)words.Count);
            for (int i = 0; i + 1 < data.Length; i += 2) words.Add(BinaryPrimitives.ReadUInt16LittleEndian(data.AsSpan(i)));
            if (words.Count > 0x40 && SiiEnd(words) != null) break;
        }
        var w = words.ToArray();
        SyncManagers = SiiSyncManagers(w);
        return w;
    }

    public static int? SiiEnd(IReadOnlyList<ushort> w)
    {
        for (int pos = 0x40; pos + 1 < w.Count; pos += 2 + w[pos + 1])
            if (w[pos] == 0xFFFF) return pos;
        return null;
    }

    public static List<(ushort, ushort, byte)> SiiSyncManagers(ushort[] w)
    {
        for (int pos = 0x40; pos + 1 < w.Length && w[pos] != 0xFFFF; pos += 2 + w[pos + 1])
        {
            if (w[pos] != 41) continue;
            var list = new List<(ushort, ushort, byte)>();
            for (int n = 0; n < w[pos + 1] / 4; ++n)
            {
                int b = pos + 2 + 4 * n;
                list.Add((w[b], w[b + 1], (byte)w[b + 2]));
            }
            return list;
        }
        return [];
    }

    public static List<string> SiiStrings(ushort[] w)
    {
        for (int pos = 0x40; pos + 1 < w.Length && w[pos] != 0xFFFF; pos += 2 + w[pos + 1])
        {
            if (w[pos] != 10) continue;
            var body = w.Skip(pos + 2).Take(w[pos + 1]).SelectMany(x => new[] { (byte)x, (byte)(x >> 8) }).ToArray();
            var list = new List<string>();
            int p = 1;
            for (int k = 0; k < body[0] && p < body.Length; ++k)
            {
                int n = body[p];
                list.Add(System.Text.Encoding.ASCII.GetString(body, p + 1, Math.Min(n, body.Length - p - 1)));
                p += 1 + n;
            }
            return list;
        }
        return [];
    }

    /// CRC-8 of the configuration area (words 0..6), x^8+x^2+x+1, initial FFh (ETG.2010).
    public static byte ConfigCrc(ushort[] w)
    {
        int crc = 0xFF;
        for (int i = 0; i < 14; ++i)
        {
            crc ^= (w[i / 2] >> (8 * (i % 2))) & 0xFF;
            for (int b = 0; b < 8; ++b) crc = (crc & 0x80) != 0 ? ((crc << 1) ^ 0x07) & 0xFF : (crc << 1) & 0xFF;
        }
        return (byte)crc;
    }

    // ---- AL state machine ----------------------------------------------------------------------
    /// AL control is a mailbox in the LAN9253 (Device Emulation off): working counter 0 until the
    /// slave has read the previous request - write again until it takes it.
    public void WriteAlControl(int value)
    {
        var deadline = DateTime.UtcNow.AddSeconds(1);
        while (Do(Ecat.Fpwr, StationAddress, Ecat.AlControl, U16(value)).Wkc != 1)
        {
            if (DateTime.UtcNow > deadline) throw new EtherCatException($"AL control {value:x4}: the slave does not read it");
            Thread.Sleep(5);
        }
    }

    /// Requests `state`: (reached, AL status, AL status code); a refusal is acknowledged.
    public (bool Ok, ushort Status, ushort Code) RequestState(byte state, double seconds = 2.0)
    {
        WriteAlControl(state);
        var deadline = DateTime.UtcNow.AddSeconds(seconds);
        ushort al;
        do
        {
            al = R16(Ecat.AlStatus);
            if ((al & 0x10) != 0)
            {
                var code = R16(Ecat.AlStatusCode);
                WriteAlControl((al & 0x0F) | 0x10);  // acknowledge
                Thread.Sleep(20);
                return (false, al, code);
            }
            if ((al & 0x0F) == state) return (true, al, 0);
            Thread.Sleep(5);
        } while (DateTime.UtcNow < deadline);
        return (false, al, 0);
    }

    // ---- SyncManagers and FMMUs ----------------------------------------------------------------
    public void ConfigureSm(int n, int? length = null, bool enable = true)
    {
        var (start, siiLength, control) = SyncManagers[n];
        int len = length ?? siiLength;
        var at = (ushort)(0x0800 + 8 * n);
        Write((ushort)(at + 6), [0]);  // disabled: start, length and control writable
        Write(at, [(byte)start, (byte)(start >> 8), (byte)len, (byte)(len >> 8), control]);
        Write((ushort)(at + 6), [(byte)(enable && len > 0 ? 1 : 0)]);
    }

    /// The mailbox SyncManagers as the SII says: a new mailbox session (counter from 1). Call in INIT:
    /// the slave forgets the previous session's counter only there.
    public void ConfigureMailbox()
    {
        ConfigureSm(0);
        ConfigureSm(1);
        mailboxCounter = 0;
    }

    public void ConfigureFmmus(int outBytes, int inBytes)
    {
        (uint Logical, int Length, ushort Physical, byte Kind)[] fmmus =
            [(Ecat.LogicalOutputs, outBytes, SyncManagers[2].Start, 2), (Ecat.LogicalInputs, inBytes, SyncManagers[3].Start, 1)];
        for (int n = 0; n < fmmus.Length; ++n)
        {
            var f = fmmus[n];
            var b = new byte[16];
            BinaryPrimitives.WriteUInt32LittleEndian(b, f.Logical);
            BinaryPrimitives.WriteUInt16LittleEndian(b.AsSpan(4), (ushort)f.Length);
            b[6] = 0;  // logical start bit
            b[7] = 7;  // logical end bit
            BinaryPrimitives.WriteUInt16LittleEndian(b.AsSpan(8), f.Physical);
            b[10] = 0;  // physical start bit
            b[11] = f.Kind;  // 1 read (inputs), 2 write (outputs)
            b[12] = (byte)(f.Length > 0 ? 1 : 0);
            Write((ushort)(0x0600 + 16 * n), b);
        }
    }

    /// One process data cycle: outputs (LWR), then inputs (LRD).
    public byte[] Exchange(byte[] outputs, int inBytes)
    {
        if (outputs.Length > 0)
        {
            var d = Do(Ecat.Lwr, unchecked((ushort)Ecat.LogicalOutputs), (ushort)(Ecat.LogicalOutputs >> 16), outputs);
            if (d.Wkc != 1) throw new EtherCatException($"LWR outputs: working counter {d.Wkc}");
        }
        if (inBytes == 0) return [];
        var r = Do(Ecat.Lrd, unchecked((ushort)Ecat.LogicalInputs), (ushort)(Ecat.LogicalInputs >> 16), new byte[inBytes]);
        return r.Wkc == 1 ? r.Data : throw new EtherCatException($"LRD inputs: working counter {r.Wkc}");
    }

    // ---- CoE over the mailbox (ETG.1000.6 5.6) --------------------------------------------------
    public (byte Type, byte[] Body) Mailbox(byte type, byte[] data, double seconds = 1.0)
    {
        var (outStart, outSize, _) = SyncManagers[0];
        var deadline = DateTime.UtcNow.AddSeconds(seconds);
        while ((R8(0x0805) & 0x08) != 0)  // SM0 still full: the slave has not read the last one
        {
            if (DateTime.UtcNow > deadline) throw new EtherCatException("mailbox: the slave does not read SM0");
            Thread.Sleep(2);
        }
        mailboxCounter = (byte)(mailboxCounter % 7 + 1);
        var frame = new byte[outSize];  // the whole buffer: its last byte marks it full
        BinaryPrimitives.WriteUInt16LittleEndian(frame, (ushort)data.Length);
        frame[5] = (byte)(type | mailboxCounter << 4);
        data.CopyTo(frame, 6);
        Write(outStart, frame);
        return MailboxReceive(seconds);
    }

    public (byte Type, byte[] Body) MailboxReceive(double seconds = 1.0)
    {
        var (inStart, inSize, _) = SyncManagers[1];
        var deadline = DateTime.UtcNow.AddSeconds(seconds);
        while ((R8(0x080D) & 0x08) == 0)  // SM1 full: the slave's response
        {
            if (DateTime.UtcNow > deadline) throw new EtherCatException($"mailbox: no response within {seconds} s");
            Thread.Sleep(2);
        }
        var b = Read(inStart, inSize);  // the whole buffer: reading its last byte frees it
        int length = BinaryPrimitives.ReadUInt16LittleEndian(b);
        var type = (byte)(b[5] & 0x0F);
        var body = b.AsSpan(6, Math.Min(length, b.Length - 6)).ToArray();
        if (type == 0)
            throw new EtherCatException($"mailbox error {(body.Length >= 4 ? BinaryPrimitives.ReadUInt16LittleEndian(body.AsSpan(2)) : 0):x4}");
        return (type, body);
    }

    byte[] Sdo(byte command, ushort idx, byte sub, byte[] data, byte[]? more = null)
    {
        var req = new byte[10 + (more?.Length ?? 0)];
        BinaryPrimitives.WriteUInt16LittleEndian(req, 2 << 12);  // CoE service: SDO request
        req[2] = command;
        BinaryPrimitives.WriteUInt16LittleEndian(req.AsSpan(3), idx);
        req[5] = sub;
        data.CopyTo(req, 6);
        more?.CopyTo(req, 10);
        var (type, r) = Mailbox(3, req);
        if (type != 3 || r.Length < 10) throw new EtherCatException($"SDO {idx:x4}:{sub}: unexpected response {Convert.ToHexString(r)}");
        if (r[2] == 0x80) throw new SdoAbort(idx, sub, BinaryPrimitives.ReadUInt32LittleEndian(r.AsSpan(6)));
        return r;
    }

    public byte[] SdoRead(ushort idx, byte sub)
    {
        var r = Sdo(0x40, idx, sub, new byte[4]);
        if ((r[2] & 0x02) != 0)  // expedited
            return r.AsSpan(6, (r[2] & 0x01) != 0 ? 4 - ((r[2] >> 2) & 3) : 4).ToArray();
        int n = (int)BinaryPrimitives.ReadUInt32LittleEndian(r.AsSpan(6));
        return r.AsSpan(10, Math.Min(n, r.Length - 10)).ToArray();
    }

    public void SdoWrite(ushort idx, byte sub, byte[] value)
    {
        if (value.Length <= 4)
        {
            var data = new byte[4];
            value.CopyTo(data, 0);
            Sdo((byte)(0x23 | (4 - value.Length) << 2), idx, sub, data);  // expedited, size indicated
        }
        else
        {
            Sdo(0x21, idx, sub, U32((uint)value.Length), value);
        }
    }

    public ushort SdoRead16(ushort idx, byte sub) => BinaryPrimitives.ReadUInt16LittleEndian(SdoRead(idx, sub));
    public uint SdoRead32(ushort idx, byte sub) => BinaryPrimitives.ReadUInt32LittleEndian(SdoRead(idx, sub));

    /// SDO information, get OD list (all objects): the indexes, over as many fragments as it takes.
    public List<ushort> ObjectList()
    {
        var req = new byte[8];
        BinaryPrimitives.WriteUInt16LittleEndian(req, 8 << 12);  // CoE service: SDO information
        req[2] = 1;  // get OD list request
        BinaryPrimitives.WriteUInt16LittleEndian(req.AsSpan(6), 1);  // list type: all objects
        var (_, r) = Mailbox(3, req);
        var body = new List<byte>();
        while (true)
        {
            if ((r[2] & 0x7F) == 7) throw new EtherCatException($"SDO information: error {BinaryPrimitives.ReadUInt32LittleEndian(r.AsSpan(6)):x8}");
            body.AddRange(r.AsSpan(6).ToArray());
            if ((r[2] & 0x80) == 0) break;  // no more fragments
            (_, r) = MailboxReceive();
        }
        var list = new List<ushort>();
        for (int i = 2; i + 1 < body.Count; i += 2) list.Add((ushort)(body[i] | body[i + 1] << 8));
        return list;
    }

    /// Bytes of the assigned PDOs (1C12h: RxPDO, 1C13h: TxPDO) from their mappings.
    public int AssignedBytes(ushort assign)
    {
        int bits = 0;
        for (int k = 1; k <= SdoRead(assign, 0)[0]; ++k)
        {
            var pdo = SdoRead16(assign, (byte)k);
            for (int e = 1; e <= SdoRead(pdo, 0)[0]; ++e)
                bits += (int)(SdoRead32(pdo, (byte)e) & 0xFF);
        }
        return (bits + 7) / 8;
    }
}

public sealed class SdoAbort(ushort index, byte sub, uint code) : EtherCatException($"SDO {index:x4}:{sub}: abort {code:x8}")
{
    public uint Code { get; } = code;
}
