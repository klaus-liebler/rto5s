// SPDX-License-Identifier: MIT
namespace FirmwareBuilder.Common.Esp32;

// Analog zu Stm32BoardProvisioningService.ReadHardwareIds: liest die echte Board-Identitaet vom
// angeschlossenen Geraet (hier: esptool), legt/aktualisiert den Board-Record im Archiv (s.
// BoardStateStore.EnsureBoard) und gibt eine einheitliche Konsolen-Ausgabe. Nimmt IBuildContextEsp32
// direkt entgegen (RootDir/BoardsDir sind bereits Teil des Kontexts, unabhaengig davon, dass die
// Board-Identitaet selbst hier erst ermittelt wird). createDefaultRecord/onBoardArchiveReady bleiben
// explizite Parameter, da sie projektspezifisches Verhalten sind, keine Kontext-Werte.
public static class Esp32BoardProvisioningService
{
    public static void PrepareContextWithRealHardware(
        IBuildContextEsp32 ctx,
        // Projektspezifische Default-Werte fuer ein NEU angelegtes Board (mac wird hier
        // hineingereicht, da BoardStateStore.EnsureBoard nur den Zeitstempel kennt).
        Func<long, BoardRecord> createDefaultRecord,
        string fileName = "board_info.json",
        // Hook fuer projektspezifisches Nachverhalten (z.B. sensacts Repo-Root-Cache-Kopie), NACHDEM
        // der Board-Record im Archiv steht.
        Action<string>? onBoardArchiveReady = null)
    {
        var hw = EspToolService.ReadHardwareIds(ctx.RootDir);
        Console.WriteLine("      Chip type: " + hw.ChipType);
        Console.WriteLine("            MAC: " + BoardPaths.Mac6Char(hw.Mac) + " (decimal: " + hw.Mac + ")");
        Console.WriteLine("       Features: " + hw.Features);
        Console.WriteLine("          Flash: " + (hw.FlashSizeMiB is { } f ? $"{f} MiB" : "unbekannt"));
        Console.WriteLine("          PSRAM: " + (hw.Psram ?? "nicht ableitbar -- psram in board_info.json von Hand eintragen"));
        Console.WriteLine("Flash-Encryption-Key vorhanden: " + (hw.HasFlashEncryptionKey ? "yes" : "no"));

        var boardId = ChipIdEsp32.FromEsp32Mac48(hw.Mac).ToBoardUid();
        var boardDir = BoardArchiveContext.BoardArchiveDir(ctx.BoardStorage, boardId);
        var wasKnown = Directory.Exists(boardDir);
        var recordPath = Path.Combine(boardDir, fileName);

        var record = BoardStateStore.EnsureBoard(recordPath, updateLastConnected: true, _ => createDefaultRecord(hw.Mac));
        BoardStateStore.Save(recordPath, MergeHardwareInfo(record, hw, recordPath));
        onBoardArchiveReady?.Invoke(recordPath);

        Console.WriteLine(wasKnown ? "Board bekannt -- Zeitstempel aktualisiert." : "NEUES Board -- Eintrag mit Default-Werten angelegt.");
        Console.WriteLine($"Board-Verzeichnis: {boardDir}");
    }

    // Chip, Flash-Groesse und PSRAM wie gelesen in den Board-Record. Was esptool liest, gilt; weicht
    // ein eingetragener Wert (z.B. ein Handeintrag) davon ab, wird er mit deutlicher Warnung ersetzt.
    // Was esptool nicht sicher liefert, bleibt wie eingetragen.
    private static BoardRecord MergeHardwareInfo(BoardRecord record, Esp32HardwareIds hw, string recordPath)
    {
        static T? Merge<T>(string field, T? stored, T? measured, string recordPath)
        {
            if (measured is null) return stored;
            if (stored is not null && !EqualityComparer<T>.Default.Equals(stored, measured))
            {
                Console.WriteLine($"ACHTUNG {recordPath}: {field} war als \"{stored}\" eingetragen, esptool liest \"{measured}\" -- uebernommen.");
            }
            return measured;
        }

        return record with
        {
            McuType = Merge("mcuType", record.McuType, hw.ChipType, recordPath),
            FlashSizeMiB = Merge("flashSizeMiB", record.FlashSizeMiB, hw.FlashSizeMiB, recordPath),
            Psram = Merge("psram", record.Psram, hw.Psram, recordPath),
            ChipFeatures = hw.Features,
            HardwareInfoSource = $"esptool {DateTimeOffset.Now:yyyy-MM-dd}",
        };
    }
}
