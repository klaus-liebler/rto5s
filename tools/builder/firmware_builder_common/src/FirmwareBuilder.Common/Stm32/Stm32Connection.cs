// SPDX-License-Identifier: MIT
namespace FirmwareBuilder.Common.Stm32;

// How STM32_Programmer_CLI connects to the board: first while the firmware runs (no reset of a
// working board), then under hardware reset. A running firmware can keep the debugger out: on the
// STM32H7 the core waiting in WFI without DBGMCU_CR.DBGSLEEP_D1 ("Unable to get core ID"), on any
// chip a firmware that reuses the SWD pins. Under reset the debugger takes the core before the
// firmware starts; that needs NRST on the ST-LINK connector.
public static class Stm32Connection
{
    public static readonly string[] Normal = ["-c", "port=SWD"];
    public static readonly string[] UnderReset = ["-c", "port=SWD", "mode=UR", "reset=HWrst"];

    /// Runs `run` with the normal connection, on a failed connection once more under reset.
    /// `explain` turns the final failure into the exception thrown (default: the ProcessException).
    public static T WithFallback<T>(Func<string[], T> run, Func<ProcessException, Exception>? explain = null)
    {
        try
        {
            try
            {
                return run(Normal);
            }
            catch (ProcessException ex) when (ex.ExitCode != -1)  // -1: the CLI itself is missing
            {
                Console.WriteLine("Keine Verbindung zum laufenden Board -- neuer Versuch unter Reset (mode=UR, NRST).");
                return run(UnderReset);
            }
        }
        catch (ProcessException ex) when (explain is not null)
        {
            throw explain(ex);
        }
    }

    public static void WithFallback(Action<string[]> run) => WithFallback<bool>(connect =>
    {
        run(connect);
        return true;
    });
}
