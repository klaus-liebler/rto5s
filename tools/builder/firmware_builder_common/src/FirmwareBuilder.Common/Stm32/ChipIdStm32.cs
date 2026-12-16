// SPDX-License-Identifier: MIT
namespace FirmwareBuilder.Common.Stm32;

// STM32-seitige Umrechnung zwischen der 96-Bit-Unique-ID und dem chip-neutralen ChipId-
// Speicherformat (s. ChipId-Klassenkommentar). Ersetzt die vormals auf ChipId selbst liegenden
// FromStm32Words/ToStm32Words-Member. FromChipUidHex ergaenzt die bisher in Stm32BuildContext von
// Hand wiederholte "24-Hex-Zeichen -> 3x uint32"-Umrechnung (s. Stm32UidReadResult.Words).
public static class ChipIdStm32
{
    public static ChipId FromStm32Words(uint[] words) => new(words[0], words[1], words[2], 0);

    public static uint[] ToStm32Words(this ChipId id) => [id.Word0, id.Word1, id.Word2];

    public static ChipId FromChipUidHex(string hex24) => FromStm32Words([
        Convert.ToUInt32(hex24[..8], 16),
        Convert.ToUInt32(hex24[8..16], 16),
        Convert.ToUInt32(hex24[16..24], 16),
    ]);

    // The six hex digits of hostname and board ID ("factory-box-092c4d"): wafer number, X and Y of the
    // die on the wafer, one byte each. The UID (RM0433 61.1, RM0481) is W0 = X and Y coordinates
    // (16 bit each), W1[7:0] = wafer number, W1[31:8] and W2 = lot number in ASCII. The last six hex
    // digits (ESP32's rule, its MAC ends in the device-specific part) are lot number here, the same for
    // every chip of a lot. ST guarantees only the whole 96 bits to be unique; wafer + X + Y tell the
    // chips of one lot apart (fewer than 256 dies per axis), chips of different lots may share them,
    // so the builder refuses a short ID another archived board has (Stm32BoardProvisioningService).
    public static string ShortId(this ChipId id) =>
        $"{id.Word1 & 0xff:x2}{(id.Word0 >> 16) & 0xff:x2}{id.Word0 & 0xff:x2}";

    public static string ShortIdOfChipUidHex(string hex24) => FromChipUidHex(hex24).ShortId();

    // Board archive directory and cache key: {ShortId}_{full UID in hex}.
    public static string ToBoardUid(this ChipId id) =>
        $"{id.ShortId()}_{string.Concat(id.ToStm32Words().Select(w => w.ToString("x8")))}";
}
