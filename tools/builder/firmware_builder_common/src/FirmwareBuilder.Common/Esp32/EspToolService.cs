// SPDX-License-Identifier: MIT
using System.Text.Json;
using System.Text.RegularExpressions;

namespace FirmwareBuilder.Common.Esp32;

// ChipType wie esptool ihn nennt ("ESP32-S3"), Features die rohe "Features:"-Zeile, FlashSizeMiB
// die von esptool erkannte Flash-Groesse (null bei "Unknown"), Psram die daraus abgeleitete
// Anbindung (s. Esp32ChipInfo.DerivePsram; null = nicht sicher ableitbar).
public sealed record Esp32HardwareIds(string ChipType, long Mac, bool HasFlashEncryptionKey, string Features, int? FlashSizeMiB, string? Psram);

public static class EspToolService
{
    private const int UserEmpty = 0;
    private const int XtsAes256Key1 = 2;
    private const int XtsAes256Key2 = 3;
    private const int XtsAes128Key = 4;

    public static Esp32HardwareIds ReadHardwareIds(string workingDirectory)
    {
        EspIdfEnvironment.Ensure();
        var (chipType, mac, port, features, flashSizeMiB) = ReadChipInfo(workingDirectory);
        var hasEncryptionKey = ReadFlashEncryptionKeyPresence(port, workingDirectory);
        return new Esp32HardwareIds(chipType, mac, hasEncryptionKey, features, flashSizeMiB, Esp32ChipInfo.DerivePsram(chipType, features));
    }

    // esptool nutzt ohne "--baud" eine konservative Standardrate. 921600 ist die ueblich empfohlene
    // "schnelle" Baudrate (s. idf.py-Standardvorgabe -b 921600) und wird von der USB/UART-Bruecke
    // jedes esp32s3-Boards hier unterstuetzt -- deutlich kuerzere Flash-Zeiten ohne Zusatzrisiko.
    private const string FastBaudRate = "921600";
    private const string SafeBaudRate = "115200";

    public static void WriteFlash(IReadOnlyList<(string Offset, string File)> sections, string workingDirectory)
    {
        List<string> args = ["--baud", FastBaudRate, "write-flash", "--flash-size", "keep"];
        foreach (var (offset, file) in sections)
        {
            args.Add(offset);
            args.Add(file);
        }

        EspIdfEnvironment.Ensure();
        try
        {
            ProcessRunner.RunInherit("esptool", args, workingDirectory);
        }
        catch (ProcessException) when (args[1] == FastBaudRate)
        {
            // manche USB-Seriell-Wandler schaffen 921600 nicht zuverlaessig ("Corrupt data"): langsam wiederholen
            Console.WriteLine($"Flashen mit {FastBaudRate} Baud fehlgeschlagen -- neuer Versuch mit {SafeBaudRate} Baud.");
            args[1] = SafeBaudRate;
            ProcessRunner.RunInherit("esptool", args, workingDirectory);
        }
    }

    public static void EraseRegion(string offset, long size, string workingDirectory)
    {
        EspIdfEnvironment.Ensure();
        ProcessRunner.RunInherit("esptool", ["--baud", FastBaudRate, "erase-region", offset, $"0x{size:X}"], workingDirectory);
    }

    // "esptool flash-id" statt "read-mac": gibt beim Verbinden ebenso Chip, Features und MAC aus und
    // liest zusaetzlich die Flash-Groesse ("Detected flash size: 8MB").
    private static (string ChipType, long Mac, string Port, string Features, int? FlashSizeMiB) ReadChipInfo(string workingDirectory)
    {
        var output = ProcessRunner.Run("esptool", ["flash-id"], workingDirectory);
        var featuresMatch = Regex.Match(output, @"Features:[ \t]*([^\r\n]*)");
        var flashMatch = Regex.Match(output, @"Detected flash size:\s*(\d+)MB");
        var chipMatch = Regex.Match(output, @"Chip type:\s*(\S+)");
        var macMatch = Regex.Match(output, @"MAC:\s*([0-9a-fA-F:]{17})");
        var portMatch = Regex.Match(output, @"Serial port (\S+):");

        if (!chipMatch.Success || !macMatch.Success || !portMatch.Success)
        {
            throw new InvalidOperationException($"\"esptool flash-id\" lieferte kein auswertbares Ergebnis:\n{output}");
        }

        var macBytes = macMatch.Groups[1].Value.Split(':').Select(h => Convert.ToByte(h, 16)).ToArray();
        long mac = 0;
        foreach (var b in macBytes)
        {
            mac = (mac << 8) | b;
        }

        return (chipMatch.Groups[1].Value, mac, portMatch.Groups[1].Value,
            featuresMatch.Success ? featuresMatch.Groups[1].Value.Trim() : "",
            flashMatch.Success ? int.Parse(flashMatch.Groups[1].Value) : null);
    }

    private static bool ReadFlashEncryptionKeyPresence(string port, string workingDirectory)
    {
        var output = ProcessRunner.Run("espefuse", ["--port", port, "summary", "--format", "json"], workingDirectory);
        var jsonStart = output.IndexOf('{');
        if (jsonStart < 0)
        {
            throw new InvalidOperationException($"\"espefuse summary --format json\" lieferte kein auswertbares JSON:\n{output}");
        }

        using var doc = JsonDocument.Parse(output[jsonStart..]);
        var root = doc.RootElement;

        if (!root.TryGetProperty("SPI_BOOT_CRYPT_CNT", out _) || !root.TryGetProperty("KEY_PURPOSE_0", out _))
        {
            return false;
        }

        var purpose0 = ReadRawValue(root, "KEY_PURPOSE_0");
        var purpose1 = ReadRawValue(root, "KEY_PURPOSE_1");
        var spiBootCryptCnt = ReadRawValue(root, "SPI_BOOT_CRYPT_CNT");
        var hasOddBitCount = spiBootCryptCnt is 0b1 or 0b11 or 0b111;

        if (purpose0 == XtsAes256Key1 && purpose1 == XtsAes256Key2)
        {
            if (!hasOddBitCount)
            {
                throw new InvalidOperationException(
                    $"Encryption Key ist XTS_AES_256, aber SPI_BOOT_CRYPT_CNT hat keine ungerade Anzahl gesetzter Bits, sondern 0b{Convert.ToString(spiBootCryptCnt, 2)}.");
            }
            return true;
        }

        if (purpose0 == XtsAes128Key && purpose1 == UserEmpty)
        {
            if (!hasOddBitCount)
            {
                throw new InvalidOperationException(
                    $"Encryption Key ist XTS_AES_128, aber SPI_BOOT_CRYPT_CNT hat keine ungerade Anzahl gesetzter Bits, sondern 0b{Convert.ToString(spiBootCryptCnt, 2)}.");
            }
            return true;
        }

        if (purpose0 != UserEmpty || purpose1 != UserEmpty)
        {
            throw new InvalidOperationException("Unerwartete Key-Purposes in KEY_PURPOSE_0/KEY_PURPOSE_1.");
        }

        return false;
    }

    private static int ReadRawValue(JsonElement root, string fieldName)
    {
        var raw = root.GetProperty(fieldName).GetProperty("raw_value").GetString()!;
        if (raw.StartsWith("0x", StringComparison.OrdinalIgnoreCase))
        {
            raw = raw[2..];
        }

        return Convert.ToInt32(raw, 16);
    }
}
