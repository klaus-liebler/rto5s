// SPDX-License-Identifier: EUPL-1.2
//
// Test results of one run: every check with its verdict, detail and duration, grouped in sections
// (one per firmware image), plus the facts the report names (board, firmware, PC).
using System.Diagnostics;

namespace Rto5s.HwTest;

public enum Verdict { Pass, Fail, Skip }

public sealed record Check(string Section, string Name, Verdict Verdict, string Detail, TimeSpan Duration);

public sealed class Section
{
    public required string Title { get; init; }
    public required string Description { get; init; }
    public string? Firmware { get; set; }        // ELF path
    public string? FirmwareSha256 { get; set; }
    public List<Check> Checks { get; } = [];
    public List<string> Console { get; } = [];   // the image's console, for the log
}

public sealed class Results
{
    readonly Stopwatch since_last = Stopwatch.StartNew();
    public DateTimeOffset Started { get; } = DateTimeOffset.Now;
    public DateTimeOffset Finished { get; set; }
    public List<Section> Sections { get; } = [];
    public SortedDictionary<string, string> Facts { get; } = new();
    public Section? Current { get; private set; }

    public Section Begin(string title, string description)
    {
        Current = new Section { Title = title, Description = description };
        Sections.Add(Current);
        Console.WriteLine();
        Console.WriteLine($"=== {title}");
        since_last.Restart();
        return Current;
    }

    /// Records a check; the duration is the time since the previous check (or the section's start).
    public bool Add(string name, bool ok, string detail = "") => Add(name, ok ? Verdict.Pass : Verdict.Fail, detail);

    public bool Add(string name, Verdict verdict, string detail = "")
    {
        var section = Current ?? throw new InvalidOperationException("no section");
        section.Checks.Add(new Check(section.Title, name, verdict, detail, since_last.Elapsed));
        since_last.Restart();
        var tag = verdict switch { Verdict.Pass => "PASS", Verdict.Fail => "FAIL", _ => "SKIP" };
        var color = verdict switch { Verdict.Pass => ConsoleColor.Green, Verdict.Fail => ConsoleColor.Red, _ => ConsoleColor.Yellow };
        var old = Console.ForegroundColor;
        Console.ForegroundColor = color;
        Console.Write($"[{tag}]");
        Console.ForegroundColor = old;
        Console.WriteLine($" {name}{(detail.Length > 0 ? " - " + detail : "")}");
        return verdict != Verdict.Fail;
    }

    public IEnumerable<Check> All => Sections.SelectMany(s => s.Checks);
    public int Passed => All.Count(c => c.Verdict == Verdict.Pass);
    public int Failed => All.Count(c => c.Verdict == Verdict.Fail);
    public int Skipped => All.Count(c => c.Verdict == Verdict.Skip);
    public bool Success => Failed == 0 && Passed > 0;
}
