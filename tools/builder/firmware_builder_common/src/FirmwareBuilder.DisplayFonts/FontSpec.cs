// SPDX-License-Identifier: MIT
using System.Globalization;
using System.Text.Json;
using System.Text.Json.Serialization;

namespace FirmwareBuilder.DisplayFonts;

/// <summary>
/// Memory layout of the glyph bitmaps, chosen to match the display controller's frame memory so that the
/// firmware copies bytes instead of converting pixels.
/// </summary>
public enum BitmapFormat
{
	/// <summary>1 bpp, vertical bytes: bands of 8 rows, one byte per column, bit 0 = top row of the band
	/// (SSD1306/SH1106 pages). Bands follow each other, all columns of band 0 first.</summary>
	Column8,
	/// <summary>1 bpp, rows of whole bytes, the most significant bit is the leftmost pixel.</summary>
	Row1,
	/// <summary>4 bpp coverage (anti-aliased), rows of whole bytes, the high nibble is the left pixel
	/// (colour displays such as the ST7789 blend foreground and background with it).</summary>
	Row4,
}

/// <summary>The fonts of one firmware: <c>display_fonts.json</c>. Paths are relative to this file.</summary>
public sealed class FontSpec
{
	/// <summary>C++ namespace of the generated fonts, e.g. <c>fonts</c>.</summary>
	public string Namespace { get; set; } = "fonts";

	/// <summary>Prefix of the symbol macros (<c>G_CHECK</c>): string literals, so that they concatenate
	/// with format strings (<c>"%s" G_CHECK</c>).</summary>
	public string SymbolPrefix { get; set; } = "G_";

	/// <summary>First code point of the symbols (Unicode Private Use Area). Every symbol gets one code
	/// point for all fonts of the spec, in the order of first appearance.</summary>
	public int FirstSymbolCodepoint { get; set; } = 0xE000;

	public List<FontDef> Fonts { get; set; } = [];

	[JsonIgnore] public string BaseDirectory { get; set; } = "";

	private static readonly JsonSerializerOptions Options = new()
	{
		PropertyNameCaseInsensitive = true,
		ReadCommentHandling = JsonCommentHandling.Skip,
		AllowTrailingCommas = true,
		Converters = { new JsonStringEnumConverter() },
	};

	public static FontSpec Load(string path)
	{
		var spec = JsonSerializer.Deserialize<FontSpec>(File.ReadAllText(path), Options)
			?? throw new InvalidDataException($"{path}: empty font spec");
		spec.BaseDirectory = Path.GetDirectoryName(Path.GetFullPath(path))!;
		spec.Validate(path);
		return spec;
	}

	public static FontSpec Parse(string json, string baseDirectory)
	{
		var spec = JsonSerializer.Deserialize<FontSpec>(json, Options) ?? throw new InvalidDataException("empty font spec");
		spec.BaseDirectory = baseDirectory;
		spec.Validate("<json>");
		return spec;
	}

	public string Resolve(string relative) => Path.GetFullPath(Path.Combine(BaseDirectory, relative));

	private void Validate(string where)
	{
		if (Fonts.Count == 0)
		{
			throw new InvalidDataException($"{where}: no fonts");
		}
		foreach (var f in Fonts)
		{
			if (!CppNames.IsIdentifier(f.Name))
			{
				throw new InvalidDataException($"{where}: font name \"{f.Name}\" is no C++ identifier");
			}
			if (f.Rotation is not (0 or 90 or 180 or 270))
			{
				throw new InvalidDataException($"{where}: font {f.Name}: rotation must be 0, 90, 180 or 270");
			}
			if (f.Text is null && f.Symbols.Count == 0)
			{
				throw new InvalidDataException($"{where}: font {f.Name}: neither text nor symbols");
			}
		}
		if (Fonts.Select(f => f.Name).Distinct().Count() != Fonts.Count)
		{
			throw new InvalidDataException($"{where}: font names must be unique");
		}
	}
}

public sealed class FontDef
{
	/// <summary>C++ name of the font (namespace <c>fonts::name</c>).</summary>
	public string Name { get; set; } = "";
	public BitmapFormat Format { get; set; } = BitmapFormat.Column8;
	/// <summary>Clockwise rotation of the bitmaps for a display mounted rotated that cannot rotate in
	/// hardware (the SSD1306 only mirrors): 0, 90, 180, 270. Metrics stay in text direction.</summary>
	public int Rotation { get; set; }
	/// <summary>Line height in pixels; default: the text font's ascent + descent, rounded up. Page-aligned
	/// displays (Column8) want a multiple of 8.</summary>
	public int? LineHeight { get; set; }
	/// <summary>Coverage (0..255) from which a pixel is set in the 1 bpp formats.</summary>
	public int Threshold { get; set; } = 128;
	public TextDef? Text { get; set; }
	public List<SymbolSourceDef> Symbols { get; set; } = [];
}

public sealed class TextDef
{
	/// <summary>TTF/OTF file.</summary>
	public string File { get; set; } = "";
	/// <summary>Em size in pixels.</summary>
	public float PixelSize { get; set; } = 16;
	/// <summary>Code points: "0x20-0x7E", "0xA0-0xFF", "0x20AC" or "€".</summary>
	public List<string> Ranges { get; set; } = ["0x20-0x7E"];
	public bool Kerning { get; set; } = true;
	/// <summary>Kerning pairs smaller than this (pixels) are dropped.</summary>
	public float KerningThreshold { get; set; } = 0.25f;

	public IEnumerable<int> Codepoints() => Ranges.SelectMany(ParseRange).Distinct().Order();

	public static IEnumerable<int> ParseRange(string r)
	{
		var parts = r.Split('-', 2, StringSplitOptions.TrimEntries);
		if (parts.Length == 2 && parts[0].Length > 0 && parts[1].Length > 0)
		{
			var (a, b) = (ParseCodepoint(parts[0]), ParseCodepoint(parts[1]));
			if (b < a)
			{
				throw new InvalidDataException($"range \"{r}\": end before start");
			}
			return Enumerable.Range(a, b - a + 1);
		}
		return [ParseCodepoint(r.Trim())];
	}

	public static int ParseCodepoint(string s)
	{
		if (s.StartsWith("0x", StringComparison.OrdinalIgnoreCase) || s.StartsWith("U+", StringComparison.OrdinalIgnoreCase))
		{
			return int.Parse(s.AsSpan(2), NumberStyles.HexNumber, CultureInfo.InvariantCulture);
		}
		if (s.Length > 0 && !char.IsAsciiDigit(s[0]))
		{
			return char.ConvertToUtf32(s, 0);
		}
		return int.Parse(s, CultureInfo.InvariantCulture);
	}
}

/// <summary>
/// Symbols from an icon library. Exactly one of <see cref="SvgDirectory"/> (one SVG per symbol, file name =
/// symbol name, e.g. pixelarticons) and <see cref="File"/> (an icon font such as Font Awesome, symbol name ->
/// code point in <see cref="Glyphs"/>).
/// </summary>
public sealed class SymbolSourceDef
{
	public string? SvgDirectory { get; set; }
	/// <summary>Symbol names (file names without .svg) taken from <see cref="SvgDirectory"/>; only these
	/// end up in flash.</summary>
	public List<string> Names { get; set; } = [];
	/// <summary>Size of the square the SVG is scaled into (pixels); default: the line height.</summary>
	public int? Size { get; set; }
	/// <summary>Coverage (0..255) from which a symbol pixel is set in the 1 bpp formats. Lower than for
	/// text: icon strokes that fall between two pixel rows after scaling (pixelarticons' 24 grid drawn at
	/// 12 pixels) cover each row half and would vanish at 128.</summary>
	public int Threshold { get; set; } = 64;

	public string? File { get; set; }
	public float PixelSize { get; set; } = 16;
	public Dictionary<string, string> Glyphs { get; set; } = [];
}
