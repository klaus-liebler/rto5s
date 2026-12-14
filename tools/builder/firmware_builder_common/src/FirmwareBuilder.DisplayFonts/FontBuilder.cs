// SPDX-License-Identifier: MIT
namespace FirmwareBuilder.DisplayFonts;

/// <summary>One glyph as the firmware stores it. Advance in 1/16 pixel; box and offsets in text direction,
/// the bitmap rotated and packed.</summary>
public sealed record FontGlyph(int Codepoint, string Name, int BitmapOffset, int Advance16, int Width, int Height, int X, int Y, byte[] Bitmap);

public sealed record CodepointRange(int First, int Glyph, int Count);

public sealed record KerningPair(int Left, int Right, int Value16);

/// <summary>A finished font: the content of one generated header.</summary>
public sealed class FontData
{
	public required string Name { get; init; }
	public required BitmapFormat Format { get; init; }
	public required int Rotation { get; init; }
	public required int LineHeight { get; init; }
	/// <summary>Pixels from the top of a line to the baseline.</summary>
	public required int Ascent { get; init; }
	/// <summary>Index 0 is the replacement glyph for code points the font lacks.</summary>
	public required IReadOnlyList<FontGlyph> Glyphs { get; init; }
	public required IReadOnlyList<CodepointRange> Ranges { get; init; }
	public required IReadOnlyList<KerningPair> Kerning { get; init; }
	public required IReadOnlyDictionary<string, int> Symbols { get; init; }
	public int BitmapSize => Glyphs.Sum(g => g.Bitmap.Length);

	public int? GlyphIndex(int codepoint)
	{
		foreach (var r in Ranges)
		{
			if (codepoint >= r.First && codepoint < r.First + r.Count)
			{
				return r.Glyph + codepoint - r.First;
			}
		}
		return null;
	}
}

/// <summary>Builds the fonts of a <see cref="FontSpec"/>.</summary>
public static class FontBuilder
{
	public static IReadOnlyList<FontData> Build(FontSpec spec)
	{
		// One code point per symbol name for all fonts of the spec, in the order of first appearance.
		var symbolCodepoints = new Dictionary<string, int>(StringComparer.Ordinal);
		foreach (var src in spec.Fonts.SelectMany(f => f.Symbols))
		{
			foreach (var name in src.SvgDirectory is not null ? src.Names : src.Glyphs.Keys.ToList())
			{
				if (!CppNames.IsIdentifier(CppNames.SymbolMacro("", name)))
				{
					throw new InvalidDataException($"symbol \"{name}\" gives no C++ identifier");
				}
				symbolCodepoints.TryAdd(name, spec.FirstSymbolCodepoint + symbolCodepoints.Count);
			}
		}
		return spec.Fonts.Select(f => BuildFont(spec, f, symbolCodepoints)).ToList();
	}

	private static FontData BuildFont(FontSpec spec, FontDef def, Dictionary<string, int> symbolCodepoints)
	{
		var antialias = def.Format == BitmapFormat.Row4;
		var raster = new List<RasterGlyph>();
		var kerning = new Dictionary<(int, int), float>();
		float ascent, descent;
		RasterGlyph? replacement = null;

		TrueTypeRasterizer? text = null;
		try
		{
			if (def.Text is not null)
			{
				text = new TrueTypeRasterizer(spec.Resolve(def.Text.File), def.Text.PixelSize, antialias);
				(ascent, descent) = text.VerticalMetrics();
				var cps = def.Text.Codepoints().ToList();
				foreach (var cp in cps)
				{
					var g = text.Render(cp, cp, GlyphName(cp));
					if (g is not null)
					{
						raster.Add(g);
					}
				}
				replacement = text.Render('?', 0, "replacement");
				if (def.Text.Kerning)
				{
					kerning = text.Kerning(raster.Select(g => g.Codepoint).ToList(), def.Text.KerningThreshold);
				}
			}
			else
			{
				var size = def.LineHeight ?? def.Symbols.Max(s => s.Size ?? 16);
				(ascent, descent) = (size, 0);
			}

			// Hinted metrics come out a hair above whole pixels (13.002): that is no extra row.
			var ascentPx = (int)Math.Ceiling(ascent - 0.05f);
			var descentPx = (int)Math.Ceiling(descent - 0.05f);
			var lineHeight = def.LineHeight ?? ascentPx + descentPx;
			if (lineHeight > ascentPx + descentPx)
			{
				// extra line height goes half above, half below the text
				ascentPx += (lineHeight - ascentPx - descentPx) / 2;
			}

			foreach (var src in def.Symbols)
			{
				if (src.SvgDirectory is not null)
				{
					var size = src.Size ?? lineHeight;
					var top = -ascentPx + (lineHeight - size) / 2;
					foreach (var name in src.Names)
					{
						var file = Path.Combine(spec.Resolve(src.SvgDirectory), name + ".svg");
						if (!File.Exists(file))
						{
							throw new FileNotFoundException($"font {def.Name}: symbol \"{name}\" not in {src.SvgDirectory}", file);
						}
						var g = SvgRasterizer.Render(file, symbolCodepoints[name], name, size, top);
						raster.Add(antialias ? g : g.Binarize(src.Threshold));
					}
				}
				else if (src.File is not null)
				{
					using var icons = new TrueTypeRasterizer(spec.Resolve(src.File), src.PixelSize, antialias);
					foreach (var (name, cpText) in src.Glyphs)
					{
						var cp = TextDef.ParseCodepoint(cpText);
						var g = icons.Render(cp, symbolCodepoints[name], name)
							?? throw new InvalidDataException($"font {def.Name}: {src.File} has no glyph {cpText} for \"{name}\"");
						raster.Add(g);
					}
				}
				else
				{
					throw new InvalidDataException($"font {def.Name}: a symbol source needs svgDirectory or file");
				}
			}

			replacement ??= RasterGlyph.Empty(0, "replacement", lineHeight / 2f);
			return Assemble(def, raster, replacement, kerning, lineHeight, ascentPx,
				symbolCodepoints.Where(kv => raster.Any(g => g.Codepoint == kv.Value)).ToDictionary());
		}
		finally
		{
			text?.Dispose();
		}
	}

	private static FontData Assemble(FontDef def, List<RasterGlyph> raster, RasterGlyph replacement,
		Dictionary<(int, int), float> kerning, int lineHeight, int ascent, Dictionary<string, int> symbols)
	{
		var ordered = new List<RasterGlyph> { replacement };
		ordered.AddRange(raster.OrderBy(g => g.Codepoint));
		for (var i = 2; i < ordered.Count; i++)
		{
			if (ordered[i].Codepoint == ordered[i - 1].Codepoint)
			{
				throw new InvalidDataException($"font {def.Name}: code point U+{ordered[i].Codepoint:X4} twice");
			}
		}

		var glyphs = new List<FontGlyph>();
		var offset = 0;
		foreach (var src in ordered)
		{
			var g = def.Format == BitmapFormat.Row4 ? src : src.Binarize(def.Threshold);
			Check(def, g);
			var (pw, ph, cov) = BitmapPacker.Rotate(g, def.Rotation);
			var bytes = BitmapPacker.Pack(pw, ph, cov, def.Format, def.Threshold);
			var adv = (int)Math.Round(g.Advance * 16);
			if (adv is < 0 or > ushort.MaxValue)
			{
				throw new InvalidDataException($"font {def.Name}: {g.Name}: advance {g.Advance} out of range");
			}
			glyphs.Add(new FontGlyph(g.Codepoint, g.Name, offset, adv, g.Width, g.Height, g.X, g.Y, bytes));
			offset += bytes.Length;
		}

		var ranges = new List<CodepointRange>();
		for (var i = 1; i < glyphs.Count; i++)
		{
			if (ranges.Count > 0 && ranges[^1].First + ranges[^1].Count == glyphs[i].Codepoint)
			{
				ranges[^1] = ranges[^1] with { Count = ranges[^1].Count + 1 };
			}
			else
			{
				ranges.Add(new CodepointRange(glyphs[i].Codepoint, i, 1));
			}
		}
		var index = glyphs.Select((g, i) => (g.Codepoint, i)).Skip(1).ToDictionary(t => t.Codepoint, t => t.i);
		var pairs = kerning
			.Where(kv => index.ContainsKey(kv.Key.Item1) && index.ContainsKey(kv.Key.Item2))
			.Select(kv => new KerningPair(index[kv.Key.Item1], index[kv.Key.Item2], (int)Math.Round(kv.Value * 16)))
			.Where(p => p.Value16 != 0)
			.OrderBy(p => p.Left).ThenBy(p => p.Right)
			.ToList();

		return new FontData
		{
			Name = def.Name,
			Format = def.Format,
			Rotation = def.Rotation,
			LineHeight = lineHeight,
			Ascent = ascent,
			Glyphs = glyphs,
			Ranges = ranges,
			Kerning = pairs,
			Symbols = symbols,
		};
	}

	private static void Check(FontDef def, RasterGlyph g)
	{
		if (g.Width > 255 || g.Height > 255 || g.X is < -128 or > 127 || g.Y is < -128 or > 127)
		{
			throw new InvalidDataException($"font {def.Name}: glyph {g.Name} too large ({g.Width}x{g.Height} at {g.X},{g.Y})");
		}
	}

	private static string GlyphName(int cp) => cp switch
	{
		0x20 => "space",
		< 0x7F and > 0x20 => $"'{(char)cp}'",
		_ => $"U+{cp:X4}",
	};
}
