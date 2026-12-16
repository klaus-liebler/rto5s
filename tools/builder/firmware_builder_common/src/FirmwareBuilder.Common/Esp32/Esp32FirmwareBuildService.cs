// SPDX-License-Identifier: MIT
namespace FirmwareBuilder.Common.Esp32;

// ESP32-Pendant zu CmakeFirmwareBuildService (STM32) -- ESP-IDFs eigenes Build-System (idf.py)
// braucht die mit export.bat gesetzte Umgebung; EspIdfEnvironment.Ensure() uebernimmt sie in diesen
// Prozess (einmalig, auch wenn BuildFirmware einzeln statt in einer Pipeline laeuft).
public static class Esp32FirmwareBuildService
{
    public static void Run(IBuildContextEsp32 ctx)
    {
        EspIdfEnvironment.Ensure();
        ProcessRunner.RunInheritShellCommand("idf.py build", ctx.IdfProjectDir);
        Console.WriteLine("Firmware gebaut.");
    }
}
