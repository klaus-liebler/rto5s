// SPDX-License-Identifier: EUPL-1.2
//
// The PC's side of the network the FCU lives in during the test, on the test adapter only:
// a DHCP server (one lease, 20 s, so the renewal shows), a DNS server (pool.ntp.org and mqtt.test
// -> the PC), an SNTP server (port 12300) and a minimal MQTT 3.1.1 broker for the firmware's client.
// The same behaviour as emulation/net_test.py, so the board and Renode see the same network.
using System.Buffers.Binary;
using System.Net;
using System.Net.Sockets;
using System.Text;

namespace Rto5s.HwTest;

public sealed class HostServices : IDisposable
{
    public const int LeaseSeconds = 20;
    public const int SntpPort = 12300;
    readonly IPAddress host, device;
    readonly CancellationTokenSource stop = new();
    readonly List<UdpClient> sockets = [];
    public List<string> DhcpLog { get; } = [];
    public List<string> DnsLog { get; } = [];
    /// null with `broker: false` (an external broker such as Paho's interoperability broker serves 1883)
    public MqttBroker? Broker { get; }

    public HostServices(IPAddress host, IPAddress device, bool broker = true)
    {
        this.host = host;
        this.device = device;
        Serve(67, Dhcp, broadcast: true);
        Serve(53, Dns);
        Serve(SntpPort, Sntp);
        Broker = broker ? new MqttBroker(host) : null;
    }

    void Serve(int port, Func<byte[], IPEndPoint, (byte[] reply, IPEndPoint to)?> handler, bool broadcast = false)
    {
        var udp = new UdpClient(new IPEndPoint(host, port)) { EnableBroadcast = broadcast };
        udp.Client.IOControl(-1744830452 /* SIO_UDP_CONNRESET */, [0, 0, 0, 0], null);
        sockets.Add(udp);
        _ = Task.Run(async () =>
        {
            while (!stop.IsCancellationRequested)
            {
                try
                {
                    var r = await udp.ReceiveAsync(stop.Token);
                    if (handler(r.Buffer, r.RemoteEndPoint) is { } answer)
                        await udp.SendAsync(answer.reply, answer.to);
                }
                catch (OperationCanceledException) { return; }
                catch (ObjectDisposedException) { return; }
                catch (SocketException) { }
            }
        });
    }

    static readonly byte[] cookie = [99, 130, 83, 99];

    (byte[], IPEndPoint)? Dhcp(byte[] d, IPEndPoint from)
    {
        if (d.Length < 240 || d[0] != 1 || !d.AsSpan(236, 4).SequenceEqual(cookie))
            return null;
        var opts = new Dictionary<int, byte[]>();
        for (int pos = 240; pos < d.Length && d[pos] != 255;)
        {
            if (d[pos] == 0) { pos++; continue; }
            if (pos + 1 >= d.Length) break;
            opts[d[pos]] = d.AsSpan(pos + 2, Math.Min(d[pos + 1], d.Length - pos - 2)).ToArray();
            pos += 2 + d[pos + 1];
        }
        int type = opts.TryGetValue(53, out var t) && t.Length > 0 ? t[0] : 0;
        if (type != 1 && type != 3)
            return null;
        var ciaddr = d.AsSpan(12, 4).ToArray();
        bool renew = ciaddr.Any(b => b != 0);
        lock (DhcpLog) DhcpLog.Add((type == 1 ? "DISCOVER" : "REQUEST") + (renew ? " (renew)" : ""));
        int reply;
        if (type == 1)
            reply = 2;  // OFFER
        else
            reply = (opts.TryGetValue(50, out var req) ? req : ciaddr).SequenceEqual(device.GetAddressBytes()) ? 5 : 6;
        var a = new byte[240];
        a[0] = 2; a[1] = 1; a[2] = 6;
        Array.Copy(d, 4, a, 4, 4);      // xid
        Array.Copy(d, 10, a, 10, 2);    // flags
        Array.Copy(ciaddr, 0, a, 12, 4);
        if (reply != 6)
            Array.Copy(device.GetAddressBytes(), 0, a, 16, 4);  // yiaddr
        Array.Copy(host.GetAddressBytes(), 0, a, 20, 4);
        Array.Copy(d, 28, a, 28, 16);   // chaddr
        Array.Copy(cookie, 0, a, 236, 4);
        var o = new List<byte>(a);
        void Opt(byte code, byte[] v) { o.Add(code); o.Add((byte)v.Length); o.AddRange(v); }
        var lease = new byte[4];
        BinaryPrimitives.WriteUInt32BigEndian(lease, LeaseSeconds);
        Opt(53, [(byte)reply]);
        Opt(54, host.GetAddressBytes());
        Opt(51, lease);
        Opt(1, [255, 255, 255, 0]);
        Opt(3, host.GetAddressBytes());
        Opt(6, host.GetAddressBytes());
        o.Add(255);
        var to = renew ? new IPEndPoint(new IPAddress(ciaddr), 68) : new IPEndPoint(IPAddress.Broadcast, 68);
        return (o.ToArray(), to);
    }

    (byte[], IPEndPoint)? Dns(byte[] q, IPEndPoint from)
    {
        if (q.Length < 12)
            return null;
        var labels = new List<string>();
        int pos = 12;
        while (pos < q.Length && q[pos] != 0)
        {
            labels.Add(Encoding.ASCII.GetString(q, pos + 1, Math.Min(q[pos], q.Length - pos - 1)));
            pos += 1 + q[pos];
        }
        if (pos + 5 > q.Length)
            return null;
        var name = string.Join('.', labels).ToLowerInvariant();
        var question = q.AsSpan(12, pos + 5 - 12).ToArray();
        int qtype = (q[pos + 1] << 8) | q[pos + 2];
        lock (DnsLog) DnsLog.Add($"{name} from port {from.Port}");
        var r = new List<byte>(q[..2]);
        bool known = qtype == 1 && (name == "pool.ntp.org" || name == "mqtt.test");
        r.AddRange(known ? [0x81, 0x80, 0, 1, 0, 1, 0, 0, 0, 0] : [0x81, 0x83, 0, 1, 0, 0, 0, 0, 0, 0]);
        r.AddRange(question);
        if (known)
        {
            r.AddRange([0xC0, 0x0C, 0, 1, 0, 1, 0, 0, 0, 60, 0, 4]);
            r.AddRange(host.GetAddressBytes());
        }
        return (r.ToArray(), from);
    }

    static (byte[], IPEndPoint)? Sntp(byte[] d, IPEndPoint from)
    {
        if (d.Length < 48)
            return null;
        var t = (DateTime.UtcNow - new DateTime(1900, 1, 1, 0, 0, 0, DateTimeKind.Utc)).TotalSeconds;
        var sec = (uint)t;
        var frac = (uint)((t - sec) * 4294967296.0);
        var r = new byte[48];
        r[0] = 0x24;
        r[1] = 2;
        Array.Copy(d, 40, r, 24, 8);  // originate = the client's transmit
        for (int at = 32; at <= 40; at += 8)
        {
            BinaryPrimitives.WriteUInt32BigEndian(r.AsSpan(at), sec);
            BinaryPrimitives.WriteUInt32BigEndian(r.AsSpan(at + 4), frac);
        }
        return (r, from);
    }

    public void Dispose()
    {
        stop.Cancel();
        foreach (var s in sockets)
            s.Dispose();
        Broker?.Dispose();
    }
}

/// Minimal MQTT 3.1.1 broker for one client: accepts it, records what it publishes and
/// subscribes, and publishes to it.
public sealed class MqttBroker : IDisposable
{
    readonly TcpListener listener;
    readonly object gate = new();
    readonly List<(string topic, string payload, bool retain)> published = [];
    NetworkStream? client;
    public List<string> Subscribed { get; } = [];
    public byte[] Will { get; private set; } = [];
    public bool HasClient => client != null;

    public MqttBroker(IPAddress host)
    {
        listener = new TcpListener(host, 1883);
        listener.Start();
        _ = Task.Run(async () =>
        {
            for (; ; )
            {
                try
                {
                    var c = await listener.AcceptTcpClientAsync();
                    _ = Task.Run(() => Serve(c));
                }
                catch (Exception) { return; }
            }
        });
    }

    void Serve(TcpClient c)
    {
        var s = c.GetStream();
        try
        {
            for (; ; )
            {
                int head = s.ReadByte();
                if (head < 0)
                    return;
                int length = 0, shift = 0, b;
                do
                {
                    b = s.ReadByte();
                    if (b < 0) return;
                    length |= (b & 0x7F) << shift;
                    shift += 7;
                } while (b >= 0x80);
                var body = new byte[length];
                s.ReadExactly(body);
                switch (head >> 4)
                {
                    case 1:  // CONNECT
                        Will = body;
                        s.Write([0x20, 0x02, 0x00, 0x00]);
                        break;
                    case 8:  // SUBSCRIBE (one topic each)
                        lock (gate) Subscribed.Add(Encoding.UTF8.GetString(body, 4, body.Length - 5));
                        s.Write([0x90, 0x03, body[0], body[1], 0x01]);
                        client = s;
                        break;
                    case 3:  // PUBLISH
                        int n = 2 + ((body[0] << 8) | body[1]);
                        int payload = n + (((head >> 1) & 3) != 0 ? 2 : 0);
                        lock (gate)
                        {
                            published.Add((Encoding.UTF8.GetString(body, 2, n - 2),
                                           Encoding.UTF8.GetString(body, payload, body.Length - payload), (head & 1) != 0));
                            Monitor.PulseAll(gate);
                        }
                        break;
                    case 12:  // PINGREQ
                        s.Write([0xD0, 0x00]);
                        break;
                }
            }
        }
        catch (Exception) { }
    }

    /// PUBLISH with QoS 1 to the client (the acknowledgment is not checked).
    public void Send(string topic, string payload)
    {
        var t = Encoding.UTF8.GetBytes(topic);
        var p = Encoding.UTF8.GetBytes(payload);
        var body = new List<byte> { (byte)(t.Length >> 8), (byte)t.Length };
        body.AddRange(t);
        body.AddRange([0x00, 0x01]);
        body.AddRange(p);
        var frame = new List<byte> { 0x32, (byte)body.Count };
        frame.AddRange(body);
        client!.Write(frame.ToArray());
    }

    /// A message on `topic` whose payload starts with `payload`; forgets everything received so far.
    public bool WaitFor(string topic, string payload, double seconds = 5)
    {
        var deadline = DateTime.UtcNow.AddSeconds(seconds);
        lock (gate)
        {
            for (; ; )
            {
                if (published.Any(m => m.topic == topic && m.payload.StartsWith(payload, StringComparison.Ordinal)))
                {
                    published.Clear();
                    return true;
                }
                var left = deadline - DateTime.UtcNow;
                if (left <= TimeSpan.Zero)
                    return false;
                Monitor.Wait(gate, left);
            }
        }
    }

    public void Dispose()
    {
        listener.Stop();
        client?.Dispose();
    }
}
