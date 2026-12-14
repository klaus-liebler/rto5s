// SPDX-License-Identifier: MIT
using System.Text.RegularExpressions;

namespace FirmwareBuilder.Common.Stm32;

public sealed record Stm32UidReadResult(string Uid, uint[] Words);

public sealed record Stm32HardwareIdentity(
    string ChipUid,
    string ShortId,
    string Hostname,
    byte[] UsbNcmMac,
    byte[] EthMac)
{
    // Reine Funktion von ChipId, dieselbe Formel wie bei ESP32 (s. ChipId.FormatBoardUid) -- der
    // Umweg ueber FromChipUidHex/ToBoardUid statt weiterhin "{ShortId}_{ChipUid}" von Hand zu
    // bauen, ist hier ein No-Op (STM32s 96 Bit sind exakt 3 volle Woerter, s. ChipIdStm32.ToBoardUid-
    // Kommentar), macht aber den gemeinsamen Code-Pfad tatsaechlich gemeinsam.
    public string BoardId => ChipIdStm32.FromChipUidHex(ChipUid).ToBoardUid();
}

public static class Stm32HardwareIdentityService
{
    // Die 96-Bit-Unique-ID liegt je nach Chip woanders. Welcher Chip dran ist, meldet
    // STM32_Programmer_CLI beim Verbinden als "Device ID" (DBGMCU_IDCODE.DEV_ID; die Werte sind die
    // seiner Data_Base/STM32_Prog_DB_0x*.xml):
    //   0x484 STM32H56x/573: UID_BASE 0x08FFF800 (RM0481)
    //   0x450 STM32H742/743/750/753: UID_BASE 0x1FF1E800 (ST stm32h743xx.h)
    private static readonly Dictionary<int, string> UidAddressByDeviceId = new()
    {
        [0x484] = "0x08FFF800",
        [0x450] = "0x1FF1E800",
    };

    /// The address of the 96-bit unique ID for a Device ID, false for a chip not listed above.
    public static bool TryGetUidAddress(int deviceId, out string uidAddress) =>
        UidAddressByDeviceId.TryGetValue(deviceId, out uidAddress!);

    /// The chip family of a Device ID, as board_info.json's mcuType records it.
    public static string McuTypeName(int deviceId) => deviceId switch
    {
        0x484 => "STM32H563",
        0x450 => "STM32H743",
        _ => $"STM32 (Device ID 0x{deviceId:X3})",
    };

    public static Stm32UidReadResult ReadUniqueId(IStm32ProgrammerOptions options, string workingDirectory)
    {
        var cliPath = options.ResolveStm32ProgrammerCli();
        // the connection that worked (normal or under reset) also reads the UID
        return Stm32Connection.WithFallback(connect =>
        {
            var deviceId = ParseDeviceId(ProcessRunner.Run(cliPath, connect, workingDirectory));
            if (!UidAddressByDeviceId.TryGetValue(deviceId, out var uidAddress))
            {
                throw new InvalidOperationException(
                    $"Unbekannter Chip (Device ID 0x{deviceId:X3}): keine Unique-ID-Adresse hinterlegt. Bekannt: " +
                    string.Join(", ", UidAddressByDeviceId.Keys.Select(k => $"0x{k:X3}")) + ".");
            }
            var output = ProcessRunner.Run(cliPath, [.. connect, "-r32", uidAddress, "12"], workingDirectory);
            return ParseUniqueId(output, uidAddress);
        }, ex => RunProgrammerError(cliPath, ex));
    }

    /// <summary>Die Device ID aus der Verbindungsausgabe von STM32_Programmer_CLI ("Device ID   : 0x450").</summary>
    public static int ParseDeviceId(string output)
    {
        var match = Regex.Match(output, @"Device ID\s*:\s*0x([0-9A-Fa-f]+)");
        if (!match.Success)
        {
            throw new InvalidOperationException($"Konnte die Device ID nicht aus der STM32_Programmer_CLI-Ausgabe lesen:\n{output}");
        }
        return Convert.ToInt32(match.Groups[1].Value, 16);
    }

    /// The final failure of the connection (normal and under reset), explained.
    private static Exception RunProgrammerError(string cliPath, ProcessException ex)
    {
        if (ex.ExitCode == -1)
        {
            return new InvalidOperationException(
                $"STM32_Programmer_CLI.exe nicht gefunden unter:\n  {cliPath}\n" +
                "Pruefe die STM32CubeProgrammer-Installation bzw. die Umgebungsvariable STM32_PRG_PATH " +
                "(darf auf die .exe selbst oder deren bin/-Ordner zeigen).", ex);
        }

        var details = (ex.StdErr.Length > 0 ? ex.StdErr : ex.StdOut).Trim();
        return new InvalidOperationException(
            $"STM32_Programmer_CLI konnte das Board nicht auslesen (Exit-Code {ex.ExitCode}, auch nicht unter Reset).\n" +
            "Moegliche Ursachen: ST-LINK nicht angeschlossen/nicht mit Strom versorgt, oder bereits von " +
            "einer anderen Anwendung belegt (z.B. eine laufende Debug-Sitzung in STM32CubeIDE -- die " +
            "beenden und erneut versuchen), oder NRST nicht am ST-LINK-Stecker.\n" +
            (details.Length > 0 ? $"Ausgabe des Tools:\n{details}" : ""), ex);
    }

    /// <summary>Die drei UID-Woerter aus der Ausgabe von "-r32 &lt;uidAddress&gt; 12".</summary>
    public static Stm32UidReadResult ParseUniqueId(string output, string uidAddress)
    {
        var match = Regex.Match(
            output,
            $@"{Regex.Escape(uidAddress)}\s*:\s*([0-9A-Fa-f]{{8}})\s+([0-9A-Fa-f]{{8}})\s+([0-9A-Fa-f]{{8}})");
        if (!match.Success)
        {
            throw new InvalidOperationException($"Konnte Unique-ID nicht aus STM32_Programmer_CLI-Ausgabe lesen:\n{output}");
        }

        var words = new[]
        {
            Convert.ToUInt32(match.Groups[1].Value, 16),
            Convert.ToUInt32(match.Groups[2].Value, 16),
            Convert.ToUInt32(match.Groups[3].Value, 16),
        };
        var uid = string.Concat(match.Groups[1].Value, match.Groups[2].Value, match.Groups[3].Value).ToUpperInvariant();
        return new Stm32UidReadResult(uid, words);
    }

    public static Stm32HardwareIdentity BuildIdentity(Stm32UidReadResult uid)
    {
        var shortId = uid.Uid[^6..].ToLowerInvariant();
        return new Stm32HardwareIdentity(
            ChipUid: uid.Uid,
            ShortId: shortId,
            Hostname: $"factory-box-{shortId}",
            UsbNcmMac: ComputeUsbNcmMac(uid.Words),
            EthMac: ComputeEthMac(uid.Words));
    }

    public static string ToHex2(byte b) => b.ToString("X2");

    /// <summary>The BACnet device instance (Device object identifier, 0..4194302): FNV-1a over the
    /// 12 UID octets, modulo 4194303 (4194303 itself is the wildcard instance). Derived like the
    /// MAC addresses, so it is stable for a board and needs no entry of its own.</summary>
    public static uint ComputeBacnetInstance(uint[] words)
    {
        var hash = 2166136261u;
        foreach (var w in words)
        {
            for (var shift = 24; shift >= 0; shift -= 8)
            {
                hash ^= (byte)(w >> shift);
                hash *= 16777619u;
            }
        }
        return hash % 4194303u;
    }

    private static byte[] ComputeUsbNcmMac(uint[] words)
    {
        var (w0, w1, w2) = (words[0], words[1], words[2]);
        return [0x02, (byte)(w0 >> 24), (byte)w0, (byte)(w1 >> 24), (byte)w1, (byte)w2];
    }

    private static byte[] ComputeEthMac(uint[] words)
    {
        var (w0, w1, w2) = (words[0], words[1], words[2]);
        var folded = w0 ^ w1 ^ w2;
        return
        [
            0x02,
            (byte)(folded >> 24),
            (byte)(folded >> 16),
            (byte)(folded >> 8),
            (byte)folded,
            (byte)(((w0 >> 8) ^ (w1 >> 16) ^ (w2 >> 24)) & 0xff),
        ];
    }
}
