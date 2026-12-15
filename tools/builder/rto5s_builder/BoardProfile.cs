// SPDX-License-Identifier: MIT
// The board profile (docs/build-pipeline.md, "Board profile"): read a connected board into the
// board archive, calibrate its PHY there (ESP32-S3), and render the archive's data of the build
// tree's board into generated/board/rtos_board_profile.hpp (the names of boards/no_profile).
//
//   ReadBoard --port COM11                      chip, MAC, flash, eFuses -> <archive>/<id>/
//   CalibrateBoard --port COM11 --preset esp32s3  esp32s3_phy_cal in RAM -> esp32s3_phy.json
//   CalibrateBoard --qemu --preset esp32s3         the same in Espressif's QEMU (tests)
//   GenerateBoardProfile --preset P --board <id>  (Generate does it when the tree has a board)
//
// The archive: --board-archive <dir>, else RTOS_BOARD_ARCHIVE, else <OneDrive>\esp32_boards. Its
// data never go into the repository (as the Wi-Fi credentials).
using System.Globalization;
using System.Text;
using System.Text.Json;
using System.Text.Json.Nodes;
using System.Text.RegularExpressions;
using FirmwareBuilder.Common;
using FirmwareBuilder.Common.Esp32;

namespace Rto5s.Builder;

public static class BoardSteps
{
    /// <summary>The PHY's calibration data as the firmware compiles them in: version (4 bytes), MAC
    /// (6), phy_param from byte 12, checksum at 0x2F0 (port/esp32s3/wifi/src/phy_storage.cpp).</summary>
    public const int PhyCalibrationBytes = 0x2F4;
    public const string PhyFile = "esp32s3_phy.json";
    public const string InfoFile = "board_info.json";

    [BuildStep]
    public static void ReadBoard(Rto5sContext ctx)
    {
        var port = Cli.GetRequiredArgValue(ctx.Args, "--port");
        EspIdfEnvironment.Ensure();
        var output = ProcessRunner.Run("esptool", ["--port", port, "flash-id"], ctx.RootDir);
        var chip = Regex.Match(output, @"Chip type:\s*(\S+)").Groups[1].Value;
        var macText = Regex.Match(output, @"MAC:\s*([0-9a-fA-F:]{17})").Groups[1].Value;
        if (chip.Length == 0 || macText.Length == 0)
        {
            throw new InvalidOperationException($"esptool flash-id on {port}: no chip type or MAC\n{output}");
        }
        var features = Regex.Match(output, @"Features:[ \t]*([^\r\n]*)").Groups[1].Value.Trim();
        var flash = Regex.Match(output, @"Detected flash size:\s*(\d+)MB");
        var mac = ParseMac(macText);
        var id = ChipIdEsp32.FromEsp32Mac48(mac).ToBoardUid();
        var dir = Path.Combine(ctx.BoardArchive, id);
        Directory.CreateDirectory(dir);

        var efuses = ProcessRunner.Run("espefuse", ["--port", port, "summary", "--format", "json"], ctx.RootDir);
        var json = efuses.IndexOf('{');
        if (json < 0)
        {
            throw new InvalidOperationException($"espefuse summary on {port}: no JSON\n{efuses}");
        }
        File.WriteAllText(Path.Combine(dir, "efuse_summary.json"), efuses[json..]);

        var path = Path.Combine(dir, InfoFile);
        var known = File.Exists(path);
        var record = BoardStateStore.EnsureBoard(path, updateLastConnected: true,
            now => new BoardRecord(now, now, null, [], Mac: mac));
        BoardStateStore.Save(path, record with
        {
            Mac = mac,
            McuType = chip,
            ChipFeatures = features,
            FlashSizeMiB = flash.Success ? int.Parse(flash.Groups[1].Value, CultureInfo.InvariantCulture) : record.FlashSizeMiB,
            Psram = Esp32ChipInfo.DerivePsram(chip, features) ?? record.Psram,
            HardwareInfoSource = $"esptool {DateTimeOffset.Now:yyyy-MM-dd}",
        });
        Console.WriteLine($"{chip} {macText}: board {id} ({(known ? "known" : "new")}) in {dir}");
        Console.WriteLine($"use it: --board {id}");
    }

    /// <summary>Runs esp32s3_phy_cal (built in the preset's tree) on the board in RAM, or with --qemu
    /// in the emulator, and stores its calibration in the board archive. With --qemu the board is
    /// the emulator's chip (its MAC), for testing the profile path.</summary>
    [BuildStep]
    public static void CalibrateBoard(Rto5sContext ctx)
    {
        var dir = Path.Combine(ctx.BinaryDir, "apps", "esp32s3");
        string output;
        string source;
        if (Cli.HasFlag(ctx.Args, "--qemu"))
        {
            var qemu = ctx.CacheValue("RTOS_QEMU_ESP32") ?? throw new InvalidOperationException("RTOS_QEMU_ESP32 is not set in the build tree");
            output = ProcessRunner.Run("python", ["-I", Path.Combine(ctx.RootDir, "emulation", "run.py"), "qemu",
                Path.Combine(dir, "esp32s3_phy_cal.flash.bin"), "--platform", "esp32s3", "--exe", qemu, "--timeout", "120"], ctx.RootDir);
            source = "qemu";
        }
        else
        {
            var port = Cli.GetOptionalArgValue(ctx.Args, "--port") ?? throw new ArgumentException("--port <COMx> or --qemu");
            EspIdfEnvironment.Ensure();  // its Python has esptool and pyserial
            output = ProcessRunner.Run("python", [Path.Combine(ctx.RootDir, "tools", "esp32s3_ramrun.py"), port,
                Path.Combine(dir, "esp32s3_phy_cal.img"), "10"], ctx.RootDir);
            source = $"board {port}";
        }
        var cal = ParsePhyCal(output);
        var id = ChipIdEsp32.FromEsp32Mac48(cal.Mac).ToBoardUid();
        var boardDir = Path.Combine(ctx.BoardArchive, id);
        Directory.CreateDirectory(boardDir);
        var info = Path.Combine(boardDir, InfoFile);
        if (!File.Exists(info))
        {
            BoardStateStore.EnsureBoard(info, updateLastConnected: true, now => new BoardRecord(now, now, null, [], Mac: cal.Mac));
        }
        var node = PhyJson(cal, source);
        File.WriteAllText(Path.Combine(boardDir, PhyFile), node.ToJsonString(new JsonSerializerOptions { WriteIndented = true, Encoder = System.Text.Encodings.Web.JavaScriptEncoder.UnsafeRelaxedJsonEscaping }) + "\n");
        Console.WriteLine($"PHY calibration of board {id} ({source}, {cal.CalibrationUs} us) -> {Path.Combine(boardDir, PhyFile)}");
    }

    /// <summary>generated/board/rtos_board_profile.hpp of the board (--board, else RTOS_BOARD of the
    /// build tree; nothing without one), and board.id, which CMake compares with RTOS_BOARD.</summary>
    [BuildStep]
    public static void GenerateBoardProfile(Rto5sContext ctx)
    {
        var id = ctx.Board;
        if (id is null)
        {
            Console.WriteLine("no board (--board, RTOS_BOARD): the firmware uses boards/no_profile");
            return;
        }
        var dir = Path.Combine(ctx.BoardArchive, id);
        var info = Path.Combine(dir, InfoFile);
        if (!File.Exists(info))
        {
            throw new InvalidOperationException($"board {id}: no {info} (ReadBoard --port <port> reads a connected board)");
        }
        var record = JsonSerializer.Deserialize<BoardRecord>(File.ReadAllText(info), JsonDefaults.Compact)
                     ?? throw new InvalidOperationException($"{info}: unreadable");
        byte[]? phy = null;
        var phyPath = Path.Combine(dir, PhyFile);
        if (File.Exists(phyPath))
        {
            var root = JsonNode.Parse(File.ReadAllText(phyPath))!;
            phy = Convert.FromHexString(root["data"]!.GetValue<string>());
            var phyMac = ParseMac(root["mac"]!.GetValue<string>());
            if (record.Mac is { } m && m != phyMac)
            {
                throw new InvalidOperationException($"{phyPath}: MAC {root["mac"]} is not the board's");
            }
        }
        var header = RenderProfile(id, record, phy, Provisioning.WebCredentials(info, id));
        var outDir = Path.Combine(ctx.GeneratedDir, "board");
        Rto5sContext.WriteIfChanged(Path.Combine(outDir, "rtos_board_profile.hpp"), header);
        Rto5sContext.WriteIfChanged(Path.Combine(outDir, "board.id"), id + "\n");
        Console.WriteLine($"board profile {id}{(phy is null ? " (no PHY calibration)" : " with PHY calibration")} -> {outDir}");
        BuildStepRunner.Invoke(ctx, Provisioning.GenerateBoardCertificate);
    }

    public sealed record PhyCal(long Mac, int Version, int MaxTxPowerDbm, int CalibrationUs, byte[] Data);

    /// <summary>The PHYCAL lines of esp32s3_phy_cal (apps/esp32s3/phy_cal.cpp).</summary>
    public static PhyCal ParsePhyCal(string output)
    {
        if (!output.Contains("SELFTEST RESULT: PASS", StringComparison.Ordinal) || !output.Contains("PHYCAL END", StringComparison.Ordinal))
        {
            throw new InvalidOperationException($"esp32s3_phy_cal did not pass:\n{output}");
        }
        string Value(string key) => Regex.Match(output, $@"^PHYCAL {key} (\S+)", RegexOptions.Multiline) is { Success: true } m
            ? m.Groups[1].Value : throw new InvalidOperationException($"no PHYCAL {key}");
        var data = new byte[PhyCalibrationBytes];
        var filled = 0;
        foreach (Match m in Regex.Matches(output, @"^PHYCAL data (0x[0-9A-Fa-f]+) ([0-9a-f]+)\r?$", RegexOptions.Multiline))
        {
            var at = Convert.ToInt32(m.Groups[1].Value, 16);
            var bytes = Convert.FromHexString(m.Groups[2].Value);
            bytes.CopyTo(data, at);
            filled += bytes.Length;
        }
        if (filled != PhyCalibrationBytes)
        {
            throw new InvalidOperationException($"PHYCAL data: {filled} bytes, expected {PhyCalibrationBytes}");
        }
        static int Int(string s) => int.Parse(s, CultureInfo.InvariantCulture);
        return new PhyCal(ParseMac(Value("mac")), Int(Value("version")), Int(Value("max_tx_power_dbm")), Int(Value("calibration_us")), data);
    }

    /// <summary>esp32s3_phy.json: the data (what the firmware compiles in) and, for people, some of
    /// the values in them (phy_param offsets of port/esp32s3/wifi/include/.../phy_param.hpp).</summary>
    public static JsonObject PhyJson(PhyCal cal, string source)
    {
        const int param = 12;
        short I16(int at) => BitConverter.ToInt16(cal.Data, param + at);
        ushort U16(int at) => BitConverter.ToUInt16(cal.Data, param + at);
        return new JsonObject
        {
            ["chip"] = "ESP32-S3",
            ["mac"] = FormatMac(cal.Mac),
            ["source"] = source,
            ["measuredAt"] = DateTimeOffset.Now.ToString("yyyy-MM-ddTHH:mm:sszzz", CultureInfo.InvariantCulture),
            ["calVersion"] = cal.Version,
            ["maxTxPowerDbm"] = cal.MaxTxPowerDbm,
            ["calibrationUs"] = cal.CalibrationUs,
            ["decoded"] = new JsonObject
            {
                ["powerDetectorZero"] = U16(0x0DA),
                ["powerDetectorReference"] = U16(0x0DC),
                ["frequencyOffsetKhz"] = I16(0x0E0),
                ["txIq"] = $"0x{U16(0x14C):X4}",
                ["rxIq"] = new JsonArray($"0x{U16(0x150):X4}", $"0x{U16(0x152):X4}"),
                ["txCapacitors"] = new JsonArray(cal.Data.Skip(param + 0x158).Take(9).Select(b => (JsonNode)(int)b).ToArray()),
            },
            ["data"] = Convert.ToHexString(cal.Data).ToLowerInvariant(),
        };
    }

    /// <summary>The board's host name (mDNS: &lt;hostname&gt;.local): board_info.json's, else
    /// esp32s3-&lt;last 6 hex digits of the MAC&gt;.</summary>
    public static string Hostname(BoardRecord record, string id) =>
        record.Hostname ?? (record.Mac is { } h ? $"esp32s3-{BoardPaths.Mac6Char(h)}" : id);

    public static string Hostname(Rto5sContext ctx, string id) =>
        Hostname(JsonSerializer.Deserialize<BoardRecord>(File.ReadAllText(Path.Combine(ctx.BoardArchive, id, InfoFile)), JsonDefaults.Compact)!, id);

    public static string RenderProfile(string id, BoardRecord record, byte[]? phy,
                                       (string User, int Iterations, byte[] Salt, byte[] Hash) web)
    {
        var mac = record.Mac is { } m ? Enumerable.Range(0, 6).Select(i => (byte)(m >> (8 * (5 - i)))).ToArray() : new byte[6];
        var hostname = Hostname(record, id);
        static string Bytes(IEnumerable<byte> b) => string.Join(", ", b.Select(x => $"0x{x:X2}"));
        var sb = new StringBuilder();
        sb.Append($$"""
            // SPDX-License-Identifier: MIT
            // GENERATED by tools/builder/rto5s_builder (GenerateBoardProfile) from the board archive's
            // {{id}}: never edit, never commit (board data). Names: boards/no_profile/rtos_board_profile.hpp.
            #pragma once

            #include <array>
            #include <cstdint>
            #include <string_view>

            namespace rtos::board_profile {

            inline constexpr bool present = true;
            inline constexpr std::string_view id = "{{id}}";
            inline constexpr std::string_view hostname = "{{hostname}}";
            inline constexpr std::array<std::uint8_t, 6> mac = {{{Bytes(mac)}}};
            /// The web UI's first account: the board's one-time password (board archive, label) as
            /// PBKDF2-HMAC-SHA256 record (rtos/auth/credentials.hpp), never the password.
            inline constexpr std::string_view web_admin_user = "{{web.User}}";
            inline constexpr std::uint32_t web_admin_iterations = {{web.Iterations}};
            inline constexpr std::array<std::uint8_t, 16> web_admin_salt = {{{Bytes(web.Salt)}}};
            inline constexpr std::array<std::uint8_t, 32> web_admin_hash = {{{Bytes(web.Hash)}}};

            """);
        if (phy is null)
        {
            sb.Append("inline constexpr std::array<std::uint8_t, 0> esp32s3_phy_calibration{};\n");
        }
        else
        {
            sb.Append($"inline constexpr std::array<std::uint8_t, {phy.Length}> esp32s3_phy_calibration = {{\n");
            for (var i = 0; i < phy.Length; i += 16)
            {
                sb.Append("    ").Append(Bytes(phy.Skip(i).Take(16))).Append(",\n");
            }
            sb.Append("};\n");
        }
        sb.Append("\n}  // namespace rtos::board_profile\n");
        return sb.ToString();
    }

    public static long ParseMac(string text) =>
        text.Split(':').Select(h => Convert.ToByte(h, 16)).Aggregate(0L, (acc, b) => (acc << 8) | b);

    public static string FormatMac(long mac) =>
        string.Join(":", Enumerable.Range(0, 6).Select(i => ((mac >> (8 * (5 - i))) & 0xFF).ToString("x2", CultureInfo.InvariantCulture)));
}
