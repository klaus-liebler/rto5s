// SPDX-License-Identifier: EUPL-1.2
//
// The test report: a PDF (PDFsharp/MigraDoc, MIT licensed) written only after a run in which every
// check passed, and a plain-text log written after every run (also the failed ones) with the
// firmware consoles.
using MigraDoc.DocumentObjectModel;
using MigraDoc.DocumentObjectModel.Tables;
using MigraDoc.Rendering;
using PdfSharp.Fonts;
using MdSection = MigraDoc.DocumentObjectModel.Section;

namespace Rto5s.HwTest;

public static class Report
{
    public static void WriteLog(Results r, string path)
    {
        using var w = new StreamWriter(path);
        w.WriteLine($"rto5s hardware end-to-end test, {r.Started:yyyy-MM-dd HH:mm:ss zzz} - {r.Finished:HH:mm:ss}");
        foreach (var (k, v) in r.Facts)
            w.WriteLine($"{k}: {v}");
        foreach (var s in r.Sections)
        {
            w.WriteLine();
            w.WriteLine($"=== {s.Title}");
            if (s.Firmware != null)
                w.WriteLine($"firmware {s.Firmware} sha256 {s.FirmwareSha256}");
            foreach (var c in s.Checks)
                w.WriteLine($"[{c.Verdict.ToString().ToUpperInvariant()}] {c.Name}{(c.Detail.Length > 0 ? " - " + c.Detail : "")}  ({c.Duration.TotalSeconds:F1} s)");
            w.WriteLine("--- console");
            foreach (var l in s.Console)
                w.WriteLine("| " + l);
        }
        w.WriteLine();
        w.WriteLine($"=> {r.Passed} passed, {r.Failed} failed, {r.Skipped} skipped");
    }

    static readonly Color Green = new(0x1B, 0x7F, 0x3B), Amber = new(0xA0, 0x6A, 0x00), Red = new(0xB0, 0x20, 0x20),
                          Head = new(0xE8, 0xEC, 0xF2), Line = new(0xC0, 0xC6, 0xD0), Grey = new(0x55, 0x5B, 0x66);

    public static void WritePdf(Results r, string path, Options o)
    {
        if (OperatingSystem.IsWindows())
            GlobalFontSettings.UseWindowsFontsUnderWindows = true;
        var doc = new Document();
        doc.Info.Title = "rto5s hardware end-to-end test report";
        doc.Info.Author = o.Operator;
        var normal = doc.Styles[StyleNames.Normal]!;
        normal.Font.Name = "Arial";
        normal.Font.Size = 9;
        doc.Styles[StyleNames.Heading1]!.Font.Size = 16;
        doc.Styles[StyleNames.Heading1]!.Font.Bold = true;
        doc.Styles[StyleNames.Heading1]!.ParagraphFormat.SpaceAfter = Unit.FromPoint(6);
        doc.Styles[StyleNames.Heading2]!.Font.Size = 12;
        doc.Styles[StyleNames.Heading2]!.Font.Bold = true;
        doc.Styles[StyleNames.Heading2]!.ParagraphFormat.SpaceBefore = Unit.FromPoint(14);
        doc.Styles[StyleNames.Heading2]!.ParagraphFormat.SpaceAfter = Unit.FromPoint(4);
        doc.Styles[StyleNames.Heading2]!.ParagraphFormat.KeepWithNext = true;

        var sec = doc.AddSection();
        sec.PageSetup = doc.DefaultPageSetup.Clone();
        sec.PageSetup.PageFormat = PageFormat.A4;
        sec.PageSetup.LeftMargin = sec.PageSetup.RightMargin = Unit.FromCentimeter(1.8);
        sec.PageSetup.TopMargin = Unit.FromCentimeter(1.8);
        sec.PageSetup.BottomMargin = Unit.FromCentimeter(2);
        var footer = sec.Footers.Primary.AddParagraph();
        footer.Format.Font.Size = 7.5;
        footer.Format.Font.Color = Grey;
        footer.AddText($"rto5s hardware end-to-end test, {r.Started:yyyy-MM-dd HH:mm}  -  page ");
        footer.AddPageField();
        footer.AddText(" of ");
        footer.AddNumPagesField();

        sec.AddParagraph("rto5s hardware end-to-end test", StyleNames.Heading1);
        var verdict = sec.AddParagraph();
        verdict.Format.Font.Size = 13;
        verdict.Format.Font.Bold = true;
        verdict.Format.Font.Color = Green;
        verdict.Format.SpaceAfter = Unit.FromPoint(2);
        verdict.AddText($"PASSED: {r.Passed} checks passed, {r.Skipped} skipped, none failed");
        var target = sec.AddParagraph(r.Facts.GetValueOrDefault("Target", ""));
        target.Format.SpaceAfter = Unit.FromPoint(10);
        if (o.Renode)
        {
            target.Format.Font.Color = Amber;
            target.Format.Font.Bold = true;
            target.AddText(" - an emulator run: it proves the test chain, not the hardware.");
        }

        var facts = new List<(string, string)>
        {
            ("Date", $"{r.Started:yyyy-MM-dd HH:mm:ss zzz}, duration {(r.Finished - r.Started).TotalMinutes:F1} min"),
        };
        facts.AddRange(r.Facts.Where(kv => kv.Key != "Target").Select(kv => (kv.Key, kv.Value)));
        KeyValueTable(sec, facts);

        sec.AddParagraph("Summary", StyleNames.Heading2);
        var summary = NewTable(sec, [7.5, 2.4, 2.4, 2.4, 2.7], ["Part", "Passed", "Skipped", "Failed", "Duration"]);
        foreach (var s in r.Sections)
        {
            var row = summary.AddRow();
            row.Cells[0].AddParagraph(s.Title);
            row.Cells[1].AddParagraph(s.Checks.Count(c => c.Verdict == Verdict.Pass).ToString());
            row.Cells[2].AddParagraph(s.Checks.Count(c => c.Verdict == Verdict.Skip).ToString());
            row.Cells[3].AddParagraph(s.Checks.Count(c => c.Verdict == Verdict.Fail).ToString());
            row.Cells[4].AddParagraph($"{s.Checks.Sum(c => c.Duration.TotalSeconds):F0} s");
        }

        foreach (var s in r.Sections)
        {
            sec.AddParagraph(s.Title, StyleNames.Heading2);
            var p = sec.AddParagraph(s.Description);
            p.Format.SpaceAfter = Unit.FromPoint(3);
            if (s.Firmware != null)
            {
                var f = sec.AddParagraph();
                f.Format.Font.Size = 7.5;
                f.Format.Font.Color = Grey;
                f.Format.SpaceAfter = Unit.FromPoint(4);
                f.AddText($"Firmware {s.Firmware.Replace('\\', '/')}, SHA-256 {s.FirmwareSha256}");
            }
            var t = NewTable(sec, [1.4, 6.6, 7.4, 2.0], ["", "Check", "Result", "Time"]);
            foreach (var c in s.Checks)
            {
                var row = t.AddRow();
                var tag = row.Cells[0].AddParagraph(c.Verdict switch { Verdict.Pass => "PASS", Verdict.Skip => "SKIP", _ => "FAIL" });
                tag.Format.Font.Bold = true;
                tag.Format.Font.Size = 7.5;
                tag.Format.Font.Color = c.Verdict switch { Verdict.Pass => Green, Verdict.Skip => Amber, _ => Red };
                row.Cells[1].AddParagraph(c.Name);
                var d = row.Cells[2].AddParagraph(c.Detail);
                d.Format.Font.Size = 7.5;
                row.Cells[3].AddParagraph($"{c.Duration.TotalSeconds:F1} s").Format.Alignment = ParagraphAlignment.Right;
            }
        }

        var note = sec.AddParagraph();
        note.Format.SpaceBefore = Unit.FromPoint(14);
        note.Format.Font.Size = 7.5;
        note.Format.Font.Color = Grey;
        note.AddText("Written by tools/hwtest only after a run in which every check passed. Skipped checks need a part the set-up did not have " +
                     "(e.g. no SD card in the slot). The full consoles of the firmware images are in the log file of the same name.");

        var renderer = new PdfDocumentRenderer { Document = doc };
        renderer.RenderDocument();
        renderer.PdfDocument.Save(path);
    }

    static Table NewTable(MdSection sec, double[] widths_cm, string[] header)
    {
        var t = sec.AddTable();
        t.Borders.Bottom.Width = 0.5;
        t.Borders.Color = Line;
        t.Format.SpaceBefore = Unit.FromPoint(1.5);
        t.Format.SpaceAfter = Unit.FromPoint(1.5);
        foreach (var w in widths_cm)
            t.AddColumn(Unit.FromCentimeter(w));
        var h = t.AddRow();
        h.HeadingFormat = true;
        h.Shading.Color = Head;
        h.Format.Font.Bold = true;
        for (int i = 0; i < header.Length; ++i)
            h.Cells[i].AddParagraph(header[i]);
        return t;
    }

    static void KeyValueTable(MdSection sec, List<(string key, string value)> rows)
    {
        var t = sec.AddTable();
        t.AddColumn(Unit.FromCentimeter(3.6));
        t.AddColumn(Unit.FromCentimeter(13.8));
        foreach (var (k, v) in rows)
        {
            var row = t.AddRow();
            var key = row.Cells[0].AddParagraph(k);
            key.Format.Font.Color = Grey;
            row.Cells[1].AddParagraph(v);
        }
    }
}
