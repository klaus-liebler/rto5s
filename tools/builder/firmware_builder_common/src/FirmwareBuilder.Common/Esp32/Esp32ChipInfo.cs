// SPDX-License-Identifier: MIT
using System.Text.RegularExpressions;

namespace FirmwareBuilder.Common.Esp32;

// Hardware-Eigenschaften eines ESP32-Boards, wie sie im Board-Record stehen (McuType, FlashSizeMiB,
// Psram) und vom Firmware-Build gebraucht werden.
public static class Esp32ChipInfo
{
    public const string PsramNone = "none";
    public const string PsramQuad = "quad";
    public const string PsramOctal = "octal";
    public static readonly string[] PsramModes = [PsramNone, PsramQuad, PsramOctal];

    // Leitet die PSRAM-Anbindung aus der "Features:"-Zeile von esptool ab (eFuse-Angaben des Chips).
    // null, wenn sie sich daraus nicht sicher ergibt -- dann muss sie von Hand eingetragen werden.
    //  - ESP32-S3: PSRAM steckt immer im Chipgehaeuse (ESP32-S3R2/R8/R16V, auch in den WROOM-/MINI-
    //    Modulen). 2/4 MB sind Quad-, 8/16 MB Octal-PSRAM; ohne "Embedded PSRAM" hat er keins.
    //  - ESP32-S2 und ESP32 mit eingebautem PSRAM: Quad. Ohne Angabe ist externes PSRAM (z.B. WROVER)
    //    moeglich, das die eFuses nicht verraten -> null.
    //  - ESP32-C2/C3/C6/H2 haben keinen PSRAM-Controller.
    public static string? DerivePsram(string chipType, string features)
    {
        var chip = chipType.ToUpperInvariant();
        if (chip is "ESP32-C2" or "ESP32-C3" or "ESP32-C6" or "ESP32-H2")
        {
            return PsramNone;
        }
        if (features.Contains("Unknown Embedded PSRAM", StringComparison.OrdinalIgnoreCase))
        {
            return null;
        }

        var m = Regex.Match(features, @"Embedded PSRAM (\d+)MB");
        return chip switch
        {
            "ESP32-S3" when !m.Success => PsramNone,
            "ESP32-S3" => int.Parse(m.Groups[1].Value) switch
            {
                2 or 4 => PsramQuad,
                8 or 16 => PsramOctal,
                _ => null,
            },
            "ESP32-S2" or "ESP32" => m.Success ? PsramQuad : null,
            _ => null,
        };
    }

    // ESP-IDF-Target zum Chipnamen von esptool: "ESP32-S3" -> "esp32s3".
    public static string IdfTarget(string chipType) => chipType.Replace("-", "").ToLowerInvariant();
}
