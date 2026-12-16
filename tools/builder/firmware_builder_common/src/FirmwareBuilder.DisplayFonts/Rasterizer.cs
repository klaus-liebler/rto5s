// SPDX-License-Identifier: MIT
using HarfBuzzSharp;
using SkiaSharp;
using Svg.Skia;

namespace FirmwareBuilder.DisplayFonts;

/// <summary>Renders text glyphs, icon-font glyphs and SVG symbols to <see cref="RasterGlyph"/>s.</summary>
public sealed class TrueTypeRasterizer : IDisposable
{
	private readonly SKTypeface typeface;
	private readonly SKFont font;
	private readonly string path;
	public float PixelSize { get; }

	public TrueTypeRasterizer(string path, float pixelSize, bool antialias)
	{
		this.path = path;
		PixelSize = pixelSize;
		typeface = SKTypeface.FromFile(path) ?? throw new FileNotFoundException("no font", path);
		font = new SKFont(typeface, pixelSize)
		{
			// 1 bpp displays: aliased outlines with full hinting give the crispest stems; the threshold
			// afterwards changes nothing then. 4 bpp: anti-aliased coverage.
			Edging = antialias ? SKFontEdging.Antialias : SKFontEdging.Alias,
			Hinting = SKFontHinting.Full,
			Subpixel = false,
			LinearMetrics = false,
		};
	}

	/// <summary>Ascent (positive, above the baseline) and descent (positive, below) in pixels.</summary>
	public (float Ascent, float Descent) VerticalMetrics()
	{
		var m = font.Metrics;
		return (-m.Ascent, m.Descent);
	}

	public ushort GlyphId(int codepoint) => font.GetGlyph(codepoint);

	public RasterGlyph? Render(int codepoint, int destCodepoint, string name)
	{
		var id = GlyphId(codepoint);
		if (id == 0)
		{
			return null;
		}
		var ids = new[] { id };
		var widths = new float[1];
		var bounds = new SKRect[1];
		font.GetGlyphWidths(ids, widths, bounds);
		var advance = widths[0];
		var b = bounds[0];
		if (b.IsEmpty)
		{
			return RasterGlyph.Empty(destCodepoint, name, advance);
		}
		const int pad = 3;
		var originX = pad - (int)Math.Floor(b.Left);
		var baseline = pad - (int)Math.Floor(b.Top);
		var w = (int)Math.Ceiling(b.Width) + 2 * pad + 1;
		var h = (int)Math.Ceiling(b.Height) + 2 * pad + 1;
		using var bmp = new SKBitmap(new SKImageInfo(w, h, SKColorType.Alpha8, SKAlphaType.Premul));
		using (var canvas = new SKCanvas(bmp))
		{
			canvas.Clear(SKColors.Transparent);
			using var paint = new SKPaint { Color = SKColors.Black, IsAntialias = font.Edging != SKFontEdging.Alias };
			canvas.DrawText(char.ConvertFromUtf32(codepoint), originX, baseline, SKTextAlign.Left, font, paint);
		}
		return RasterGlyph.Crop(destCodepoint, name, advance, bmp.Bytes.ToArray(), w, h, originX, baseline);
	}

	/// <summary>
	/// Kerning of every pair of the given code points in pixels, as HarfBuzz shapes it (GPOS pair
	/// adjustment and the legacy kern table), pairs below <paramref name="threshold"/> dropped.
	/// </summary>
	public Dictionary<(int Left, int Right), float> Kerning(IReadOnlyList<int> codepoints, float threshold)
	{
		var result = new Dictionary<(int, int), float>();
		using var blob = Blob.FromFile(path);
		using var face = new Face(blob, 0);
		using var hb = new HarfBuzzSharp.Font(face);
		var upem = face.UnitsPerEm;
		hb.SetScale(upem, upem);
		var scale = PixelSize / upem;
		var printable = codepoints.Where(c => c > 0x20 && GlyphId(c) != 0).ToList();
		var advances = new Dictionary<int, int>();
		foreach (var c in printable)
		{
			advances[c] = hb.GetHorizontalGlyphAdvance(hb.TryGetGlyph((uint)c, out var g) ? g : 0);
		}
		using var buffer = new HarfBuzzSharp.Buffer();
		var features = new[] { new Feature(Tag.Parse("liga"), 0), new Feature(Tag.Parse("kern"), 1) };
		foreach (var l in printable)
		{
			foreach (var r in printable)
			{
				buffer.ClearContents();
				buffer.AddUtf32([(uint)l, (uint)r]);
				buffer.Direction = Direction.LeftToRight;
				buffer.Script = Script.Latin;
				buffer.Language = new Language("en");
				hb.Shape(buffer, features);
				if (buffer.Length != 2)
				{
					continue;
				}
				var adjust = (buffer.GlyphPositions[0].XAdvance - advances[l]) * scale;
				if (Math.Abs(adjust) >= threshold)
				{
					result[(l, r)] = adjust;
				}
			}
		}
		return result;
	}

	public void Dispose()
	{
		font.Dispose();
		typeface.Dispose();
	}
}

public static class SvgRasterizer
{
	/// <summary>Renders an SVG into a <paramref name="size"/> x <paramref name="size"/> square (aspect kept,
	/// centred) whose top is <paramref name="top"/> pixels below the baseline (negative: above). The advance
	/// is the inked width plus one pixel of spacing.</summary>
	public static RasterGlyph Render(string file, int codepoint, string name, int size, int top)
	{
		using var svg = new SKSvg();
		var picture = svg.Load(file) ?? throw new InvalidDataException($"{file}: no SVG picture");
		var src = picture.CullRect;
		if (src.Width <= 0 || src.Height <= 0)
		{
			throw new InvalidDataException($"{file}: empty SVG");
		}
		var s = Math.Min(size / src.Width, size / src.Height);
		using var bmp = new SKBitmap(new SKImageInfo(size, size, SKColorType.Alpha8, SKAlphaType.Premul));
		using (var canvas = new SKCanvas(bmp))
		{
			canvas.Clear(SKColors.Transparent);
			canvas.Translate((size - src.Width * s) / 2, (size - src.Height * s) / 2);
			canvas.Scale(s);
			canvas.Translate(-src.Left, -src.Top);
			canvas.DrawPicture(picture);
		}
		var g = RasterGlyph.Crop(codepoint, name, 0, bmp.Bytes.ToArray(), size, size, 0, -top);
		return g with { X = 0, Advance = g.Width + 1 };
	}
}
