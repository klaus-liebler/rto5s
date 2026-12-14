// SPDX-License-Identifier: MIT
namespace FirmwareBuilder.DisplayFonts;

/// <summary>
/// A rendered glyph in text direction: coverage 0..255 per pixel, cropped to the inked box. <see cref="X"/>
/// and <see cref="Y"/> place the box's top left corner relative to the pen on the baseline (y grows
/// downwards, so <see cref="Y"/> is negative for glyphs above the baseline).
/// </summary>
public sealed record RasterGlyph(int Codepoint, string Name, int Width, int Height, int X, int Y, float Advance, byte[] Coverage)
{
	public byte this[int x, int y] => Coverage[y * Width + x];

	public static RasterGlyph Empty(int codepoint, string name, float advance) => new(codepoint, name, 0, 0, 0, 0, advance, []);

	/// <summary>Crops a full canvas (origin = pen position at <paramref name="originX"/>, <paramref name="baselineY"/>)
	/// to the pixels with coverage.</summary>
	public static RasterGlyph Crop(int codepoint, string name, float advance, byte[] canvas, int canvasWidth, int canvasHeight, int originX, int baselineY)
	{
		int minX = canvasWidth, minY = canvasHeight, maxX = -1, maxY = -1;
		for (var y = 0; y < canvasHeight; y++)
		{
			for (var x = 0; x < canvasWidth; x++)
			{
				if (canvas[y * canvasWidth + x] == 0)
				{
					continue;
				}
				minX = Math.Min(minX, x);
				maxX = Math.Max(maxX, x);
				minY = Math.Min(minY, y);
				maxY = Math.Max(maxY, y);
			}
		}
		if (maxX < 0)
		{
			return Empty(codepoint, name, advance);
		}
		int w = maxX - minX + 1, h = maxY - minY + 1;
		var cov = new byte[w * h];
		for (var y = 0; y < h; y++)
		{
			Array.Copy(canvas, (minY + y) * canvasWidth + minX, cov, y * w, w);
		}
		return new RasterGlyph(codepoint, name, w, h, minX - originX, minY - baselineY, advance, cov);
	}

	/// <summary>Sets coverage below <paramref name="threshold"/> to 0 and above to 255, then crops again
	/// (anti-aliasing fringes that vanish must not widen the box).</summary>
	public RasterGlyph Binarize(int threshold)
	{
		var bin = Coverage.Select(c => c >= threshold ? (byte)255 : (byte)0).ToArray();
		var g = Crop(Codepoint, Name, Advance, bin, Width, Height, -X, -Y);
		return g;
	}
}
