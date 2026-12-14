// SPDX-License-Identifier: MIT
namespace FirmwareBuilder.Common.Esp32;

// Die ESP-IDF-Werkzeuge (esptool, idf.py, das Python der IDF) stehen nur in einer Konsole bereit, in der
// vorher export.bat lief. Statt das dem Benutzer zu ueberlassen: fehlt esptool im PATH, fuehrt Ensure()
// export.bat einmal aus und uebernimmt die damit gesetzten Umgebungsvariablen in diesen Prozess --
// alle danach gestarteten Werkzeuge (auch idf.py ueber Esp32FirmwareBuildService) laufen dann in der
// richtigen Umgebung. Ein in der Konsole schon aktiviertes ESP-IDF bleibt unberuehrt.
public static class EspIdfEnvironment
{
    private static bool ensured;
    private static readonly object gate = new();

    public static void Ensure()
    {
        lock (gate)
        {
            if (ensured) return;
            // Aus Git Bash/MSYS2 gestartet erbt der Prozess MSYSTEM (MSYS setzt es auch fuer Windows-
            // Programme, "env -u" hilft nicht). export.bat bricht dann sofort ab ("This .bat file is for
            // Windows CMD.EXE shell only."), und auch idf.py lehnt MSYS-Umgebungen ab -- daher fuer
            // diesen Prozess und alle Kindprozesse entfernen.
            if (!string.IsNullOrEmpty(Environment.GetEnvironmentVariable("MSYSTEM")))
            {
                Console.WriteLine("MSYSTEM ist gesetzt (Start aus Git Bash/MSYS2) -- wird fuer ESP-IDF entfernt.");
                Environment.SetEnvironmentVariable("MSYSTEM", null);
            }
            // Ein global (pip) installiertes esptool heisst noch nicht, dass die IDF aktiv ist: erst
            // idf.py im PATH (setzt export.bat) zeigt das.
            if (IdfActive())
            {
                ensured = true;
                return;
            }
            var idf = Environment.GetEnvironmentVariable("IDF_PATH");
            if (string.IsNullOrEmpty(idf))
            {
                throw new InvalidOperationException("esptool nicht gefunden und IDF_PATH nicht gesetzt -- ESP-IDF installieren und IDF_PATH auf die Installationswurzel setzen (enthaelt export.bat).");
            }
            var exportBat = Path.Combine(idf, "export.bat");
            if (!File.Exists(exportBat))
            {
                throw new InvalidOperationException($"IDF_PATH zeigt auf \"{idf}\", dort gibt es aber keine export.bat.");
            }
            Console.WriteLine($"ESP-IDF-Umgebung nicht aktiv -- fuehre {exportBat} aus ...");
            // export.bat schreibt Hinweise auf stdout; die verwerfen, danach die Umgebung mit "set" ausgeben
            var output = RunCmdRaw($"/d /c \"call \"{exportBat}\" >nul 2>&1 && set\"", idf);
            int n = 0;
            foreach (var line in output.Split('\n'))
            {
                var l = line.TrimEnd('\r');
                int eq = l.IndexOf('=');
                if (eq <= 0) continue;
                var key = l[..eq];
                var value = l[(eq + 1)..];
                if (Environment.GetEnvironmentVariable(key) == value) continue;
                Environment.SetEnvironmentVariable(key, value);
                n++;
            }
            if (!IdfActive())
            {
                throw new InvalidOperationException($"Nach {exportBat} sind idf.py/esptool immer noch nicht im PATH -- ESP-IDF-Werkzeuge mit install.bat installieren.");
            }
            Console.WriteLine($"ESP-IDF-Umgebung uebernommen ({n} Variablen).");
            ensured = true;
        }
    }

    // cmd.exe wertet Anfuehrungszeichen nach eigenen Regeln aus; ProcessRunner (ArgumentList) maskiert
    // innere Anfuehrungszeichen als \" -- das versteht cmd nicht, export.bat liefe dann gar nicht. Daher
    // die Kommandozeile hier unveraendert uebergeben.
    private static string RunCmdRaw(string arguments, string workingDirectory)
    {
        var psi = new System.Diagnostics.ProcessStartInfo("cmd.exe", arguments)
        {
            WorkingDirectory = workingDirectory,
            RedirectStandardOutput = true,
            RedirectStandardError = true,
            UseShellExecute = false,
        };
        using var process = System.Diagnostics.Process.Start(psi)!;
        var stdoutTask = process.StandardOutput.ReadToEndAsync();
        var stderrTask = process.StandardError.ReadToEndAsync();
        Task.WaitAll(stdoutTask, stderrTask);
        process.WaitForExit();
        if (process.ExitCode != 0)
        {
            throw new InvalidOperationException($"cmd.exe {arguments} beendet mit Exit-Code {process.ExitCode}.\n{stderrTask.Result}{stdoutTask.Result}");
        }
        return stdoutTask.Result;
    }

    private static bool IdfActive() => OnPath("idf.py") && (OnPath("esptool.exe") || OnPath("esptool"));

    private static bool OnPath(string file)
    {
        var path = Environment.GetEnvironmentVariable("PATH") ?? "";
        foreach (var dir in path.Split(Path.PathSeparator, StringSplitOptions.RemoveEmptyEntries))
        {
            try
            {
                if (File.Exists(Path.Combine(dir.Trim('"'), file))) return true;
            }
            catch (ArgumentException)
            {
                // ungueltiger Eintrag im PATH
            }
        }
        return false;
    }
}
