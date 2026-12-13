// SPDX-License-Identifier: EUPL-1.2
//
// End-to-end checks of fcu_net, the FCU's network firmware: the same checks as the Renode test
// emulation/net_test.py, here against the real board (or Renode, to develop the runner): DHCP,
// DNS, ping, mDNS, SNTP, HTTPS with TLS 1.3, the web app, the API hook, WebSocket, Modbus TCP,
// OPC UA, BACnet/IP, MQTT, the SSH log terminal, fairness under load, the DHCP renewal and the
// firmware's own resource reports.
using System.Buffers.Binary;
using System.Diagnostics;
using System.Net;
using System.Net.NetworkInformation;
using System.Net.Sockets;
using System.Security.Cryptography;
using System.Security.Cryptography.X509Certificates;
using System.Text;
using System.Text.RegularExpressions;
using Opc.Ua;
using Opc.Ua.Client;
using Renci.SshNet;

namespace Rto5s.HwTest;

public sealed class NetworkSuite(Options o, Results r, ConsoleLog console, HostServices services)
{
    readonly IPAddress host = o.HostIp, device = o.DeviceIp;
    readonly X509Certificate2 ca = X509CertificateLoader.LoadCertificateFromFile(Path.Combine(o.Certs, "ca.der"));
    Tls Tls => new(device, ca);
    string Dev => device.ToString();

    static TimeSpan S(double seconds) => TimeSpan.FromSeconds(seconds);
    static double Ms(Stopwatch sw) => sw.Elapsed.TotalMilliseconds;
    static double Median(List<double> v) { v.Sort(); return v.Count > 0 ? v[v.Count / 2] : double.NaN; }

    public async Task Run()
    {
        if (!r.Add("boot: link up and HTTPS server", console.WaitFor("https://fcu.local/", S(60)) != null && console.WaitFor("link up", S(30)) != null))
            return;
        var bound = console.WaitFor($"dhcp: bound {Dev} mask 255.255.255.0, router {host}, dns {host}", S(30)) != null;
        r.Add("DHCP lease (DISCOVER, OFFER, REQUEST, ACK)", bound && services.DhcpLog.Take(2).SequenceEqual(["DISCOVER", "REQUEST"]),
              $"server saw {string.Join(", ", services.DhcpLog)}");
        if (!bound)
            return;
        var resolved = console.WaitFor($"dns: pool.ntp.org -> {host}", S(15)) != null;
        var port = services.DnsLog.Count > 0 ? int.Parse(services.DnsLog[0].Split(' ')[^1]) : 0;
        r.Add("DNS lookup of the SNTP server (random source port)", resolved && port >= 49152, string.Join(", ", services.DnsLog));

        Ping_();
        Mdns();
        r.Add("SNTP synchronized", console.WaitFor("sntp synchronized", S(15)) != null);
        Https();
        WebSocketChecks();
        var mb = ModbusChecks();
        var ua = await OpcUaChecks(mb);
        BacnetChecks(mb);
        MqttChecks();
        await Load(mb, ua);
        if (ua != null)
            await ua.CloseAsync();
        mb?.Dispose();
        Ssh();
        var steps = console.Lines.Where(l => l.Contains("longest step")).ToList();
        r.Add("firmware reports service/step latency", steps.Count > 0, steps.LastOrDefault()?.Trim() ?? "no report");
        var renewed = console.WaitFor($"dhcp: renewed {Dev}", S(HostServices.LeaseSeconds)) != null;
        r.Add("DHCP renewal at T1 (unicast REQUEST)", renewed && services.DhcpLog.Contains("REQUEST (renew)"),
              $"server saw {string.Join(", ", services.DhcpLog)}");
        Thread.Sleep(10_500);  // the next 10 s report: after all of the load
        var pool = console.Lines.LastOrDefault(l => l.Contains("tls: pool peak"));
        var failures = pool != null ? Regex.Match(pool, @"failures (\d+)") : Match.Empty;
        r.Add("wolfSSL pool: no failed allocation under load", failures.Success && failures.Groups[1].Value == "0", pool?.Trim() ?? "no report");
        var stack = console.Lines.LastOrDefault(l => l.Contains("net: stack"));
        var sm = stack != null ? Regex.Match(stack, @"net: stack (\d+) of (\d+)") : Match.Empty;
        r.Add("network thread stack (RSA steps included) below 85 %",
              sm.Success && long.Parse(sm.Groups[1].Value) * 100 < long.Parse(sm.Groups[2].Value) * 85, stack?.Trim() ?? "no report");
    }

    void Ping_()
    {
        using var ping = new Ping();
        var reply = ping.Send(device, 2000);
        r.Add($"ping {Dev}", reply.Status == IPStatus.Success, $"{reply.RoundtripTime} ms");
        // full-size frames (1514 bytes) both ways
        var big = ping.Send(device, 2000, RandomNumberGenerator.GetBytes(1472), new PingOptions(64, dontFragment: true));
        r.Add("ping with 1472 bytes (full Ethernet frames)", big.Status == IPStatus.Success, $"{big.Status}, {big.RoundtripTime} ms");
    }

    void Mdns()
    {
        var q = new byte[] { 0x42, 0x42, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 3, (byte)'f', (byte)'c', (byte)'u', 5, (byte)'l', (byte)'o', (byte)'c', (byte)'a', (byte)'l', 0, 0, 1, 0, 1 };
        using var m = new UdpClient(new IPEndPoint(host, 0));
        m.Client.SetSocketOption(SocketOptionLevel.IP, SocketOptionName.MulticastInterface, host.GetAddressBytes());
        m.Client.ReceiveTimeout = 2000;
        string? answer = null;
        for (int i = 0; i < 3 && answer == null; ++i)
        {
            m.Send(q, new IPEndPoint(IPAddress.Parse("224.0.0.251"), 5353));
            try
            {
                var from = new IPEndPoint(IPAddress.Any, 0);
                var data = m.Receive(ref from);
                answer = new IPAddress(data[^4..]).ToString();
            }
            catch (SocketException) { }
        }
        r.Add("mDNS fcu.local", answer == Dev, $"answer {answer}");
    }

    byte[] Web(string file) => File.ReadAllBytes(Path.Combine(o.WebDir, file));

    void Https()
    {
        try
        {
            var tls = Tls;
            var sw = Stopwatch.StartNew();
            using (var s = tls.Connect())
            {
                r.Add("TLS 1.3 handshake (CA chain + host name fcu.local verified)", s.SslProtocol == System.Security.Authentication.SslProtocols.Tls13,
                      $"{s.SslProtocol} {s.NegotiatedCipherSuite} in {sw.Elapsed.TotalSeconds:F2} s");
                var (status, fields, body) = Http.Request(s, "GET", "/");
                r.Add("GET / (brotli web app, byte-exact)", status == 200 && fields.GetValueOrDefault("content-encoding") == "br" && body.SequenceEqual(Web("index.html.br")),
                      $"{status}, {body.Length} bytes");
                sw.Restart();
                (status, _, body) = Http.Request(s, "GET", "/blob");  // keep-alive
                var dt = sw.Elapsed.TotalSeconds;
                r.Add("GET /blob 100 KB on the same connection", status == 200 && body.SequenceEqual(Web("blob.bin")),
                      $"{body.Length / 1024} KiB in {dt:F2} s = {body.Length / 1024 / dt:F0} KiB/s");
                (status, _, _) = Http.Request(s, "GET", "/missing");
                r.Add("404 for an unknown path", status == 404);
            }
            using (var s = tls.Connect())
                r.Add("406 when brotli is not accepted", Http.Request(s, "GET", "/", new Dictionary<string, string> { ["Accept-Encoding"] = "gzip" }).status == 406);

            var password = "Board-Login-Probe"u8.ToArray();
            using (var s = tls.Connect())
            {
                var (status, fields, body) = Http.Request(s, "POST", "/api/pbkdf2", new Dictionary<string, string> { ["Origin"] = "https://fcu.local" }, password);
                var expected = Convert.ToHexStringLower(Rfc2898DeriveBytes.Pbkdf2(password, "rto5s-net-test"u8, 1000, HashAlgorithmName.SHA256, 32));
                var m = Regex.Match(Encoding.ASCII.GetString(body), "\"hash\":\"([0-9a-f]{64})\",\"cycles\":(\\d+),\"steps\":(\\d+)");
                r.Add("POST /api/pbkdf2: PBKDF2 in background steps = .NET's Rfc2898DeriveBytes",
                      status == 200 && fields.GetValueOrDefault("cache-control") == "no-store" && m.Success && m.Groups[1].Value == expected,
                      m.Success ? $"{long.Parse(m.Groups[2].Value) / 1000} cycles/iteration in {m.Groups[3].Value} steps" : Encoding.ASCII.GetString(body));
            }
            using (var s = tls.Connect())
            {
                int status;
                try { status = Http.Request(s, "POST", "/api/pbkdf2", new Dictionary<string, string> { ["Origin"] = "https://evil.example" }, "xx"u8.ToArray()).status; }
                catch (IOException) { status = 0; }
                r.Add("cross-origin POST refused (403)", status == 403, $"status {status}");
            }
        }
        catch (Exception e)
        {
            r.Add("HTTPS", false, e.Message);
        }
    }

    void WebSocketChecks()
    {
        try
        {
            var (ws, status) = WebSocket.Open(Tls, "https://fcu.local");
            if (r.Add("WebSocket upgrade (101, Sec-WebSocket-Accept)", ws != null, $"status {status}"))
            {
                using (ws)
                {
                    var st = ws!.Message(0x01, 3000);
                    r.Add("status message (0x01, 47 bytes)", st.Length == 47, $"uptime {BinaryPrimitives.ReadUInt32LittleEndian(st.AsSpan(1))} ms");
                    var rtts = new List<double>();
                    bool ok = true;
                    for (int i = 0; i < 100 && ok; ++i)
                    {
                        var payload = RandomNumberGenerator.GetBytes(1 + (i * 97) % 511);
                        var sw = Stopwatch.StartNew();
                        ws.Send([0x20, .. payload]);
                        var reply = ws.Message(0x21);
                        rtts.Add(Ms(sw));
                        ok = reply.AsSpan(1).SequenceEqual(payload);
                    }
                    r.Add("100 echo round trips, payload 1..511 bytes, byte-exact", ok && rtts.Count == 100,
                          $"median {Median(rtts):F1} ms, max {rtts.Max():F1} ms");
                    ws.Send([0x10, 0x01]);
                    r.Add("LED command -> firmware", console.WaitFor("app: led on", S(5)) != null);
                    // the status after the command: one already on its way may still say off
                    var until = DateTime.UtcNow.AddSeconds(2);
                    do st = ws.Message(0x01, 3000); while (st[7] != 1 && DateTime.UtcNow < until);
                    r.Add("status reports LED on", st[7] == 1);
                    uint handshake = BinaryPrimitives.ReadUInt32LittleEndian(st.AsSpan(25));
                    ushort seal16 = BinaryPrimitives.ReadUInt16LittleEndian(st.AsSpan(29)), open16 = BinaryPrimitives.ReadUInt16LittleEndian(st.AsSpan(31));
                    uint echo = BinaryPrimitives.ReadUInt32LittleEndian(st.AsSpan(33));
                    ushort mhz = BinaryPrimitives.ReadUInt16LittleEndian(st.AsSpan(37));
                    r.Add("cycle counts reported (DWT_CYCCNT)" + (o.Renode ? " - emulator: instructions" : " - real core cycles"),
                          handshake > 0 && seal16 > 0 && open16 > 0 && echo > 0 && mhz == 400,
                          $"handshake {handshake} cycles = {handshake / (double)mhz / 1000:F1} ms, echo {echo} cycles = {echo / (double)mhz:F0} us at {mhz} MHz");
                    ws.Send([0x10, 0x00]);
                }
            }
            var (rogue, rogue_status) = WebSocket.Open(Tls, "https://evil.example");
            rogue?.Dispose();
            r.Add("cross-origin WebSocket rejected (403)", rogue_status == 403, $"status {rogue_status}");

            // browser-like load: idle keep-alive connections beyond the session table
            var idle = new List<System.Net.Security.SslStream>();
            for (int i = 0; i < 7; ++i)
            {
                var c = Tls.Connect();
                Http.Request(c, "GET", "/");
                idle.Add(c);
            }
            var t0 = Stopwatch.StartNew();
            var (ws2, _) = WebSocket.Open(Tls, "https://fcu.local");
            var connect_ms = Ms(t0);
            var first = ws2?.Message(0x01, 3000) ?? [];
            var first_ms = Ms(t0);
            r.Add("WebSocket despite 7 idle keep-alive connections (eviction), first data < 300 ms",
                  ws2 != null && first.Length == 47 && first_ms < 300, $"101 after {connect_ms:F0} ms, first status after {first_ms:F0} ms");
            foreach (var c in idle)
                c.Dispose();
            ws2?.Dispose();

            // a client that never answers the server's ping is closed after ping + pong timeout (4 s + 3 s)
            int closed_before = console.Count(l => l.StartsWith("ws: client") && l.Contains("closed"));
            var (silent, _) = WebSocket.Open(Tls, "https://fcu.local");
            var t1 = Stopwatch.StartNew();
            bool gone = silent?.ClosedWithin(12) ?? false;
            silent?.Dispose();
            Thread.Sleep(200);
            int closed_after = console.Count(l => l.StartsWith("ws: client") && l.Contains("closed"));
            r.Add("silent WebSocket client closed by the ping timeout", gone && closed_after > closed_before, $"closed after {t1.Elapsed.TotalSeconds:F1} s");
        }
        catch (Exception e)
        {
            r.Add("WebSocket", false, e.Message);
        }
    }

    ModbusClient? ModbusChecks()
    {
        try
        {
            var mb = new ModbusClient(device);
            var v = mb.Read(0x04, 0, 5);
            uint uptime = ((uint)v[0] << 16) | v[1];
            r.Add("Modbus TCP: read input registers (uptime)", uptime > 0, $"uptime {uptime} s");
            var echo = mb.Write(0, 1);
            r.Add("Modbus TCP: write holding register 0 -> LED",
                  echo.SequenceEqual(new byte[] { 0x06, 0, 0, 0, 1 }) && console.WaitFor("registers: led on", S(5)) != null && mb.Read(0x03, 0, 1)[0] == 1);
            mb.Write(0, 0);
            r.Add("Modbus TCP: exception 02 for an address beyond the map", mb.Request([0x03, 0, 7, 0, 2]).SequenceEqual(new byte[] { 0x83, 0x02 }));
            using (var second = new ModbusClient(device))
                r.Add("Modbus TCP: two clients at the same time", second.Read(0x03, 0, 1)[0] == 0 && mb.Read(0x03, 0, 1)[0] == 0);
            return mb;
        }
        catch (Exception e)
        {
            r.Add("Modbus TCP", false, e.Message);
            return null;
        }
    }

    async Task<ISession?> OpcUaChecks(ModbusClient? mb)
    {
        var ua = new OpcUa(device, o.Certs, ca);
        ISession? reader = null;
        try
        {
            reader = await ua.Connect(null);
            var names = await OpcUa.BrowseFcu(reader);
            r.Add("OPC UA None: browse Objects/FCU", names.Contains("Led") && names.Contains("Uptime"), string.Join(", ", names));
            var uptime = Convert.ToUInt32(await OpcUa.Read(reader, OpcUa.Uptime));
            r.Add("OPC UA None: read Uptime (Modbus input registers 0..1)", uptime > 0, $"uptime {uptime} s");
            var denied = await OpcUa.Write(reader, OpcUa.Led, 1);
            r.Add("OPC UA None: write rejected (BadSecurityModeInsufficient)", denied == StatusCodes.BadSecurityModeInsufficient, denied.ToString());
            var values = await OpcUa.Subscribe(reader, OpcUa.Uptime, 5, 3);
            var nums = values.Select(Convert.ToUInt32).ToList();
            r.Add("OPC UA subscription: Uptime data changes", nums.Count >= 3 && nums.SequenceEqual(nums.Order()),
                  $"{nums.Count} notifications: {string.Join(", ", nums.Take(5))}");

            var sw = Stopwatch.StartNew();
            var signed = await ua.Connect("opcua_client", MessageSecurityMode.Sign);
            var open_ms = Ms(sw);
            var w = await OpcUa.Write(signed, OpcUa.Led, 1);
            r.Add("OPC UA Basic256Sha256/Sign (client signed by the CA): write Led -> LED + Modbus",
                  StatusCode.IsGood(w) && console.WaitFor("registers: led on", S(5)) != null && mb?.Read(0x03, 0, 1)[0] == 1,
                  $"connect incl. RSA-2048 handshake {open_ms:F0} ms");
            await OpcUa.Write(signed, OpcUa.Led, 0);
            await signed.CloseAsync();

            var enc = await ua.Connect("opcua_client", MessageSecurityMode.SignAndEncrypt);
            await OpcUa.Write(enc, OpcUa.Led, 1);
            var led = Convert.ToUInt32(await OpcUa.Read(enc, OpcUa.Led));
            var uptime_enc = Convert.ToUInt32(await OpcUa.Read(enc, OpcUa.Uptime));
            await OpcUa.Write(enc, OpcUa.Led, 0);
            await enc.CloseAsync();
            r.Add("OPC UA Basic256Sha256/SignAndEncrypt: write and read back", led == 1 && uptime_enc > 0, $"Led {led}, Uptime {uptime_enc} s");

            bool rejected;
            try
            {
                var rogue = await ua.Connect("opcua_rogue", MessageSecurityMode.Sign);
                await rogue.CloseAsync();
                rejected = false;
            }
            catch (Exception) { rejected = true; }
            r.Add("OPC UA: self-signed client certificate rejected", rejected);
            return reader;
        }
        catch (Exception e)
        {
            r.Add("OPC UA", false, e.Message + (ua.LastRejection.Length > 0 ? "; " + ua.LastRejection : ""));
            return reader;
        }
    }

    void BacnetChecks(ModbusClient? mb)
    {
        uint dev = Bacnet.Object(8, 7);
        try
        {
            using var bip = new UdpClient();
            bip.Client.SetSocketOption(SocketOptionLevel.Socket, SocketOptionName.ReuseAddress, true);
            bip.Client.Bind(new IPEndPoint(IPAddress.Any, Bacnet.Port));  // the I-Am goes to the subnet broadcast
            bip.Client.ReceiveTimeout = 5000;
            bip.Send(Bacnet.Frame([0x10, 0x08], 0x0B, false), new IPEndPoint(device, Bacnet.Port));
            byte[] i_am = [];
            var deadline = DateTime.UtcNow.AddSeconds(5);
            while (DateTime.UtcNow < deadline && !(i_am.Length > 1 && i_am[0] == 0x10 && i_am[1] == 0x00))
            {
                var from = new IPEndPoint(IPAddress.Any, 0);
                var data = bip.Receive(ref from);
                if (from.Address.Equals(device))
                    i_am = Bacnet.Apdu(data);
            }
            byte[] expected = [0x10, 0x00, 0xC4, .. Bacnet.Be(dev), 0x22, 0x04, 0x00, 0x91, 0x03, 0x21, 0x00];
            r.Add("BACnet: Who-Is -> I-Am (device 7, max APDU 1024, no segmentation)", i_am.SequenceEqual(expected), Convert.ToHexString(i_am));
        }
        catch (Exception e)
        {
            r.Add("BACnet: Who-Is -> I-Am (device 7, max APDU 1024, no segmentation)", false, $"{e.Message} (UDP 47808 on this PC taken by another program?)");
        }
        try
        {
            var name = Bacnet.ReadProperty(host, device, 1, dev, 77);
            byte[] want = [0x30, 0x01, 0x0C, 0x0C, .. Bacnet.Be(dev), 0x19, 77, 0x3E, 0x74, 0x00, .. "fcu"u8, 0x3F];
            r.Add("BACnet: ReadProperty Device Object_Name", name.SequenceEqual(want), Convert.ToHexString(name));
            var up = Bacnet.ReadProperty(host, device, 2, Bacnet.Object(0, 1), 85);
            float seconds = up.Length == 17 && up[10] == 0x3E && up[11] == 0x44 ? BinaryPrimitives.ReadSingleBigEndian(up.AsSpan(12)) : -1;
            r.Add("BACnet: ReadProperty Analog Input 1 (uptime, REAL)", seconds > 0, $"{seconds} s");
            var rpm = Bacnet.Request(host, device, [0x00, 0x05, 0x03, 0x0E, 0x0C, .. Bacnet.Be(dev), 0x1E, 0x09, 0x08, 0x1F]);
            r.Add("BACnet: ReadPropertyMultiple Device ALL (fits into one APDU)",
                  rpm[0] == 0x30 && rpm[1] == 0x03 && rpm[2] == 0x0E && Encoding.ASCII.GetString(rpm).Contains("rto5s") && rpm.Length <= 1024,
                  $"{rpm.Length} octets");
            var write = Bacnet.Request(host, device, [0x00, 0x05, 0x04, 0x0F, 0x0C, .. Bacnet.Be(Bacnet.Object(4, 1)), 0x19, 85, 0x3E, 0x91, 0x01, 0x3F, 0x49, 0x08]);
            var led = mb?.Read(0x03, 0, 1)[0];
            r.Add("BACnet: WriteProperty Binary Output 1 at priority 8 -> LED + Modbus", write.SequenceEqual(new byte[] { 0x20, 0x04, 0x0F }) && led == 1,
                  $"{Convert.ToHexString(write)}, holding 0 = {led}");
            var relinquish = Bacnet.Request(host, device, [0x00, 0x05, 0x05, 0x0F, 0x0C, .. Bacnet.Be(Bacnet.Object(4, 1)), 0x19, 85, 0x3E, 0x00, 0x3F, 0x49, 0x08]);
            led = mb?.Read(0x03, 0, 1)[0];
            r.Add("BACnet: relinquish priority 8 -> Relinquish_Default (off)", relinquish.SequenceEqual(new byte[] { 0x20, 0x05, 0x0F }) && led == 0,
                  $"{Convert.ToHexString(relinquish)}, holding 0 = {led}");
            var unknown = Bacnet.ReadProperty(host, device, 6, Bacnet.Object(0, 99), 85);
            r.Add("BACnet: unknown object -> Error object/unknown-object", unknown.SequenceEqual(new byte[] { 0x50, 0x06, 0x0C, 0x91, 0x01, 0x91, 0x1F }),
                  Convert.ToHexString(unknown));
            using var cov = new UdpClient(new IPEndPoint(host, 0));
            cov.Client.ReceiveTimeout = 5000;
            cov.Send(Bacnet.Frame([0x00, 0x05, 0x07, 0x05, 0x09, 0x11, 0x1C, .. Bacnet.Be(Bacnet.Object(0, 1)), 0x29, 0x00, 0x39, 0x3C]),
                     new IPEndPoint(device, Bacnet.Port));
            byte[] ack = [], notification = [];
            var until = DateTime.UtcNow.AddSeconds(5);
            while (DateTime.UtcNow < until && notification.Length == 0)
            {
                var from = new IPEndPoint(IPAddress.Any, 0);
                var apdu = Bacnet.Apdu(cov.Receive(ref from));
                if (apdu.Length >= 3 && apdu[0] == 0x20 && apdu[1] == 0x07 && apdu[2] == 0x05)
                    ack = apdu;
                else if (apdu.Length >= 2 && apdu[0] == 0x10 && apdu[1] == 0x02)
                    notification = apdu;
            }
            r.Add("BACnet: SubscribeCOV -> SimpleACK and UnconfirmedCOVNotification",
                  ack.Length > 0 && notification.Length >= 4 && notification[2] == 0x09 && notification[3] == 0x11, Convert.ToHexString(notification));
        }
        catch (Exception e)
        {
            r.Add("BACnet/IP", false, e.Message);
        }
    }

    void MqttChecks()
    {
        var b = services.Broker!;
        r.Add("MQTT: connected, status online (retained)",
              b.WaitFor("fcu/status", "online", 30) && b.Subscribed.Take(2).SequenceEqual(["fcu/set/#", "fcu/get/#"]) &&
              Encoding.UTF8.GetString(b.Will).Contains("offline"), string.Join(", ", b.Subscribed));
        if (!b.HasClient)
            return;
        b.Send("fcu/get/Uptime", "");
        r.Add("MQTT: get -> value with time", b.WaitFor("fcu/value/Uptime", "{\"value\":"));
        b.Send("fcu/set/Led", "1");
        r.Add("MQTT: set -> register, change published", b.WaitFor("fcu/value/Led", "{\"value\":1,\"time\":"));
        b.Send("fcu/set", "{\"Led\":0}");
        r.Add("MQTT: set with an object", b.WaitFor("fcu/value/Led", "{\"value\":0,"));
        b.Send("fcu/set/Uptime", "1");
        r.Add("MQTT: a read-only variable reports an error", b.WaitFor("fcu/error", "{\"name\":\"Uptime\",\"error\":\"read only\"}"));
    }

    /// 5 parallel 100 KB downloads while a WebSocket echoes and Modbus and OPC UA are asked:
    /// nothing may stall (buffer budget), short requests are not kept waiting (fairness).
    async Task Load(ModbusClient? mb, ISession? ua)
    {
        try
        {
            var blob = Web("blob.bin");
            var (ws, _) = WebSocket.Open(Tls, "https://fcu.local");
            var sw = Stopwatch.StartNew();
            var downloads = Enumerable.Range(0, 5).Select(_ => Task.Run(() =>
            {
                try
                {
                    using var c = Tls.Connect();
                    var (status, _, body) = Http.Request(c, "GET", "/blob");
                    return status == 200 && body.SequenceEqual(blob) ? null : $"status {status}, {body.Length} bytes";
                }
                catch (Exception e) { return e.GetBaseException().Message; }
            })).ToArray();
            bool echo_ok = ws != null, modbus_ok = mb != null, opcua_ok = ua != null;
            List<double> echo_rtts = [], modbus_rtts = [], opcua_rtts = [];
            if (ws != null)
            {
                for (int i = 0; i < 20; ++i)
                {
                    var payload = RandomNumberGenerator.GetBytes(100 + i);
                    var t = Stopwatch.StartNew();
                    ws.Send([0x20, .. payload]);
                    echo_ok &= ws.Message(0x21, 10_000).AsSpan(1).SequenceEqual(payload);
                    echo_rtts.Add(Ms(t));
                    bool running = downloads.Any(d => !d.IsCompleted);
                    if (mb != null && running)
                    {
                        t.Restart();
                        try { mb.Read(0x04, 0, 5); modbus_rtts.Add(Ms(t)); } catch (Exception) { modbus_ok = false; }
                    }
                    if (ua != null && running)
                    {
                        t.Restart();
                        try { await OpcUa.Read(ua, OpcUa.Uptime); opcua_rtts.Add(Ms(t)); } catch (Exception) { opcua_ok = false; }
                    }
                }
            }
            var errors = await Task.WhenAll(downloads);
            var dt = sw.Elapsed.TotalSeconds;
            ws?.Dispose();
            var failed = errors.Where(e => e != null).Distinct().ToArray();
            r.Add("5 parallel 100 KB downloads + WebSocket echo (buffer budget)", failed.Length == 0 && echo_ok,
                  $"{errors.Count(e => e == null)}/5 downloads byte-exact, echo {(echo_ok ? "ok" : "FAILED")}, {500 / dt:F0} KiB/s in all" +
                  (failed.Length > 0 ? "; " + string.Join("; ", failed) : ""));
            r.Add("WebSocket echo under download load (fair scheduling)", echo_rtts.Count > 0 && Median(echo_rtts) < 50,
                  $"median {Median(echo_rtts):F1} ms, max {(echo_rtts.Count > 0 ? echo_rtts.Max() : 0):F1} ms");
            r.Add("Modbus TCP request under download load (fair scheduling)", modbus_ok && modbus_rtts.Count > 0 && Median(modbus_rtts) < 50,
                  $"{modbus_rtts.Count} requests during the downloads, median {Median(modbus_rtts):F1} ms");
            r.Add("OPC UA Read under download load (fair scheduling)", opcua_ok && opcua_rtts.Count > 0 && Median(opcua_rtts) < 50,
                  $"{opcua_rtts.Count} reads during the downloads, median {Median(opcua_rtts):F1} ms");
        }
        catch (Exception e)
        {
            r.Add("load and fairness", false, e.Message);
        }
    }

    /// The SSH log terminal with SSH.NET: the journal (boot record first, then live lines), 'q'
    /// ends the session, a key that is not authorized is refused.
    void Ssh()
    {
        (bool found, string output, bool ended) Terminal(PrivateKeyFile key, string wait_for, double seconds)
        {
            using var client = new SshClient(new ConnectionInfo(Dev, 22, "log", new PrivateKeyAuthenticationMethod("log", key))
            {
                Timeout = TimeSpan.FromSeconds(30),
            });
            client.HostKeyReceived += (_, e) => e.CanTrust = true;  // the host key is the device's own; no known_hosts
            client.Connect();
            using var shell = client.CreateShellStreamNoTerminal(4096);  // no pty, as `ssh -T`: the log terminal offers none
            var text = new StringBuilder();
            var deadline = DateTime.UtcNow.AddSeconds(seconds);
            while (DateTime.UtcNow < deadline && !text.ToString().Contains(wait_for))
            {
                var chunk = shell.Read();
                if (chunk.Length > 0) text.Append(chunk); else Thread.Sleep(50);
            }
            bool found = text.ToString().Contains(wait_for);
            bool ended = false;
            if (found)
            {
                shell.Write("q");
                shell.Flush();
                var end = DateTime.UtcNow.AddSeconds(15);
                while (DateTime.UtcNow < end && client.IsConnected && !shell.IsClosed())
                    Thread.Sleep(100);
                ended = !client.IsConnected || shell.IsClosed();
            }
            return (found, text.ToString(), ended);
        }

        try
        {
            using var key = new PrivateKeyFile(Path.Combine(o.Certs, "ssh_client.key.pem"));
            var (found, output, ended) = Terminal(key, "log terminal: log connected", 60);
            r.Add("SSH log terminal: boot log and live lines (SSH.NET)", found && output.Contains("rto5s net - STM32H743"),
                  Tools.Tail(output.Trim(), 160));
            r.Add("SSH log terminal: 'q' ends the session", ended);
        }
        catch (Exception e)
        {
            r.Add("SSH log terminal", false, e.Message);
        }
        try
        {
            using var ec = ECDsa.Create(ECCurve.NamedCurves.nistP256);
            using var rogue = new PrivateKeyFile(new MemoryStream(Encoding.ASCII.GetBytes(ec.ExportECPrivateKeyPem())));
            bool refused;
            string detail;
            try
            {
                var (found, output, _) = Terminal(rogue, "rto5s net", 20);
                refused = !found;
                detail = Tools.Tail(output, 120);
            }
            catch (Renci.SshNet.Common.SshAuthenticationException e)
            {
                refused = true;
                detail = e.Message;
            }
            r.Add("SSH log terminal: a key that is not authorized is refused", refused, detail);
        }
        catch (Exception e)
        {
            r.Add("SSH log terminal: a key that is not authorized is refused", false, e.Message);
        }
    }
}

static class ShellStreamExtensions
{
    /// SSH.NET has no "closed" property; a closed channel reads nothing and CanRead turns false.
    public static bool IsClosed(this ShellStream s) => !s.CanRead;
}
