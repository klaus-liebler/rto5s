// SPDX-License-Identifier: EUPL-1.2
//
// Small clients for the device's protocols, written against the wire so the checks see exactly
// what the device sends: TLS 1.3 (SslStream, the chain verified against the project CA only, the
// host name fcu.local), HTTP/1.1, WebSocket (RFC 6455), Modbus TCP and BACnet/IP.
using System.Buffers.Binary;
using System.Net;
using System.Net.Security;
using System.Net.Sockets;
using System.Security.Authentication;
using System.Security.Cryptography;
using System.Security.Cryptography.X509Certificates;
using System.Text;

namespace Rto5s.HwTest;

public sealed class Tls(IPAddress device, X509Certificate2 ca)
{
    public string LastError { get; private set; } = "";

    /// TLS 1.3 to port 443; the server certificate must chain to the CA (and nothing else) and
    /// name fcu.local.
    public SslStream Connect(int timeout_ms = 20_000)
    {
        var tcp = new TcpClient { ReceiveTimeout = timeout_ms, SendTimeout = timeout_ms, NoDelay = true };
        tcp.Connect(device, 443);
        var ssl = new SslStream(tcp.GetStream(), false, Validate);
        ssl.AuthenticateAsClient(new SslClientAuthenticationOptions
        {
            TargetHost = "fcu.local",
            EnabledSslProtocols = SslProtocols.Tls13,
            CertificateRevocationCheckMode = X509RevocationMode.NoCheck,
        });
        ssl.ReadTimeout = timeout_ms;
        return ssl;
    }

    bool Validate(object sender, X509Certificate? certificate, X509Chain? _, SslPolicyErrors errors)
    {
        if (certificate == null)
        {
            LastError = "no certificate";
            return false;
        }
        using var chain = new X509Chain();
        chain.ChainPolicy.TrustMode = X509ChainTrustMode.CustomRootTrust;
        chain.ChainPolicy.CustomTrustStore.Add(ca);
        chain.ChainPolicy.RevocationMode = X509RevocationMode.NoCheck;
        var leaf = new X509Certificate2(certificate);
        bool chained = chain.Build(leaf);
        bool name = (errors & SslPolicyErrors.RemoteCertificateNameMismatch) == 0;
        LastError = chained && name ? "" : $"chain {chained} ({string.Join(", ", chain.ChainStatus.Select(s => s.Status))}), name {name}";
        return chained && name;
    }
}

public static class Http
{
    public static (int status, Dictionary<string, string> fields, byte[] body) Request(
        Stream s, string method, string path, IDictionary<string, string>? headers = null, byte[]? body = null)
    {
        var h = new Dictionary<string, string> { ["Host"] = "fcu.local", ["Accept-Encoding"] = "gzip, deflate, br" };
        foreach (var (k, v) in headers ?? new Dictionary<string, string>())
            h[k] = v;
        if (body != null)
            h["Content-Length"] = body.Length.ToString();
        var request = $"{method} {path} HTTP/1.1\r\n" + string.Concat(h.Select(kv => $"{kv.Key}: {kv.Value}\r\n")) + "\r\n";
        s.Write(Encoding.ASCII.GetBytes(request));
        if (body != null)
            s.Write(body);
        return ReadResponse(s);
    }

    public static (int status, Dictionary<string, string> fields, byte[] body) ReadResponse(Stream s)
    {
        var buf = new List<byte>();
        var chunk = new byte[65536];
        int end;
        while ((end = IndexOf(buf, "\r\n\r\n"u8)) < 0)
        {
            int n = s.Read(chunk);
            if (n == 0)
                throw new IOException("closed during the headers");
            buf.AddRange(chunk.AsSpan(0, n));
        }
        var head = Encoding.ASCII.GetString(buf.GetRange(0, end).ToArray()).Split("\r\n");
        int status = int.Parse(head[0].Split(' ')[1]);
        var fields = head.Skip(1).Select(l => l.Split(':', 2)).Where(p => p.Length == 2)
            .ToDictionary(p => p[0].Trim().ToLowerInvariant(), p => p[1].Trim());
        int length = fields.TryGetValue("content-length", out var cl) ? int.Parse(cl) : 0;
        var body = buf.GetRange(end + 4, buf.Count - end - 4);
        while (body.Count < length)
        {
            int n = s.Read(chunk);
            if (n == 0)
                throw new IOException("closed during the body");
            body.AddRange(chunk.AsSpan(0, n));
        }
        return (status, fields, body.GetRange(0, length).ToArray());
    }

    public static int IndexOf(List<byte> data, ReadOnlySpan<byte> pattern)
    {
        for (int i = 0; i + pattern.Length <= data.Count; ++i)
        {
            bool match = true;
            for (int j = 0; j < pattern.Length && match; ++j)
                match = data[i + j] == pattern[j];
            if (match)
                return i;
        }
        return -1;
    }
}

/// WebSocket client over an open TLS stream (binary messages, masked, pings answered).
public sealed class WebSocket : IDisposable
{
    readonly SslStream s;
    readonly List<byte> buf = [];
    public int Status { get; }

    WebSocket(SslStream s, int status) { this.s = s; Status = status; }

    /// The upgrade with `origin`; returns the socket (101) or null with the status (-1: wrong accept).
    public static (WebSocket? ws, int status) Open(Tls tls, string origin)
    {
        var s = tls.Connect();
        var key = Convert.ToBase64String(RandomNumberGenerator.GetBytes(16));
        s.Write(Encoding.ASCII.GetBytes(
            $"GET /ws HTTP/1.1\r\nHost: fcu.local\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n" +
            $"Sec-WebSocket-Key: {key}\r\nSec-WebSocket-Version: 13\r\nOrigin: {origin}\r\n\r\n"));
        var head = new List<byte>();
        var one = new byte[1];
        while (Http.IndexOf(head, "\r\n\r\n"u8) < 0)
        {
            if (s.Read(one) == 0)
            {
                s.Dispose();
                return (null, 0);
            }
            head.Add(one[0]);
        }
        var text = Encoding.ASCII.GetString(head.ToArray());
        int status = int.Parse(text.Split(' ')[1]);
        if (status != 101)
        {
            s.Dispose();
            return (null, status);
        }
        var expected = Convert.ToBase64String(SHA1.HashData(Encoding.ASCII.GetBytes(key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11")));
        if (!text.Contains($"Sec-WebSocket-Accept: {expected}"))
        {
            s.Dispose();
            return (null, -1);
        }
        return (new WebSocket(s, 101), 101);
    }

    public void Send(ReadOnlySpan<byte> payload, int opcode = 2)
    {
        var frame = new List<byte> { (byte)(0x80 | opcode) };
        if (payload.Length < 126)
            frame.Add((byte)(0x80 | payload.Length));
        else
            frame.AddRange([0x80 | 126, (byte)(payload.Length >> 8), (byte)payload.Length]);
        var mask = RandomNumberGenerator.GetBytes(4);
        frame.AddRange(mask);
        for (int i = 0; i < payload.Length; ++i)
            frame.Add((byte)(payload[i] ^ mask[i & 3]));
        lock (s)
            s.Write(frame.ToArray());
    }

    void Need(int n)
    {
        var chunk = new byte[65536];
        while (buf.Count < n)
        {
            int got = s.Read(chunk);
            if (got == 0)
                throw new IOException("websocket closed");
            buf.AddRange(chunk.AsSpan(0, got));
        }
    }

    public (int opcode, byte[] payload) Frame()
    {
        Need(2);
        int opcode = buf[0] & 0x0F, n = buf[1] & 0x7F, pos = 2;
        if (n == 126)
        {
            Need(4);
            n = (buf[2] << 8) | buf[3];
            pos = 4;
        }
        Need(pos + n);
        var payload = buf.GetRange(pos, n).ToArray();
        buf.RemoveRange(0, pos + n);
        if (opcode == 0x9)  // ping: answer like a browser does
            Send(payload, 0xA);
        return (opcode, payload);
    }

    /// The next binary message whose first byte is `type`.
    public byte[] Message(byte type, int timeout_ms = 5000)
    {
        s.ReadTimeout = timeout_ms;
        for (; ; )
        {
            var (opcode, payload) = Frame();
            if (opcode == 2 && payload.Length > 0 && payload[0] == type)
                return payload;
        }
    }

    /// True once the device closed the connection (reads until EOF or `seconds`).
    public bool ClosedWithin(double seconds)
    {
        var deadline = DateTime.UtcNow.AddSeconds(seconds);
        s.ReadTimeout = 1000;
        var chunk = new byte[4096];
        while (DateTime.UtcNow < deadline)
        {
            try
            {
                if (s.Read(chunk) == 0)
                    return true;  // status frames and the ping are ignored: a silent client
            }
            catch (IOException e) when (e.InnerException is SocketException { SocketErrorCode: SocketError.TimedOut }) { }
            catch (IOException) { return true; }
        }
        return false;
    }

    public void Dispose() => s.Dispose();
}

/// Minimal Modbus TCP client: read/write holding and input registers.
public sealed class ModbusClient : IDisposable
{
    readonly TcpClient tcp;
    readonly NetworkStream s;
    ushort tid;

    public ModbusClient(IPAddress device)
    {
        tcp = new TcpClient { ReceiveTimeout = 5000, SendTimeout = 5000, NoDelay = true };
        tcp.Connect(device, 502);
        s = tcp.GetStream();
    }

    public byte[] Request(byte[] pdu)
    {
        tid++;
        var frame = new byte[7 + pdu.Length];
        BinaryPrimitives.WriteUInt16BigEndian(frame, tid);
        BinaryPrimitives.WriteUInt16BigEndian(frame.AsSpan(4), (ushort)(pdu.Length + 1));
        frame[6] = 1;
        pdu.CopyTo(frame, 7);
        s.Write(frame);
        var header = new byte[7];
        s.ReadExactly(header);
        if (BinaryPrimitives.ReadUInt16BigEndian(header) != tid || header[2] != 0 || header[3] != 0 || header[6] != 1)
            throw new InvalidDataException($"bad MBAP {Convert.ToHexString(header)}");
        var reply = new byte[BinaryPrimitives.ReadUInt16BigEndian(header.AsSpan(4)) - 1];
        s.ReadExactly(reply);
        return reply;
    }

    public ushort[] Read(byte fc, ushort start, ushort count)
    {
        var r = Request([fc, (byte)(start >> 8), (byte)start, (byte)(count >> 8), (byte)count]);
        if (r[0] != fc)
            throw new InvalidDataException($"exception {Convert.ToHexString(r)}");
        return Enumerable.Range(0, count).Select(i => BinaryPrimitives.ReadUInt16BigEndian(r.AsSpan(2 + 2 * i))).ToArray();
    }

    public byte[] Write(ushort address, ushort value) =>
        Request([0x06, (byte)(address >> 8), (byte)address, (byte)(value >> 8), (byte)value]);

    public void Dispose() => tcp.Dispose();
}

public static class Bacnet
{
    public const int Port = 47808;

    /// BVLC (Original-Unicast/-Broadcast-NPDU) + NPDU without routing + APDU.
    public static byte[] Frame(byte[] apdu, byte function = 0x0A, bool expecting_reply = true)
    {
        var npdu = new List<byte> { 0x01, (byte)(expecting_reply ? 0x04 : 0x00) };
        npdu.AddRange(apdu);
        int length = 4 + npdu.Count;
        return [0x81, function, (byte)(length >> 8), (byte)length, .. npdu];
    }

    public static byte[] Apdu(byte[] datagram)
    {
        if (datagram.Length < 6 || datagram[0] != 0x81 || BinaryPrimitives.ReadUInt16BigEndian(datagram.AsSpan(2)) != datagram.Length)
            throw new InvalidDataException($"not a BVLC message: {Convert.ToHexString(datagram)}");
        return datagram[6..];
    }

    public static uint Object(uint type, uint instance) => (type << 22) | instance;

    public static byte[] Be(uint v) => [(byte)(v >> 24), (byte)(v >> 16), (byte)(v >> 8), (byte)v];

    /// A confirmed request from an ephemeral port; the response APDU.
    public static byte[] Request(IPAddress host, IPAddress device, byte[] apdu, int timeout_ms = 5000)
    {
        using var udp = new UdpClient(new IPEndPoint(host, 0));
        udp.Client.ReceiveTimeout = timeout_ms;
        udp.Send(Frame(apdu), new IPEndPoint(device, Port));
        var from = new IPEndPoint(IPAddress.Any, 0);
        return Apdu(udp.Receive(ref from));
    }

    public static byte[] ReadProperty(IPAddress host, IPAddress device, byte invoke, uint object_id, byte property) =>
        Request(host, device, [0x00, 0x05, invoke, 0x0C, 0x0C, .. Be(object_id), 0x19, property]);
}
