// SPDX-License-Identifier: MIT
// The component catalog of rto5s (docs/components.md): what the framework offers, which sources a
// component compiles, which third-party code it ships under which licence - and, for an
// application, which components it uses.
//
//   dotnet run --project tools/builder/rto5s_builder -- Components                    # check the catalog
//   dotnet run --project tools/builder/rto5s_builder -- Components --app apps/esp32s3/io_demo.cpp
//
// The model (Klaus, 2026-12-15: the builder leads, CMake stays minimal, the application composes):
// - A component is a directory of headers under include/rtos (or port/<chip>/include/rtos). Most
//   are header-only: an application uses one by including it; templates compile only what the
//   application instantiates; nothing is compiled for a component nobody includes.
// - Some components have sources (a static library, compiled once per build tree, never depending
//   on the application configuration: RTOS_LIBRARY_TU). Their library is needed exactly when the
//   application includes - directly or through other headers - a header that a source of the
//   library implements (the source's first rtos include). The linker takes only what is referenced.
// - Configuration is not here: template arguments and the application header (rtos/app_config.hpp).
// The catalog is checked against the tree: every header directory belongs to exactly one
// component, every source and third-party directory exists, every library source is listed.
using System.Text.RegularExpressions;
using FirmwareBuilder.Common;

namespace Rto5s.Builder
{
    public sealed record ThirdParty(string Dir, string Name, string Licence);

    public sealed record Component(
        string Name,
        string Description,
        string[] Headers,               // directories or files below include/rtos (relative to it)
        string? Library = null,         // the CMake target that compiles Sources
        string[]? Sources = null,       // files or directories below the repository root
        string[]? Requires = null,      // libraries the library itself links (third party)
        ThirdParty[]? ThirdParty = null);

    public static partial class ComponentCatalog
    {
        private static readonly ThirdParty WolfSsl = new("third_party/wolfssl",
            "wolfSSL 5.9.4 / wolfSSH 1.6.0 (fetched at configure: cmake/wolfssl.cmake, cmake/wolfssh.cmake)", "GPL-3.0 or commercial (wolfSSL Inc.)");

        public static readonly Component[] Catalog =
        [
            new("core", "Kernel types, configuration, time, tracing, printf, resource checks",
                ["rtos.hpp", "config.hpp", "app_config.hpp", "distinct.hpp", "ext_ram.hpp", "printf.hpp", "time.hpp", "trace.hpp"]),
            new("kernel", "Preemptive kernel: threads, scheduler, timers, notifications", ["kernel"]),
            new("sync", "Mutexes, semaphores, queues, seqlock, block pool", ["sync"]),
            new("foreign", "OS adapter objects for foreign code (the Wi-Fi blobs)", ["foreign"]),
            new("log", "Logging", ["log"]),
            new("serial", "Serial framing", ["serial"]),
            new("terminal", "Command terminal", ["terminal"]),
            new("storage", "Block devices, flash disk, NVS, SD card, CRC", ["storage"]),
            new("fs", "FAT file system and paths", ["fs"]),
            new("json", "JSON reader and writer", ["json"]),
            new("devices", "External chips: I2C sensors (SensorRunner), 1-Wire (DS2482, DS18B20), ADCs, I/O expanders, PWM, amplifier, codec, displays, motor drivers, CAN/I2C interfaces",
                ["devices"]),
            new("led", "Addressable LEDs and animations", ["led"]),
            new("display", "Canvas, fonts, draw lists, 3D", ["display"]),
            new("ui", "Widgets on the display canvas", ["ui"]),
            new("motion", "Stepper motion profiles (sigmoid, trapezoid) on timers", ["motion"]),
            new("control", "Controllers: PID, PID-T1", ["control"]),
            new("modbus", "Modbus RTU and register banks", ["modbus"]),
            new("canopen", "CANopen slave", ["canopen"]),
            new("ethercat", "EtherCAT slave (LAN9253)", ["ethercat"]),
            new("usb", "USB device stack: CDC, NCM, WebUSB", ["usb"]),
            new("usb_pd", "USB Power Delivery sink; PHYs: STM32 UCPD (port), FUSB302B over I2C", ["usb_pd"]),
            new("net", "IPv4/IPv6 stack, DHCP, DNS, mDNS, SNTP, HTTP, MQTT, Modbus TCP and the network thread", ["net"]),
            new("tls", "TLS (HTTPS, MQTT over TLS), WebSocket, SSH log terminal on wolfSSL/wolfSSH",
                ["net/tls.hpp", "net/tls_memory.hpp", "net/websocket.hpp", "net/ssh.hpp"], "rtos_tls",
                ["src/net/tls.cpp", "src/net/tls_memory.cpp", "src/net/websocket.cpp", "src/net/ssh.cpp"], ["rtos_wolfssl", "rtos_wolfssh"],
                [WolfSsl]),
            new("auth", "Accounts, sessions, PBKDF2, login throttling", ["auth"], "rtos_tls", ["src/auth/pbkdf2.cpp"]),
            new("mqtt", "MQTT register mapping", ["mqtt"]),
            new("web", "Web manager and its plugins", ["web"]),
            new("opcua", "OPC UA server (Basic256Sha256 on wolfCrypt)", ["opcua"], "rtos_opcua", ["src/opcua"], ["rtos_wolfssl"], [WolfSsl]),
            new("bacnet", "BACnet device application layer (B/IP: net/bacnet_ip.hpp)", ["bacnet"], "rtos_bacnet", ["src/bacnet"],
                ThirdParty: [new("third_party/vts", "BACnet VTS scripts (tests only)", "see third_party/vts")]),
            new("plc", "IEC 61131-3 bytecode VM and slot store", ["plc"], "rtos_plc", ["src/plc"]),
            new("update", "Update files, firmware and package slots", ["update"], "rtos_update", ["src/update"], ["rtos_wolfssl"], [WolfSsl]),
            new("wifi", "802.11 upper MAC: WPA2 handshake, CCMP, station, access point", ["wifi"], "rtos_wifi", ["src/wifi"], ["rtos_wolfssl"], [WolfSsl]),
            new("audio", "MP3 decoding, a heap-free sound player, RTTTL melodies for a buzzer", ["audio"], "rtos_audio", ["src/audio"],
                ThirdParty: [new("third_party/minimp3", "minimp3 (lieff, commit eeac2cf)", "CC0-1.0")]),
        ];

        [GeneratedRegex(@"^\s*#\s*include\s*[""<]([^"">]+)["">]", RegexOptions.Multiline)]
        private static partial Regex IncludeRegex();

        /// <summary>Checks the catalog against the tree; with --app (files or directories, repeatable),
        /// lists the components and libraries the application uses.</summary>
        [BuildStep]
        public static void Components(Rto5sContext ctx)
        {
            var root = ctx.RootDir;
            var errors = Check(root);
            foreach (var e in errors) Console.Error.WriteLine($"catalog: {e}");
            if (errors.Count > 0) throw new InvalidOperationException($"{errors.Count} catalog error(s) - tools/builder/rto5s_builder/Components.cs");
            Console.WriteLine($"{Catalog.Length} components, catalog matches the tree");

            var apps = new List<string>();
            for (var i = 0; i + 1 < ctx.Args.Count; ++i)
                if (ctx.Args[i] == "--app") apps.Add(Path.GetFullPath(ctx.Args[i + 1], root));
            if (apps.Count == 0)
            {
                foreach (var c in Catalog)
                    Console.WriteLine($"  {c.Name,-10} {(c.Library is null ? "header-only" : c.Library),-12} {c.Description}");
                return;
            }
            var used = Uses(root, apps);
            Console.WriteLine("components used:");
            foreach (var (c, via, _) in used)
                Console.WriteLine($"  {c.Name,-10} {(c.Library is null ? "header-only" : c.Library),-12} (e.g. rtos/{via})");
            var libs = used.Where(u => u.Component.Library is not null && ImplementedHeaders(root, u.Component).Overlaps(u.Headers))
                .Select(u => u.Component).SelectMany(c => new[] { c.Library! }.Concat(c.Requires ?? [])).Distinct().ToList();
            Console.WriteLine($"libraries to link: {(libs.Count == 0 ? "none (header-only)" : string.Join(" ", libs))}");
            foreach (var t in used.Select(u => u.Component).SelectMany(c => c.ThirdParty ?? []).Distinct())
                Console.WriteLine($"third party shipped: {t.Name} - {t.Licence} ({t.Dir})");
        }

        /// <summary>Catalog errors: headers without a component or with two, missing files.</summary>
        public static List<string> Check(string root)
        {
            var errors = new List<string>();
            var include = Path.Combine(root, "include", "rtos");
            var owner = new Dictionary<string, string>(StringComparer.Ordinal);
            foreach (var c in Catalog)
            {
                foreach (var h in c.Headers)
                {
                    var p = Path.Combine(include, h);
                    if (!File.Exists(p) && !Directory.Exists(p)) errors.Add($"{c.Name}: no include/rtos/{h}");
                }
                foreach (var s in c.Sources ?? [])
                    if (!File.Exists(Path.Combine(root, s)) && !Directory.Exists(Path.Combine(root, s))) errors.Add($"{c.Name}: no {s}");
                foreach (var t in c.ThirdParty ?? [])
                    if (!Directory.Exists(Path.Combine(root, t.Dir))) errors.Add($"{c.Name}: no {t.Dir}");
            }
            foreach (var file in Directory.EnumerateFiles(include, "*.hpp", SearchOption.AllDirectories))
            {
                var rel = Rel(include, file);
                var owners = Owners(rel);
                if (owners.Count != 1) errors.Add($"include/rtos/{rel}: {(owners.Count == 0 ? "in no component" : "in " + string.Join(", ", owners.Select(o => o.Name)))}");
            }
            // every library source of src/ is in the catalog
            foreach (var file in Directory.EnumerateFiles(Path.Combine(root, "src"), "*.cpp", SearchOption.AllDirectories))
            {
                var rel = Rel(root, file);
                if (!Catalog.Any(c => (c.Sources ?? []).Any(s => Covers(s, rel)))) errors.Add($"{rel}: in no component");
            }
            return errors;
        }

        /// <summary>Components the files include, transitively, each with the headers that led there.</summary>
        public static List<(Component Component, string Via, HashSet<string> Headers)> Uses(string root, IEnumerable<string> starts)
        {
            var include = Path.Combine(root, "include", "rtos");
            var seen = new HashSet<string>(StringComparer.Ordinal);
            var queue = new Queue<string>();
            foreach (var s in starts)
            {
                var files = Directory.Exists(s) ? Directory.EnumerateFiles(s, "*.*", SearchOption.AllDirectories).Where(f => f.EndsWith(".cpp") || f.EndsWith(".hpp"))
                    : [s];
                foreach (var f in files) foreach (var inc in Includes(f)) queue.Enqueue(inc);
            }
            // the include path of a firmware: rto5s, the chip packages, the boards
            var dirs = new List<string> { Path.Combine(root, "include") };
            foreach (var top in new[] { "port", "boards" })
                dirs.AddRange(Directory.EnumerateDirectories(Path.Combine(root, top)).Select(d => Path.Combine(d, "include")).Where(Directory.Exists));
            while (queue.TryDequeue(out var rel))
            {
                if (!seen.Add(rel)) continue;
                var path = dirs.Select(d => Path.Combine(d, rel)).FirstOrDefault(File.Exists);
                if (path is not null) foreach (var inc in Includes(path)) queue.Enqueue(inc);
            }
            seen.RemoveWhere(r => !r.StartsWith("rtos/", StringComparison.Ordinal) || r.StartsWith("rtos/port/", StringComparison.Ordinal));
            var result = new List<(Component, string, HashSet<string>)>();
            foreach (var c in Catalog)
            {
                var hs = seen.Select(s => s["rtos/".Length..]).Where(s => Owners(s) is [var o] && o == c).ToHashSet(StringComparer.Ordinal);
                if (hs.Count > 0) result.Add((c, hs.Order(StringComparer.Ordinal).First(), hs));
            }
            return result;
        }

        /// <summary>The headers a component's sources implement: each source's first rtos include.</summary>
        public static HashSet<string> ImplementedHeaders(string root, Component c)
        {
            var set = new HashSet<string>(StringComparer.Ordinal);
            foreach (var s in c.Sources ?? [])
            {
                var p = Path.Combine(root, s);
                var files = Directory.Exists(p) ? Directory.EnumerateFiles(p, "*.cpp", SearchOption.AllDirectories) : [p];
                foreach (var f in files)
                    if (Includes(f).FirstOrDefault(i => i.StartsWith("rtos/", StringComparison.Ordinal)) is { } first) set.Add(first["rtos/".Length..]);
            }
            return set;
        }

        /// <summary>The components of a header: those with the longest (most specific) entry covering it.</summary>
        private static List<Component> Owners(string rel)
        {
            var matches = Catalog.SelectMany(c => c.Headers.Where(h => Covers(h, rel)).Select(h => (c, h.Length))).ToList();
            if (matches.Count == 0) return [];
            var best = matches.Max(m => m.Length);
            return matches.Where(m => m.Length == best).Select(m => m.c).Distinct().ToList();
        }

        private static IEnumerable<string> Includes(string file) =>
            IncludeRegex().Matches(File.ReadAllText(file)).Select(m => m.Groups[1].Value);

        private static bool Covers(string entry, string rel) =>
            rel == entry || rel.StartsWith(entry.TrimEnd('/') + "/", StringComparison.Ordinal);

        private static string Rel(string dir, string file) => Path.GetRelativePath(dir, file).Replace('\\', '/');
    }
}
