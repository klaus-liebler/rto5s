// SPDX-License-Identifier: MIT
using SkiaSharp;

namespace FirmwareBuilder.DisplayFonts;

/// <summary>
/// Lays out text exactly as the firmware does (rtos/display/text.hpp) from the packed data: decode,
/// replacement glyph, kerning, rounding of the pen position. For tests and for preview images to review a
/// font before flashing it.
/// </summary>
public static class Preview
{
	/// <summary>Pixel column of a pen position in 1/16 pixel (round half up), as in the firmware.</summary>
	public static int PenToPixel(int pen16) => (pen16 + 8) >> 4;

	/// <summary>Coverage of a glyph in text direction, decoded from its packed, rotated bitmap.</summary>
	public static byte[] Decode(FontData f, FontGlyph g)
	{
		var (pw, ph) = f.Rotation is 90 or 270 ? (g.Height, g.Width) : (g.Width, g.Height);
		var phys = BitmapPacker.Unpack(pw, ph, g.Bitmap, f.Format);
		var cov = new byte[g.Width * g.Height];
		for (var y = 0; y < g.Height; y++)
		{
			for (var x = 0; x < g.Width; x++)
			{
				var (px, py) = f.Rotation switch
				{
					90 => (g.Height - 1 - y, x),
					180 => (g.Width - 1 - x, g.Height - 1 - y),
					270 => (y, g.Width - 1 - x),
					_ => (x, y),
				};
				cov[y * g.Width + x] = phys[py * pw + px];
			}
		}
		return cov;
	}

	public static int MeasureText16(FontData f, string text)
	{
		var pen = 0;
		var prev = -1;
		foreach (var rune in text.EnumerateRunes())
		{
			var gi = f.GlyphIndex(rune.Value) ?? 0;
			pen += Kerning16(f, prev, gi) + f.Glyphs[gi].Advance16;
			prev = gi;
		}
		return pen;
	}

	public static int Kerning16(FontData f, int left, int right)
	{
		if (left < 0)
		{
			return 0;
		}
		foreach (var k in f.Kerning)
		{
			if (k.Left == left && k.Right == right)
			{
				return k.Value16;
			}
		}
		return 0;
	}

	/// <summary>Renders lines of text into a coverage image (one text line per entry).</summary>
	public static (int Width, int Height, byte[] Coverage) RenderLines(FontData f, IReadOnlyList<string> lines, int margin = 2)
	{
		var width = lines.Max(l => PenToPixel(MeasureText16(f, l))) + 2 * margin + 8;
		var height = lines.Count * f.LineHeight + 2 * margin;
		var img = new byte[width * height];
		for (var li = 0; li < lines.Count; li++)
		{
			var pen = 0;
			var prev = -1;
			var baseline = margin + li * f.LineHeight + f.Ascent;
			foreach (var rune in lines[li].EnumerateRunes())
			{
				var gi = f.GlyphIndex(rune.Value) ?? 0;
				var g = f.Glyphs[gi];
				pen += Kerning16(f, prev, gi);
				var cov = Decode(f, g);
				var x0 = margin + PenToPixel(pen) + g.X;
				var y0 = baseline + g.Y;
				for (var y = 0; y < g.Height; y++)
				{
					for (var x = 0; x < g.Width; x++)
					{
						var (ix, iy) = (x0 + x, y0 + y);
						if (ix >= 0 && iy >= 0 && ix < width && iy < height)
						{
							img[iy * width + ix] = Math.Max(img[iy * width + ix], cov[y * g.Width + x]);
						}
					}
				}
				pen += g.Advance16;
				prev = gi;
			}
		}
		return (width, height, img);
	}

	/// <summary>A PNG of the text, enlarged <paramref name="scale"/> times, with the line boxes and baselines.</summary>
	public static void WritePng(FontData f, IReadOnlyList<string> lines, string path, int scale = 4)
	{
		const int margin = 2;
		var (w, h, cov) = RenderLines(f, lines, margin);
		using var bmp = new SKBitmap(w * scale, h * scale);
		using (var canvas = new SKCanvas(bmp))
		{
			canvas.Clear(new SKColor(0x10, 0x18, 0x20));
			using var guide = new SKPaint { Color = new SKColor(0x30, 0x50, 0x70) };
			for (var li = 0; li < lines.Count; li++)
			{
				var top = (margin + li * f.LineHeight) * scale;
				canvas.DrawRect(0, top, w * scale, 1, guide);
				canvas.DrawRect(0, top + f.Ascent * scale, w * scale, 1, new SKPaint { Color = new SKColor(0x70, 0x40, 0x30) });
			}
			for (var y = 0; y < h; y++)
			{
				for (var x = 0; x < w; x++)
				{
					var c = cov[y * w + x];
					if (c != 0)
					{
						using var p = new SKPaint { Color = new SKColor(0xE0, 0xF0, 0xFF, c) };
						canvas.DrawRect(x * scale, y * scale, scale - (scale > 2 ? 1 : 0), scale - (scale > 2 ? 1 : 0), p);
					}
				}
			}
		}
		using var data = bmp.Encode(SKEncodedImageFormat.Png, 100);
		File.WriteAllBytes(path, data.ToArray());
	}
}
