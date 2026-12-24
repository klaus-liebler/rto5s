// SPDX-License-Identifier: MIT
//
// Where a firmware image runs: the FCU over the ST-LINK (STM32CubeProgrammer's CLI writes,
// verifies and resets; the console is the ST-LINK's virtual COM port), or Renode (the board model
// fcu_rev3, for developing the runner without a board).
using System.Diagnostics;
using System.Net;
using System.Net.Sockets;

namespace Rto5s.HwTest;

public interface ITarget : IDisposable
{
    bool IsEmulator { get; }
    /// Runs `elf` and returns its console from the line containing `banner` on.
    ConsoleLog Start(string elf, string platform, string banner);
    void Stop();
}

public sealed class BoardTarget(Options options) : ITarget
{
    ConsoleLog? console;
    public bool IsEmulator => false;

    public ConsoleLog Start(string elf, string platform, string banner)
    {
        Stop();
        console = new ConsoleLog(options.Verbose);
        console.AttachSerial(options.ConsolePort!);   // open (and drained) before the reset
        console.StartAt(banner);
        var args = new List<string> { "-c", "port=SWD", "mode=UR" };
        if (options.StlinkSerial != null)
            args[1] = $"port=SWD sn={options.StlinkSerial}";
        args.AddRange(["-w", elf, "-v", "-rst"]);
        var (code, output) = Tools.Run(options.Programmer, args, TimeSpan.FromMinutes(3));
        if (code != 0)
            throw new InvalidOperationException($"flashing {Path.GetFileName(elf)} failed:\n{Tools.Tail(output, 1500)}");
        return console;
    }

    public void Stop()
    {
        console?.Dispose();
        console = null;
    }

    public void Dispose() => Stop();
}

public sealed class RenodeTarget(Options options) : ITarget
{
    Process? renode;
    ConsoleLog? console;
    public bool IsEmulator => true;

    /// platform: the Renode script in emulation/renode (fcu_rev3.resc, fcu_rev3-net.resc, stm32h743.resc).
    public ConsoleLog Start(string elf, string platform, string banner)
    {
        Stop();
        var listener = new TcpListener(IPAddress.Loopback, 0);
        listener.Start();
        var port = ((IPEndPoint)listener.LocalEndpoint).Port;
        listener.Stop();
        var resc = Path.Combine(options.Root, "emulation", "renode", platform).Replace('\\', '/');
        var commands = string.Join("; ",
            $"$bin=@{elf.Replace('\\', '/')}", $"include @{resc}",
            $"emulation CreateServerSocketTerminal {port} \"console\" false",
            "connector Connect sysbus.usart3 console", "start");
        var renodeHome = Path.Combine(Path.GetTempPath(), "rto5s-hwtest-renode");
        Directory.CreateDirectory(Path.Combine(renodeHome, "AppData", "Roaming"));
        renode = Process.Start(new ProcessStartInfo(options.RenodeExe, ["--disable-gui", "--plain", "--port", "-1", "-e", commands])
        {
            UseShellExecute = false, RedirectStandardOutput = true, RedirectStandardError = true,
            // a user profile of its own: instances that start together collide in the command history
            // (emulation/renode_process.py)
            Environment = { ["USERPROFILE"] = renodeHome },
        }) ?? throw new InvalidOperationException("Renode did not start");
        renode.OutputDataReceived += (_, _) => { };
        renode.ErrorDataReceived += (_, _) => { };
        renode.BeginOutputReadLine();
        renode.BeginErrorReadLine();
        var deadline = DateTime.UtcNow.AddSeconds(60);
        for (; ; )
        {
            try
            {
                var client = new TcpClient();
                client.Connect(IPAddress.Loopback, port);
                console = new ConsoleLog(options.Verbose);
                console.StartAt(banner);
                console.AttachSocket(client);
                return console;
            }
            catch (SocketException)
            {
                if (renode.HasExited || DateTime.UtcNow > deadline)
                    throw new InvalidOperationException("Renode did not start");
                Thread.Sleep(200);
            }
        }
    }

    public void Stop()
    {
        console?.Dispose();
        console = null;
        if (renode != null && !renode.HasExited)
        {
            renode.Kill(true);
            renode.WaitForExit(10_000);
        }
        renode = null;
    }

    public void Dispose() => Stop();
}

public static class Tools
{
    public static (int code, string output) Run(string exe, IEnumerable<string> args, TimeSpan timeout, string? cwd = null)
    {
        var psi = new ProcessStartInfo(exe, args)
        {
            UseShellExecute = false, RedirectStandardOutput = true, RedirectStandardError = true,
            WorkingDirectory = cwd ?? Environment.CurrentDirectory,
        };
        using var p = Process.Start(psi) ?? throw new InvalidOperationException($"{exe} did not start");
        var stdout = p.StandardOutput.ReadToEndAsync();
        var stderr = p.StandardError.ReadToEndAsync();
        if (!p.WaitForExit(timeout))
        {
            p.Kill(true);
            return (-1, "timeout\n" + stdout.Result + stderr.Result);
        }
        return (p.ExitCode, stdout.Result + stderr.Result);
    }

    public static string Tail(string s, int n) => s.Length <= n ? s : s[^n..];

    public static string Sha256(string file) =>
        Convert.ToHexStringLower(System.Security.Cryptography.SHA256.HashData(File.ReadAllBytes(file)));
}
