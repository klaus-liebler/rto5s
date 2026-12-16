// SPDX-License-Identifier: MIT
using System.Text.RegularExpressions;

namespace FirmwareBuilder.Common.Stm32;

/// A chip in the STM32 ROM bootloader's USB DFU mode (BOOT0 high at reset), as STM32_Programmer_CLI
/// lists it ("-l usb").
public sealed record Stm32DfuListEntry(string Port, string? SerialNumber, int? DeviceId);

/// What the connection told: the Device ID (DBGMCU_IDCODE.DEV_ID, the same value as over SWD), the
/// bootloader's USB serial number and, when the bootloader lets it be read, the 96-bit unique ID.
public sealed record Stm32DfuDevice(string Port, int DeviceId, string? SerialNumber, Stm32UidReadResult? Uid);

// Flashing without a debug probe: the ROM bootloader of every supported chip has USB DFU (STM32H563:
// USB on PA11/PA12, STM32H743: USB OTG FS on PA11/PA12). It goes through STM32_Programmer_CLI
// (port=USB1, ...) like the ST-LINK path, so the same tool, output parsing and Device ID table
// serve both; on Windows the CLI needs ST's DFU driver (STM32CubeProgrammer\Drivers\DFU_Driver\
// STM32Bootloader.bat), not WinUSB from Zadig.
public static class Stm32DfuService
{
    public static string[] Connect(string port) => ["-c", $"port={port}"];

    /// The chips in DFU mode. `-l usb` prints one block per device, each starting at "Device Index".
    public static List<Stm32DfuListEntry> ParseList(string output)
    {
        var entries = new List<Stm32DfuListEntry>();
        var blocks = Regex.Split(output, @"(?=Device Index\s*:)").Where(b => b.StartsWith("Device Index", StringComparison.Ordinal));
        foreach (var block in blocks)
        {
            var port = Regex.Match(block, @"Device Index\s*:\s*(\S+)").Groups[1].Value;
            entries.Add(new Stm32DfuListEntry(port, ParseSerialNumber(block), TryParseDeviceId(block)));
        }
        return entries;
    }

    /// The bootloader's USB serial number ("SN : ..." on connecting, "Serial number : ..." in the list).
    public static string? ParseSerialNumber(string output)
    {
        var match = Regex.Match(output, @"(?:^|\n)\s*(?:SN|Serial number)\s*:\s*(\S+)");
        return match.Success ? match.Groups[1].Value : null;
    }

    private static int? TryParseDeviceId(string output)
    {
        var match = Regex.Match(output, @"Device ID\s*:\s*0x([0-9A-Fa-f]+)");
        return match.Success ? Convert.ToInt32(match.Groups[1].Value, 16) : null;
    }

    /// The port to use: the one asked for (--dfu-port), else the only chip in DFU mode.
    public static string SelectPort(IReadOnlyList<Stm32DfuListEntry> devices, string? requestedPort)
    {
        if (requestedPort is not null)
        {
            return requestedPort;
        }
        return devices.Count switch
        {
            0 => throw new InvalidOperationException(
                "Kein STM32 im DFU-Modus gefunden. BOOT0 auf High (Taster/Jumper), dann Reset bzw. Strom aus/an, USB-Kabel am " +
                "Geraete-USB (nicht am ST-LINK). Unter Windows braucht STM32_Programmer_CLI ST's DFU-Treiber: " +
                "STM32CubeProgrammer\\Drivers\\DFU_Driver\\STM32Bootloader.bat als Administrator ausfuehren (ein mit Zadig " +
                "installierter WinUSB-Treiber verdeckt das Geraet fuer die CLI)."),
            1 => devices[0].Port,
            _ => throw new InvalidOperationException(
                "Mehrere STM32 im DFU-Modus: " + string.Join(", ", devices.Select(d => $"{d.Port} (SN {d.SerialNumber})")) +
                " -- mit --dfu-port <USBn> einen waehlen."),
        };
    }

    public static Stm32DfuDevice Identify(IStm32ProgrammerOptions options, string? requestedPort, string workingDirectory)
    {
        var cli = options.ResolveStm32ProgrammerCli();
        var port = SelectPort(ParseList(Run(cli, ["-l", "usb"], workingDirectory)), requestedPort);
        var connected = Run(cli, Connect(port), workingDirectory);
        var deviceId = Stm32HardwareIdentityService.ParseDeviceId(connected);
        var serial = ParseSerialNumber(connected);
        Console.WriteLine($"DFU: {port}, Device ID 0x{deviceId:X3} ({Stm32HardwareIdentityService.McuTypeName(deviceId)}), USB-Seriennummer {serial ?? "?"}");

        // The unique ID by a DfuSe upload; the bootloader may refuse addresses outside its memory
        // map, then the board is found by its DFU serial number in the board archive instead.
        Stm32UidReadResult? uid = null;
        if (Stm32HardwareIdentityService.TryGetUidAddress(deviceId, out var uidAddress))
        {
            try
            {
                uid = Stm32HardwareIdentityService.ParseUniqueId(
                    Run(cli, [.. Connect(port), "-r32", uidAddress, "12"], workingDirectory), uidAddress);
                Console.WriteLine($"DFU: Unique-ID {uid.Uid} (gelesen bei {uidAddress})");
            }
            catch (Exception ex) when (ex is ProcessException { ExitCode: not -1 } or InvalidOperationException)
            {
                Console.WriteLine($"DFU: der Bootloader gibt die Unique-ID bei {uidAddress} nicht heraus ({FirstLine(ex.Message)}).");
            }
        }
        return new Stm32DfuDevice(port, deviceId, serial, uid);
    }

    /// Writes and verifies the ELF over DFU, then leaves the bootloader into the application. BOOT0
    /// may still be high: the jump starts the firmware without a reset, the next reset with BOOT0
    /// high lands in the bootloader again.
    public static void FlashElfAndStart(IStm32ProgrammerOptions options, string port, string elfPath, string workingDirectory,
                                        string startAddress = "0x08000000")
    {
        var cli = options.ResolveStm32ProgrammerCli();
        ProcessRunner.RunInherit(cli, [.. Connect(port), "-w", elfPath, "-v"], workingDirectory);
        try
        {
            ProcessRunner.RunInherit(cli, [.. Connect(port), "-g", startAddress], workingDirectory);
        }
        catch (ProcessException)
        {
            Console.WriteLine("Hinweis: der Sprung in die Firmware wurde nicht bestaetigt -- BOOT0 auf Low und Reset startet sie.");
        }
    }

    private static string Run(string cli, string[] args, string workingDirectory)
    {
        try
        {
            return ProcessRunner.Run(cli, args, workingDirectory);
        }
        catch (ProcessException ex) when (ex.ExitCode == -1)
        {
            throw new InvalidOperationException(
                $"STM32_Programmer_CLI.exe nicht gefunden unter:\n  {cli}\n" +
                "Pruefe die STM32CubeProgrammer-Installation bzw. die Umgebungsvariable STM32_PRG_PATH.", ex);
        }
    }

    private static string FirstLine(string text) =>
        text.Split('\n', StringSplitOptions.RemoveEmptyEntries | StringSplitOptions.TrimEntries).FirstOrDefault() ?? text;
}
