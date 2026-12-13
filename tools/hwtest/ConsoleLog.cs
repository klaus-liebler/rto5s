// SPDX-License-Identifier: EUPL-1.2
//
// The firmware's console as a list of lines that checks wait for: from the ST-LINK virtual COM
// port (the board) or from Renode's socket terminal (the emulator).
using System.IO.Ports;
using System.Net.Sockets;
using System.Text;

namespace Rto5s.HwTest;

public sealed class ConsoleLog : IDisposable
{
    readonly object gate = new();
    readonly List<string> lines = [];
    readonly StringBuilder partial = new();
    readonly bool echo;
    string? start_marker;   // lines before it (output of the image before) are dropped
    IDisposable? source;

    public ConsoleLog(bool echo) => this.echo = echo;

    /// Only lines from the first one that contains `marker` on count (the ST-LINK VCP may still
    /// deliver output of the image that ran before the flash).
    public void StartAt(string marker)
    {
        lock (gate)
        {
            start_marker = marker;
            lines.Clear();
            partial.Clear();
        }
    }

    public List<string> Lines { get { lock (gate) return [.. lines]; } }

    void Feed(string text)
    {
        lock (gate)
        {
            foreach (var ch in text)
            {
                if (ch == '\n')
                {
                    var line = partial.ToString().TrimEnd('\r');
                    partial.Clear();
                    if (start_marker != null)
                    {
                        if (!line.Contains(start_marker))
                            continue;
                        start_marker = null;
                    }
                    lines.Add(line);
                    if (echo)
                        Console.WriteLine($"    | {line}");
                    Monitor.PulseAll(gate);
                }
                else
                {
                    partial.Append(ch);
                }
            }
        }
    }

    /// The first line containing `text` (searched from the start), or null after `timeout`.
    public string? WaitFor(string text, TimeSpan timeout) => WaitFor(l => l.Contains(text), timeout);

    public string? WaitFor(Func<string, bool> match, TimeSpan timeout)
    {
        var deadline = DateTime.UtcNow + timeout;
        lock (gate)
        {
            for (; ; )
            {
                foreach (var l in lines)
                    if (match(l))
                        return l;
                var left = deadline - DateTime.UtcNow;
                if (left <= TimeSpan.Zero)
                    return null;
                Monitor.Wait(gate, left);
            }
        }
    }

    public int Count(Func<string, bool> match) { lock (gate) return lines.Count(match); }

    public void AttachSerial(string port, int baud = 115200)
    {
        var sp = new SerialPort(port, baud, Parity.None, 8, StopBits.One) { Encoding = Encoding.Latin1, ReadTimeout = 500 };
        sp.Open();
        sp.DiscardInBuffer();
        sp.DataReceived += (_, _) =>
        {
            try { Feed(sp.ReadExisting()); } catch (Exception) { /* port closed */ }
        };
        source = sp;
    }

    public void AttachSocket(TcpClient client)
    {
        source = client;
        var stream = client.GetStream();
        new Thread(() =>
        {
            var buffer = new byte[4096];
            try
            {
                int n;
                while ((n = stream.Read(buffer, 0, buffer.Length)) > 0)
                    Feed(Encoding.Latin1.GetString(buffer, 0, n));
            }
            catch (Exception) { /* emulator terminated */ }
        }) { IsBackground = true }.Start();
    }

    public void Dispose() => source?.Dispose();
}
