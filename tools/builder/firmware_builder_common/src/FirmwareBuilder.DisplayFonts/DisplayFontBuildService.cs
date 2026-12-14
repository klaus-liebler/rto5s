// SPDX-License-Identifier: MIT
namespace FirmwareBuilder.DisplayFonts;

/// <summary>
/// Build step: <c>display_fonts.json</c> -> one header per font (<c>font_&lt;name&gt;.hpp</c>) and the symbol
/// macros (<c>display_symbols.hpp</c>) for rto5s' <c>rtos/display</c>; optionally a preview PNG per font.
/// Files whose content did not change are not rewritten (no needless rebuilds).
/// </summary>
public static class DisplayFontBuildService
{
	public const string SymbolsHeaderName = "display_symbols.hpp";

	public sealed record Result(IReadOnlyList<FontData> Fonts, IReadOnlyList<string> WrittenFiles);

	public static Result Generate(string specPath, string cppOutputDir, string? previewDir = null)
	{
		var spec = FontSpec.Load(specPath);
		var fonts = FontBuilder.Build(spec);
		var specName = Path.GetFileName(specPath);
		Directory.CreateDirectory(cppOutputDir);
		var written = new List<string>();
		foreach (var f in fonts)
		{
			WriteIfChanged(Path.Combine(cppOutputDir, $"font_{f.Name}.hpp"), CppWriter.FontHeader(f, spec.Namespace, specName), written);
			if (previewDir is not null)
			{
				Directory.CreateDirectory(previewDir);
				var png = Path.Combine(previewDir, $"font_{f.Name}.png");
				Preview.WritePng(f, PreviewLines(f, spec.SymbolPrefix), png);
				written.Add(png);
			}
			Console.WriteLine($"Font {f.Name}: {f.Glyphs.Count} Glyphen, {f.BitmapSize} Byte Bitmaps, {f.Kerning.Count} Kerning-Paare, " +
			                  $"Zeilenhoehe {f.LineHeight}, {f.Format}, {f.Rotation} Grad");
		}
		WriteIfChanged(Path.Combine(cppOutputDir, SymbolsHeaderName), CppWriter.SymbolsHeader(fonts, spec.SymbolPrefix, specName), written);
		return new Result(fonts, written);
	}

	private static List<string> PreviewLines(FontData f, string prefix)
	{
		var lines = new List<string> { "Hamburgefonstiv AVATAR To Wa", "0123456789 °C % µA € ÄÖÜäöüß", "!\"#$%&'()*+,-./:;<=>?@[\\]^_{|}~" };
		var symbols = f.Symbols.OrderBy(kv => kv.Value).Select(kv => char.ConvertFromUtf32(kv.Value)).ToList();
		foreach (var chunk in symbols.Chunk(16))
		{
			lines.Add(string.Join(" ", chunk));
		}
		return lines;
	}

	private static void WriteIfChanged(string path, string content, List<string> written)
	{
		content = content.ReplaceLineEndings("\n");
		if (File.Exists(path) && File.ReadAllText(path) == content)
		{
			return;
		}
		File.WriteAllText(path, content);
		written.Add(path);
	}
}
