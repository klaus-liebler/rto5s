// SPDX-License-Identifier: MIT
// The builder of rto5s (docs/build-pipeline.md). It generates what the firmware compiles in and
// then runs CMake; CMake only compiles. Every step is a [BuildStep] method, called by its name:
//
//   dotnet run --project tools/builder/rto5s_builder -- Build --preset arm-h743
//   dotnet run --project tools/builder/rto5s_builder -- GenerateRegisterMaps --preset arm-h743
//
// --preset names a configure preset of CMakePresets.json; --binary-dir overrides its build tree
// (default build/<preset>). Generated files go to <build tree>/generated, never into the repository.
using FirmwareBuilder.Common;
using Rto5s.Builder;
using UniversalRegisterAccess;

BuildStepRunner.Run(args, a => new Rto5sContext(a), typeof(Steps), typeof(BoardSteps), typeof(Provisioning), typeof(ComponentCatalog));

namespace Rto5s.Builder
{
    public static class Steps
    {
        /// <summary>The register maps of the firmware: one schema directory each (UniversalRegisterAccess:
        /// classes with [ModbusRegion], fields with [ModbusRegister]) and the name of its OPC UA object
        /// below Objects. Output: generated/&lt;schema directory&gt;/register_map.hpp, register_map_opcua.hpp,
        /// register_map_bacnet.hpp; CMake puts that directory on the include path (rtos_generated()).</summary>
        public static readonly (string SchemaDir, string OpcUaRoot)[] RegisterMaps =
        [
            ("apps/net/registers", "FCU"),
            ("apps/esp32s3/registers", "ESP32S3"),
        ];

        [BuildStep]
        public static void GenerateRegisterMaps(Rto5sContext ctx)
        {
            foreach (var (schemaDir, opcUaRoot) in RegisterMaps)
            {
                var files = Directory.GetFiles(Path.Combine(ctx.RootDir, schemaDir), "*.cs").Order(StringComparer.Ordinal).ToList();
                if (files.Count == 0)
                {
                    throw new InvalidOperationException($"{schemaDir}: no *.cs schema files");
                }
                var outDir = Path.Combine(ctx.GeneratedDir, schemaDir);
                var (cpp, _, opcUa) = SchemaCompiler.Generate(files, opcUaRoot);
                Rto5sContext.WriteIfChanged(Path.Combine(outDir, "register_map.hpp"), cpp);
                Rto5sContext.WriteIfChanged(Path.Combine(outDir, "register_map_opcua.hpp"), opcUa);
                Rto5sContext.WriteIfChanged(Path.Combine(outDir, "register_map_bacnet.hpp"), SchemaCompiler.GenerateBacnet(files));
                // CMake compares the schema files with this stamp (cmake/rtos_generated.cmake)
                File.WriteAllText(Path.Combine(outDir, "generated.stamp"), DateTimeOffset.Now.ToString("O"));
                Console.WriteLine($"{schemaDir}: {files.Count} schema file(s) -> {outDir}");
            }
        }

        /// <summary>The WebSocket protocols (BestBinaryBuffers: C# schema files, ids.txt with the wire ids
        /// next to them). Output: generated/&lt;schema dir&gt;/ws_protocol.hpp for the firmware (CMake:
        /// rtos_generated()) and ws-protocol.ts for the web apps (Vite alias @protocol, BuildWebApps).
        /// New names get new ids, appended to the repository's ids.txt (the one source file the
        /// builder writes: the ids must stay the same for every build tree).</summary>
        public static readonly string[] WsProtocols =
        [
            "web/protocol",
        ];

        [BuildStep]
        public static void GenerateWsProtocol(Rto5sContext ctx)
        {
            foreach (var schemaDir in WsProtocols)
            {
                var dir = Path.Combine(ctx.RootDir, schemaDir);
                var files = Directory.GetFiles(dir, "*.cs").Order(StringComparer.Ordinal).ToList();
                var idsPath = Path.Combine(dir, "ids.txt");
                var ids = BestBinaryBuffers.IdMap.Load(idsPath);
                var (cpp, ts) = BestBinaryBuffers.SchemaCompiler.Generate(files, ids);
                ids.SaveIfDirty(idsPath);
                var outDir = Path.Combine(ctx.GeneratedDir, schemaDir);
                Rto5sContext.WriteIfChanged(Path.Combine(outDir, "ws_protocol.hpp"), cpp);
                Rto5sContext.WriteIfChanged(Path.Combine(outDir, "ws-protocol.ts"), ts);
                File.WriteAllText(Path.Combine(outDir, "generated.stamp"), DateTimeOffset.Now.ToString("O"));
                Console.WriteLine($"{schemaDir}: {files.Count} schema file(s) -> {outDir}");
            }
        }

        /// <summary>The web apps of the firmware (npm workspace web/: apps/*, packages/*). Each is built
        /// by Vite with the single-file plugin (web/packages/vite-firmware-single-file) into
        /// generated/&lt;app dir&gt;/index.html.br, which the firmware embeds (#embed). TestBlob adds
        /// blob.bin: 100 KB of fixed pseudo-random bytes for the network test's download.</summary>
        public static readonly (string AppDir, bool TestBlob)[] WebApps =
        [
            ("web/apps/fcu_net", true),
            ("web/apps/webmanager", false),
            ("web/apps/esp32s3_io", false),
        ];

        /// <summary>npm ci in web/ when node_modules is missing or older than package-lock.json.</summary>
        [BuildStep]
        public static void InstallWebPackages(Rto5sContext ctx)
        {
            var web = Path.Combine(ctx.RootDir, "web");
            var installed = Path.Combine(web, "node_modules", ".package-lock.json");
            if (File.Exists(installed) && File.GetLastWriteTimeUtc(installed) >= File.GetLastWriteTimeUtc(Path.Combine(web, "package-lock.json")))
            {
                Console.WriteLine("web/node_modules is up to date");
                return;
            }
            ProcessRunner.RunInheritShellCommand("npm ci", web);
        }

        [BuildStep]
        public static void BuildWebApps(Rto5sContext ctx)
        {
            // the application window of the apps: file: link in web/packages/webmanager-parts/package.json
            var uiShell = Path.GetFullPath(Path.Combine(ctx.RootDir, "..", "npm-packages", "@klaus-liebler", "ui-shell"));
            if (!File.Exists(Path.Combine(uiShell, "package.json")))
            {
                throw new InvalidOperationException($"{uiShell} is missing: clone https://github.com/klaus-liebler/npm-packages next to rto5s");
            }
            BuildStepRunner.Invoke(ctx, InstallWebPackages);
            BuildStepRunner.Invoke(ctx, GenerateWsProtocol);
            // the apps import the generated protocol as @protocol/ws-protocol (vite.config.ts)
            Environment.SetEnvironmentVariable("RTO5S_PROTOCOL_DIR", Path.Combine(ctx.GeneratedDir, "web", "protocol"));
            var vite = Path.Combine(ctx.RootDir, "web", "node_modules", "vite", "bin", "vite.js");
            foreach (var (appDir, testBlob) in WebApps)
            {
                var app = Path.Combine(ctx.RootDir, appDir);
                var outDir = Path.Combine(ctx.GeneratedDir, appDir);
                ProcessRunner.RunInherit("node", [vite, "build", app, "--config", Path.Combine(app, "vite.config.ts"), "--outDir", outDir, "--emptyOutDir"], app);
                var page = Path.Combine(outDir, "index.html.br");
                if (!File.Exists(page))
                {
                    throw new InvalidOperationException($"{appDir}: vite wrote no {page}");
                }
                if (testBlob)
                {
                    var blob = new byte[100 * 1024];
                    new Random(1).NextBytes(blob);
                    File.WriteAllBytes(Path.Combine(outDir, "blob.bin"), blob);
                }
                File.WriteAllText(Path.Combine(outDir, "generated.stamp"), DateTimeOffset.Now.ToString("O"));
                Console.WriteLine($"{appDir}: {new FileInfo(page).Length} bytes -> {page}");
            }
        }

        /// <summary>Everything the build tree needs before CMake compiles.</summary>
        [BuildStep]
        public static void Generate(Rto5sContext ctx)
        {
            BuildStepRunner.Invoke(ctx, GenerateRegisterMaps);
            BuildStepRunner.Invoke(ctx, BuildWebApps);  // generates the WebSocket protocols first
            BuildStepRunner.Invoke(ctx, Provisioning.GenerateBuildInfo);
            BuildStepRunner.Invoke(ctx, BoardSteps.GenerateBoardProfile);  // with a board: its certificate too
        }

        /// <summary>An update file (UpdateFile.cs): --out, --product, --chip, --version, optional
        /// --firmware, --section type=file (repeatable), --target, --label, --magic.</summary>
        [BuildStep]
        public static void MakeUpdate(Rto5sContext ctx)
        {
            var a = ctx.Args;
            var product = Cli.GetRequiredArgValue(a, "--product");
            var sections = new List<(ushort, byte[])>();
            var firmware = Cli.GetOptionalArgValue(a, "--firmware");
            var version = Cli.GetOptionalArgValue(a, "--version") ?? "";
            if (firmware is not null)
            {
                sections.Add((UpdateFile.FirmwareInfoSection, UpdateFile.FirmwareInfo(product, version,
                    DateTime.UtcNow.ToString("yyyy-MM-dd HH:mm"), Cli.GetRequiredArgValue(a, "--chip"))));
                sections.Add((UpdateFile.FirmwareSection, File.ReadAllBytes(Path.GetFullPath(firmware, ctx.RootDir))));
            }
            for (var i = 0; i + 1 < a.Count; ++i)
            {
                if (a[i] != "--section") continue;
                var (type, file) = (a[i + 1][..a[i + 1].IndexOf('=')], a[i + 1][(a[i + 1].IndexOf('=') + 1)..]);
                var t = Convert.ToUInt16(type, type.StartsWith("0x", StringComparison.Ordinal) ? 16 : 10);
                if (t == 0 || t >= 0x00F0) throw new ArgumentException($"--section {type}: application types are 0x0001..0x00EF");
                sections.Add((t, File.ReadAllBytes(Path.GetFullPath(file, ctx.RootDir))));
            }
            if (sections.Count == 0) throw new ArgumentException("nothing to put in: --firmware or --section");
            var bytes = UpdateFile.Build(Cli.GetOptionalArgValue(a, "--magic") ?? "RTO5SUPD", Cli.GetOptionalArgValue(a, "--target") ?? "",
                UpdateFile.CompatOf(product), Cli.GetOptionalArgValue(a, "--label") ?? $"{product} {version}",
                DateTimeOffset.UtcNow.ToUnixTimeSeconds(), sections);
            var output = Path.GetFullPath(Cli.GetRequiredArgValue(a, "--out"), ctx.RootDir);
            File.WriteAllBytes(output, bytes);
            Console.WriteLine($"{output}: {bytes.Length} bytes, {sections.Count} section(s)");
        }

        /// <summary>Generate, then configure and build with CMake.</summary>
        [BuildStep]
        public static void Build(Rto5sContext ctx)
        {
            BuildStepRunner.Invoke(ctx, Generate);
            BuildStepRunner.Invoke(ctx, Compile);
        }

        /// <summary>cmake --preset and cmake --build (in --binary-dir, if given).</summary>
        [BuildStep]
        public static void Compile(Rto5sContext ctx)
        {
            List<string> configure = ["--preset", ctx.Preset];
            if (ctx.BinaryDirOverride is not null) configure.AddRange(["-B", ctx.BinaryDir]);
            if (Cli.GetOptionalArgValue(ctx.Args, "--board") is { } board) configure.Add($"-DRTOS_BOARD={board}");
            ProcessRunner.RunInherit("cmake", configure, ctx.RootDir);
            if (ctx.BinaryDirOverride is not null)
            {
                // "cmake --build <dir>" does not get the preset's PATH: the compiler would miss its DLLs
                ctx.PutToolchainOnPath();
            }
            List<string> build = ctx.BinaryDirOverride is null ? ["--build", "--preset", ctx.Preset] : ["--build", ctx.BinaryDir];
            ProcessRunner.RunInherit("cmake", build, ctx.RootDir);
        }
    }

    public sealed class Rto5sContext(string[] args)
    {
        public IReadOnlyList<string> Args { get; } = args;

        /// <summary>The rto5s checkout (this file is tools/builder/rto5s_builder/Program.cs).</summary>
        public string RootDir { get; } = FindRoot();

        public string Preset => Cli.GetRequiredArgValue(Args, "--preset");
        public string? BinaryDirOverride => Cli.GetOptionalArgValue(Args, "--binary-dir");
        public string BinaryDir => Path.GetFullPath(BinaryDirOverride ?? Path.Combine("build", Preset), RootDir);
        public string GeneratedDir => Path.Combine(BinaryDir, "generated");

        /// <summary>The board archive: --board-archive, else RTOS_BOARD_ARCHIVE, else esp32_boards in
        /// the OneDrive folder (docs/build-pipeline.md). Board data never go into the repository.</summary>
        public string BoardArchive => Cli.GetOptionalArgValue(Args, "--board-archive")
            ?? Environment.GetEnvironmentVariable("RTOS_BOARD_ARCHIVE")
            ?? Path.Combine(Environment.GetEnvironmentVariable("OneDriveCommercial") ?? Environment.GetEnvironmentVariable("OneDrive")
                            ?? throw new InvalidOperationException("no board archive: --board-archive or RTOS_BOARD_ARCHIVE"), "esp32_boards");

        /// <summary>The build tree's board: --board, else RTOS_BOARD of its CMakeCache.txt; null: none.</summary>
        public string? Board => Cli.GetOptionalArgValue(Args, "--board") is { Length: > 0 } b ? b
            : CacheValue("RTOS_BOARD") is { Length: > 0 } c ? c : null;

        /// <summary>A cache variable as the build tree has it, else as the preset sets it
        /// (CMakePresets.json with its inherits; $penv{}, $env{}, ${sourceDir}, ${presetName}): the
        /// builder runs before the first configure.</summary>
        public string? PresetValue(string name) => CacheValue(name) ?? PresetCacheVariable(Preset, name);

        private string? PresetCacheVariable(string preset, string name)
        {
            using var doc = System.Text.Json.JsonDocument.Parse(File.ReadAllText(Path.Combine(RootDir, "CMakePresets.json")));
            var presets = doc.RootElement.GetProperty("configurePresets").EnumerateArray()
                .ToDictionary(p => p.GetProperty("name").GetString()!, p => p.Clone());
            string? Find(string n)
            {
                if (!presets.TryGetValue(n, out var p)) return null;
                if (p.TryGetProperty("cacheVariables", out var vars) && vars.TryGetProperty(name, out var v))
                {
                    return v.ValueKind == System.Text.Json.JsonValueKind.String ? v.GetString() : v.GetProperty("value").GetString();
                }
                if (!p.TryGetProperty("inherits", out var inh)) return null;
                var parents = inh.ValueKind == System.Text.Json.JsonValueKind.String ? [inh.GetString()!] : inh.EnumerateArray().Select(e => e.GetString()!).ToArray();
                return parents.Select(Find).FirstOrDefault(x => x is not null);
            }
            var value = Find(preset);
            if (value is null) return null;
            value = System.Text.RegularExpressions.Regex.Replace(value, @"\$p?env\{(\w+)\}", m => Environment.GetEnvironmentVariable(m.Groups[1].Value) ?? "");
            return value.Replace("${sourceDir}", RootDir).Replace("${presetName}", preset);
        }

        /// <summary>A cache variable of the build tree (null: no tree yet, or not set).</summary>
        public string? CacheValue(string name)
        {
            var path = Path.Combine(BinaryDir, "CMakeCache.txt");
            if (!File.Exists(path)) return null;
            var line = File.ReadLines(path).FirstOrDefault(l => l.StartsWith(name + ":", StringComparison.Ordinal));
            return line?[(line.IndexOf('=') + 1)..];
        }

        private static string FindRoot()
        {
            for (var dir = new DirectoryInfo(AppContext.BaseDirectory); dir is not null; dir = dir.Parent)
            {
                if (File.Exists(Path.Combine(dir.FullName, "CMakePresets.json")) && Directory.Exists(Path.Combine(dir.FullName, "tools", "builder")))
                {
                    return dir.FullName;
                }
            }
            for (var dir = new DirectoryInfo(Environment.CurrentDirectory); dir is not null; dir = dir.Parent)
            {
                if (File.Exists(Path.Combine(dir.FullName, "CMakePresets.json")) && Directory.Exists(Path.Combine(dir.FullName, "tools", "builder")))
                {
                    return dir.FullName;
                }
            }
            throw new InvalidOperationException("rto5s checkout not found (CMakePresets.json next to tools/builder)");
        }

        /// <summary>The build tree's toolchain (RTOS_GCC_ROOT in its CMakeCache.txt) first on PATH, as
        /// the presets do.</summary>
        public void PutToolchainOnPath()
        {
            var cache = File.ReadLines(Path.Combine(BinaryDir, "CMakeCache.txt")).FirstOrDefault(l => l.StartsWith("RTOS_GCC_ROOT:", StringComparison.Ordinal));
            if (cache is null)
            {
                return;
            }
            var bin = Path.Combine(cache[(cache.IndexOf('=') + 1)..], "bin");
            Environment.SetEnvironmentVariable("PATH", bin + Path.PathSeparator + Environment.GetEnvironmentVariable("PATH"));
        }

        /// <summary>Unchanged content is not written again: its time stamp stays, and CMake compiles
        /// nothing again because of it.</summary>
        public static void WriteIfChanged(string path, string content)
        {
            if (File.Exists(path) && File.ReadAllText(path) == content)
            {
                return;
            }
            Directory.CreateDirectory(Path.GetDirectoryName(path)!);
            File.WriteAllText(path, content);
        }
    }
}
