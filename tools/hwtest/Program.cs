// SPDX-License-Identifier: EUPL-1.2
//
// rto5s hardware end-to-end test of the Factory Control Unit revision 3 (docs/hwtest.md).
//
//   dotnet run --project tools/hwtest -- --console COM7                 the board
//   dotnet run --project tools/hwtest -- --renode                       Renode (no board needed)
//
// One run flashes three images one after the other and checks each:
//   1. h743_selftest  the kernel self-test on the real core (PendSV, FPU, priorities, SysTick ...)
//   2. fcu_hwtest     the board checks (clock, caches, RNG, PHY and link, SD card, the LAN9253), then
//                     the USB CDC-ACM echo against Windows' USB stack and, with --ethercat, the
//                     EtherCAT slave against the PC's master (EtherCatSuite)
//   3. fcu_net        the network firmware: every protocol end to end (NetworkSuite)
// The PDF report is written only when every check passed; a text log is written always.
using System.Net;
using System.Net.NetworkInformation;
using System.Text;

namespace Rto5s.HwTest;

public sealed class Options
{
    public string Root = FindRoot();
    public bool Renode;
    public string? ConsolePort;
    public string? UsbPort;
    public string? StlinkSerial;
    public string BuildDir = "";
    public string Certs = "";
    public string OutDir = "";
    public IPAddress HostIp = IPAddress.Parse("192.168.250.1");
    public IPAddress DeviceIp = IPAddress.Parse("192.168.250.2");
    public string Programmer = @"C:\Program Files\STMicroelectronics\STM32Cube\STM32CubeProgrammer\bin\STM32_Programmer_CLI.exe";
    public string RenodeExe = @"C:\opt\renode\renode.exe";
    public bool Verbose;
    public HashSet<string> Only = [];
    public string Operator = Environment.UserName;
    public string? Serve;
    public bool NoBroker;
    public string? EthercatAdapter;

    public string WebDir => Path.Combine(BuildDir, "web");
    public string Elf(string name) => name switch
    {
        "selftest" => Path.Combine(BuildDir, "apps", "stm32h743", "h743_selftest.elf"),
        "hwtest" => Path.Combine(BuildDir, "apps", "stm32h743", "hwtest", "fcu_hwtest.elf"),
        "net" => Path.Combine(BuildDir, "apps", "stm32h743", "net", "fcu_net.elf"),
        "wsecho" => Path.Combine(BuildDir, "apps", "stm32h743", "net", "fcu_net_wsecho.elf"),
        _ => throw new ArgumentException(name),
    };

    static string FindRoot()
    {
        for (var d = new DirectoryInfo(AppContext.BaseDirectory); d != null; d = d.Parent)
            if (File.Exists(Path.Combine(d.FullName, "CMakePresets.json")) && Directory.Exists(Path.Combine(d.FullName, "apps", "hwtest")))
                return d.FullName;
        return Environment.CurrentDirectory;
    }

    public static Options Parse(string[] args)
    {
        var o = new Options();
        for (int i = 0; i < args.Length; ++i)
        {
            string Next() => i + 1 < args.Length ? args[++i] : throw new ArgumentException($"{args[i]} needs a value");
            switch (args[i])
            {
                case "--renode": o.Renode = true; break;
                case "--console": o.ConsolePort = Next(); break;
                case "--usb": o.UsbPort = Next(); break;
                case "--stlink": o.StlinkSerial = Next(); break;
                case "--build": o.BuildDir = Next(); break;
                case "--certs": o.Certs = Next(); break;
                case "--out": o.OutDir = Next(); break;
                case "--host-ip": o.HostIp = IPAddress.Parse(Next()); break;
                case "--device-ip": o.DeviceIp = IPAddress.Parse(Next()); break;
                case "--programmer": o.Programmer = Next(); break;
                case "--renode-exe": o.RenodeExe = Next(); break;
                case "--root": o.Root = Next(); break;
                case "--only": o.Only = [.. Next().Split(',')]; break;
                case "--operator": o.Operator = Next(); break;
                case "--serve": o.Serve = Next(); break;
                case "--no-broker": o.NoBroker = true; break;
                case "--ethercat": o.EthercatAdapter = Next(); break;
                case "-v": case "--verbose": o.Verbose = true; break;
                case "-h": case "--help": throw new ArgumentException("");
                default: throw new ArgumentException($"unknown option {args[i]}");
            }
        }
        if (o.Renode)
        {
            if (o.BuildDir == "") o.BuildDir = Path.Combine(o.Root, "build", "arm-h743");
            if (!args.Contains("--host-ip")) o.HostIp = IPAddress.Parse("192.168.77.1");
            if (!args.Contains("--device-ip")) o.DeviceIp = IPAddress.Parse("192.168.77.2");
        }
        else if (o.BuildDir == "")
        {
            o.BuildDir = Path.Combine(o.Root, "build", "fcu-rev3-hwtest");
        }
        if (o.Certs == "") o.Certs = Path.Combine(o.Root, "certs");
        if (o.OutDir == "") o.OutDir = Path.Combine(o.Root, "build", "hwtest-reports");
        if (o.Only.Count == 0) o.Only = o.EthercatAdapter != null ? ["selftest", "board", "usb", "ecat"] : ["selftest", "board", "usb", "net"];
        if (o.Only.Contains("ecat") && o.EthercatAdapter == null && !o.Renode)
            throw new ArgumentException("ecat needs --ethercat ADAPTER (the PC's adapter on the FCU's EtherCAT port A)");
        if (!o.Renode && o.ConsolePort == null)
            throw new ArgumentException("--console COMx (the ST-LINK's virtual COM port) is needed for the board");
        return o;
    }

    public const string Usage = """
        rto5s hardware end-to-end test (FCU revision 3)

          --console COMx     the ST-LINK virtual COM port (USART3, 115200 8N1)          [board]
          --usb COMy         the FCU's USB CDC port (default: found by VID 1209 / PID 0002)
          --stlink SN        the ST-LINK's serial number when several are connected
          --renode           run the images in Renode instead (build/arm-h743, TAP adapter)
          --build DIR        build tree (default build/fcu-rev3-hwtest, Renode: build/arm-h743)
          --certs DIR        test certificates (default certs/)
          --out DIR          report directory (default build/hwtest-reports)
          --host-ip A        the PC's address on the test adapter (default 192.168.250.1)
          --device-ip A      the address the PC's DHCP server gives the FCU (default 192.168.250.2)
          --only LIST        selftest,board,usb,net,ecat (default: all but ecat; with --ethercat
                             all but net: one PC adapter is on either the LAN or the EtherCAT port)
          --ethercat NAME    the PC's adapter on the FCU's EtherCAT port A (e.g. "Ethernet 5"; Npcap)
          --operator NAME    who ran the test (default: the Windows user)
          -v                 show the firmware's console
          --serve IMAGE      no test: run net or wsecho (fcu_net_wsecho) on the FCU and serve DHCP,
                             DNS, SNTP and MQTT until Enter, for the conformance tools (docs/conformance.md)
          --no-broker        with --serve: leave TCP 1883 to another broker (Paho's interoperability broker)
        """;
}

public static class Program
{
    public static async Task<int> Main(string[] args)
    {
        Console.OutputEncoding = Encoding.UTF8;
        Options o;
        try { o = Options.Parse(args); }
        catch (ArgumentException e)
        {
            if (e.Message.Length > 0) Console.Error.WriteLine($"error: {e.Message}\n");
            Console.Error.WriteLine(Options.Usage);
            return 2;
        }
        if (o.Serve != null)
            return Serve(o);
        var results = new Results();
        Directory.CreateDirectory(o.OutDir);
        using ITarget target = o.Renode ? new RenodeTarget(o) : new BoardTarget(o);
        try
        {
            Facts(o, results);
            if (o.Only.Contains("selftest")) Selftest(o, results, target);
            if (o.Only.Contains("board") || o.Only.Contains("usb") || o.Only.Contains("ecat")) Board(o, results, target);
            if (o.Only.Contains("net")) await Network(o, results, target);
        }
        catch (Exception e)
        {
            results.Begin("Abort", "The run stopped early.");
            results.Add("run completed", false, e.Message);
        }
        finally
        {
            target.Stop();
        }
        results.Finished = DateTimeOffset.Now;
        var stem = Path.Combine(o.OutDir, $"hwtest-{results.Started:yyyyMMdd-HHmmss}" + (o.Renode ? "-renode" : ""));
        Report.WriteLog(results, stem + ".log");
        Console.WriteLine();
        Console.WriteLine($"=> {results.Passed} passed, {results.Failed} failed, {results.Skipped} skipped; log {stem}.log");
        if (!results.Success)
        {
            Console.WriteLine("=> FAILED: no PDF report");
            return 1;
        }
        Report.WritePdf(results, stem + ".pdf", o);
        Console.WriteLine($"=> PASSED: report {stem}.pdf");
        return 0;
    }

    static bool HttpsReachable(System.Net.IPAddress device, TimeSpan timeout)
    {
        var until = DateTime.UtcNow + timeout;
        while (DateTime.UtcNow < until)
        {
            try
            {
                using var tcp = new System.Net.Sockets.TcpClient();
                if (tcp.ConnectAsync(device, 443).Wait(TimeSpan.FromSeconds(2)) && tcp.Connected) return true;
            }
            catch (AggregateException) { }
            Thread.Sleep(500);
        }
        return false;
    }

    /// Runs one network image with the test network's services and no checks, until Enter:
    /// the server under test of tlsfuzzer, testssl.sh, the Autobahn|Testsuite and the like.
    static int Serve(Options o)
    {
        var elf = o.Elf(o.Serve!);
        using var services = new HostServices(o.HostIp, o.DeviceIp, broker: !o.NoBroker);
        using ITarget target = o.Renode ? new RenodeTarget(o) : new BoardTarget(o);
        var console = target.Start(elf, "fcu_rev3-net.resc", "rto5s net");
        Console.WriteLine($"serving {Path.GetFileName(elf)}: DHCP gives {o.DeviceIp}, DNS, SNTP :{HostServices.SntpPort}" +
                          (o.NoBroker ? "" : ", MQTT broker :1883") + "; Enter ends");
        var banner = console.WaitFor(", https://", TimeSpan.FromSeconds(60)) != null;
        // The banner comes before the host is back on the link: after the FCU's reset Windows
        // re-checks its own address for some seconds, and a tool started at once got "connection
        // refused". Ready means: port 443 answers from here.
        Console.WriteLine(banner && HttpsReachable(o.DeviceIp, TimeSpan.FromSeconds(30)) ? "ready"
                          : "(no HTTPS on the device yet)");
        if (Console.ReadLine() == null)  // no console (started in the background): until killed
            Thread.Sleep(Timeout.Infinite);
        target.Stop();
        return 0;
    }

    static void Facts(Options o, Results r)
    {
        r.Facts["Target"] = o.Renode ? "Renode (fcu_rev3 platform model), not the hardware" : "Factory Control Unit revision 3 (STM32H743VIT6)";
        r.Facts["PC"] = $"{Environment.MachineName}, {System.Runtime.InteropServices.RuntimeInformation.OSDescription}";
        r.Facts["Operator"] = o.Operator;
        r.Facts["Build tree"] = o.BuildDir;
        var (code, rev) = Tools.Run("git", ["-C", o.Root, "rev-parse", "--short=12", "HEAD"], TimeSpan.FromSeconds(10));
        var (_, dirty) = Tools.Run("git", ["-C", o.Root, "status", "--porcelain", "--untracked-files=no"], TimeSpan.FromSeconds(10));
        r.Facts["Source revision"] = code == 0 ? rev.Trim() + (dirty.Trim().Length > 0 ? " (with uncommitted changes)" : "") : "unknown";
        r.Facts["Network"] = $"PC {o.HostIp}, FCU {o.DeviceIp}";
        if (!o.Renode)
        {
            r.Facts["Console"] = o.ConsolePort!;
            var (_, list) = Tools.Run(o.Programmer, ["-l", "st-link"], TimeSpan.FromSeconds(30));
            var sn = list.Split('\n').FirstOrDefault(l => l.Contains("ST-LINK SN"))?.Split(':').Last().Trim();
            if (sn != null) r.Facts["ST-LINK"] = sn;
        }
    }

    static Section Image(Options o, Results r, string title, string description, string elf)
    {
        var s = r.Begin(title, description);
        if (!File.Exists(elf))
            throw new FileNotFoundException($"{elf} is missing: cmake --preset {(o.Renode ? "arm-h743" : "fcu-rev3-hwtest")} && cmake --build --preset ...");
        s.Firmware = Path.GetRelativePath(o.Root, elf);
        s.FirmwareSha256 = Tools.Sha256(elf);
        return s;
    }

    static void Selftest(Options o, Results r, ITarget target)
    {
        var s = Image(o, r, "Kernel self-test", "h743_selftest: the kernel's mechanisms on the real Cortex-M7 (context switch, lazy FPU stacking, " +
                      "interrupt priorities and BASEPRI, SysTick, zero-latency interrupts). The board must pass all, none unsupported.", o.Elf("selftest"));
        var console = target.Start(o.Elf("selftest"), "stm32h743.resc", "rto5s selftest");
        var result = console.WaitFor("SELFTEST RESULT:", TimeSpan.FromSeconds(90));
        foreach (var line in console.Lines)
        {
            var m = System.Text.RegularExpressions.Regex.Match(line, @"^\[selftest\] (PASS|FAIL|UNSUPPORTED) (?:\d+ )?(.*)$");
            if (m.Success)
                r.Add(m.Groups[2].Value.Trim(), m.Groups[1].Value == "PASS" ? Verdict.Pass : Verdict.Fail,
                      m.Groups[1].Value == "UNSUPPORTED" ? "not supported by this platform" : "");
        }
        r.Add("self-test result", result != null && result.Contains(": PASS") && !console.Lines.Any(l => l.Contains("UNSUPPORTED")),
              result ?? "no result within 90 s");
        s.Console.AddRange(console.Lines);
        target.Stop();
    }

    static void Board(Options o, Results r, ITarget target)
    {
        var s = Image(o, r, "Board checks, USB and EtherCAT", "fcu_hwtest: clocks, caches, RNG, Ethernet PHY and link, SD card (read only), " +
                      "the LAN9253 EtherCAT controller; then a CDC-ACM echo device on USB2_OTG_FS against the PC's USB stack and an " +
                      "EtherCAT slave against the PC's EtherCAT master.", o.Elf("hwtest"));
        var console = target.Start(o.Elf("hwtest"), "fcu_rev3.resc", "HWTEST BEGIN");
        var result = console.WaitFor("HWTEST RESULT:", TimeSpan.FromSeconds(60));
        foreach (var line in console.Lines)
        {
            var info = System.Text.RegularExpressions.Regex.Match(line, @"^HWTEST INFO (\S+) (.*)$");
            if (info.Success)
                r.Facts[info.Groups[1].Value switch { "uid" => "MCU unique ID", "mac" => "MAC address", "sysclk_hz" => "Core clock (Hz)", var k => k }] = info.Groups[2].Value;
            var m = System.Text.RegularExpressions.Regex.Match(line, @"^HWTEST CASE (\S+) (PASS|FAIL|SKIP|UNSUPPORTED) ?(.*)$");
            // the LAN9253's cases belong to the EtherCAT part too: a run with the cable on port A
            // records them without the board checks (eth.link needs the cable on the LAN port)
            if (!m.Success || !(o.Only.Contains("board") || (o.Only.Contains("ecat") && m.Groups[1].Value.StartsWith("ecat."))))
                continue;
            var verdict = m.Groups[2].Value switch
            {
                "PASS" => Verdict.Pass,
                "SKIP" => Verdict.Skip,
                // Renode's core has no I-cache model (the Renode test allows exactly this); the board never
                "UNSUPPORTED" when o.Renode && m.Groups[1].Value == "cache" => Verdict.Skip,
                // no LAN9253 model in Renode
                "UNSUPPORTED" when o.Renode && m.Groups[1].Value == "ecat.esc" => Verdict.Skip,
                // the PC's adapter is on EtherCAT port A in this run, not on the LAN port
                "FAIL" when o.EthercatAdapter != null && m.Groups[1].Value == "eth.link" => Verdict.Skip,
                _ => Verdict.Fail,
            };
            r.Add(m.Groups[1].Value, verdict, verdict == Verdict.Skip && m.Groups[2].Value == "FAIL"
                                                  ? "not checked: the cable is on EtherCAT port A (--ethercat)" : m.Groups[3].Value);
        }
        if (o.Only.Contains("board"))
        {
            // with the cable on EtherCAT port A the firmware's eth.link fails by design: the result
            // counts then without it
            var failedCases = console.Lines.Where(l => l.StartsWith("HWTEST CASE ") && l.Split(' ')[3] == "FAIL").Select(l => l.Split(' ')[2]).ToList();
            bool ok = result != null && (result.Contains(": PASS") || (o.EthercatAdapter != null && failedCases.SequenceEqual(["eth.link"])));
            r.Add("board checks result", ok, (result ?? "no result within 60 s") + (ok && !result!.Contains(": PASS") ? " - the one failure is eth.link (cable on port A)" : ""));
        }
        if (o.Only.Contains("usb"))
            Usb(o, r, console);
        if (o.Only.Contains("ecat"))
        {
            if (o.Renode) r.Add("EtherCAT master against the slave", Verdict.Skip, "Renode: no LAN9253 model");
            else new EtherCatSuite(o, r, console).Run();
        }
        s.Console.AddRange(console.Lines);
        target.Stop();
    }

    static void Usb(Options o, Results r, ConsoleLog console)
    {
        if (o.Renode)
        {
            r.Add("USB CDC-ACM echo", Verdict.Skip, "Renode: the USB host is the model's script (ctest usb_renode), not Windows");
            return;
        }
        r.Add("USB device connected", console.WaitFor("HWTEST USB READY", TimeSpan.FromSeconds(10)) != null);
        r.Add("USB enumerated and configured by Windows", console.WaitFor("usb: configured", TimeSpan.FromSeconds(15)) != null);
        var port = o.UsbPort;
        var deadline = DateTime.UtcNow.AddSeconds(15);
        while (port == null && DateTime.UtcNow < deadline)
        {
            port = UsbPorts.Find(0x1209, 0x0002);
            if (port == null) Thread.Sleep(500);
        }
        if (!r.Add("CDC-ACM port appears (VID 1209, PID 0002)", port != null, port ?? "no COM port"))
            return;
        using var sp = new System.IO.Ports.SerialPort(port!, 115200) { ReadTimeout = 3000, WriteTimeout = 3000, DtrEnable = true };
        sp.Open();
        var random = new Random(1);
        var sw = System.Diagnostics.Stopwatch.StartNew();
        int total = 0;
        bool ok = true;
        foreach (var n in new[] { 1, 63, 64, 65, 127, 128, 512, 4096 })
        {
            var data = new byte[n];
            random.NextBytes(data);
            sp.Write(data, 0, n);
            var back = new byte[n];
            int got = 0;
            try
            {
                while (got < n)
                    got += sp.Read(back, got, n - got);
            }
            catch (TimeoutException) { }
            ok &= got == n && back.SequenceEqual(data);
            total += n;
            if (!ok)
            {
                r.Add("CDC-ACM echo byte-exact (packet boundaries 63/64/65, 4 KB)", false, $"{n} bytes: {got} came back");
                return;
            }
        }
        r.Add("CDC-ACM echo byte-exact (packet boundaries 63/64/65, 4 KB)", true,
              $"{total} bytes in {sw.Elapsed.TotalMilliseconds:F0} ms");
    }

    static async Task Network(Options o, Results r, ITarget target)
    {
        var s = Image(o, r, "Network protocols", "fcu_net: the network firmware. The PC serves DHCP, DNS, SNTP and the MQTT broker on the test adapter " +
                      "and checks every service end to end, under load too.", o.Elf("net"));
        if (!NetworkInterface.GetAllNetworkInterfaces().Any(n => n.GetIPProperties().UnicastAddresses.Any(a => a.Address.Equals(o.HostIp))))
            throw new InvalidOperationException($"no network adapter with {o.HostIp}" +
                (o.Renode ? " (emulation/renode/setup-tap.ps1)" : $": give the adapter to the FCU {o.HostIp}/24 (docs/hwtest.md)"));
        using var services = new HostServices(o.HostIp, o.DeviceIp);
        var console = target.Start(o.Elf("net"), "fcu_rev3-net.resc", "rto5s net");
        try
        {
            await new NetworkSuite(o, r, console, services).Run();
        }
        finally
        {
            s.Console.AddRange(console.Lines);
            target.Stop();
        }
    }
}

/// COM ports of USB devices by vendor and product id (the registry's USB enumeration). A
/// composite device (the CDC-ACM function behind an interface association) has its port under
/// the interface's key, VID_xxxx&PID_yyyy&MI_nn, not under the device's.
static class UsbPorts
{
    public static string? Find(int vid, int pid)
    {
        if (!OperatingSystem.IsWindows())
            return null;
        using var usb = Microsoft.Win32.Registry.LocalMachine.OpenSubKey(@"SYSTEM\CurrentControlSet\Enum\USB");
        if (usb == null)
            return null;
        var present = System.IO.Ports.SerialPort.GetPortNames();
        var prefix = $"VID_{vid:X4}&PID_{pid:X4}";
        foreach (var device in usb.GetSubKeyNames().Where(k => k.Equals(prefix, StringComparison.OrdinalIgnoreCase) ||
                                                              k.StartsWith(prefix + "&MI_", StringComparison.OrdinalIgnoreCase)))
        {
            using var key = usb.OpenSubKey(device);
            foreach (var instance in key?.GetSubKeyNames() ?? [])
            {
                using var parameters = key!.OpenSubKey($@"{instance}\Device Parameters");
                if (parameters?.GetValue("PortName") is string name && present.Contains(name))
                    return name;
            }
        }
        return null;
    }
}
