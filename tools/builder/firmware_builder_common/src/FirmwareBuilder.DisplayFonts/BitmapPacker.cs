// SPDX-License-Identifier: MIT
namespace FirmwareBuilder.DisplayFonts;

/// <summary>
/// Turns a glyph in text direction into the bytes the firmware copies: rotated for the display's mounting
/// (clockwise), then packed in the controller's memory layout.
/// </summary>
public static class BitmapPacker
{
	/// <summary>Rotates the coverage clockwise by <paramref name="degrees"/>; returns the physical width and
	/// height (swapped for 90 and 270).</summary>
	public static (int Width, int Height, byte[] Coverage) Rotate(RasterGlyph g, int degrees)
	{
		int w = g.Width, h = g.Height;
		if (degrees == 0)
		{
			return (w, h, g.Coverage);
		}
		var (pw, ph) = degrees is 90 or 270 ? (h, w) : (w, h);
		var dst = new byte[pw * ph];
		for (var y = 0; y < h; y++)
		{
			for (var x = 0; x < w; x++)
			{
				var (px, py) = degrees switch
				{
					90 => (h - 1 - y, x),
					180 => (w - 1 - x, h - 1 - y),
					270 => (y, w - 1 - x),
					_ => throw new ArgumentOutOfRangeException(nameof(degrees)),
				};
				dst[py * pw + px] = g[x, y];
			}
		}
		return (pw, ph, dst);
	}

	public static byte[] Pack(int w, int h, byte[] cov, BitmapFormat format, int threshold) => format switch
	{
		BitmapFormat.Column8 => Column8(w, h, cov, threshold),
		BitmapFormat.Row1 => Row1(w, h, cov, threshold),
		BitmapFormat.Row4 => Row4(w, h, cov),
		_ => throw new ArgumentOutOfRangeException(nameof(format)),
	};

	public static int PackedSize(int w, int h, BitmapFormat format) => format switch
	{
		BitmapFormat.Column8 => (h + 7) / 8 * w,
		BitmapFormat.Row1 => (w + 7) / 8 * h,
		BitmapFormat.Row4 => (w + 1) / 2 * h,
		_ => throw new ArgumentOutOfRangeException(nameof(format)),
	};

	private static byte[] Column8(int w, int h, byte[] cov, int threshold)
	{
		var bands = (h + 7) / 8;
		var dst = new byte[bands * w];
		for (var b = 0; b < bands; b++)
		{
			for (var x = 0; x < w; x++)
			{
				var v = 0;
				for (var k = 0; k < 8 && b * 8 + k < h; k++)
				{
					if (cov[(b * 8 + k) * w + x] >= threshold)
					{
						v |= 1 << k;
					}
				}
				dst[b * w + x] = (byte)v;
			}
		}
		return dst;
	}

	private static byte[] Row1(int w, int h, byte[] cov, int threshold)
	{
		var stride = (w + 7) / 8;
		var dst = new byte[stride * h];
		for (var y = 0; y < h; y++)
		{
			for (var x = 0; x < w; x++)
			{
				if (cov[y * w + x] >= threshold)
				{
					dst[y * stride + x / 8] |= (byte)(0x80 >> (x % 8));
				}
			}
		}
		return dst;
	}

	private static byte[] Row4(int w, int h, byte[] cov)
	{
		var stride = (w + 1) / 2;
		var dst = new byte[stride * h];
		for (var y = 0; y < h; y++)
		{
			for (var x = 0; x < w; x++)
			{
				// round to the nearest of 16 levels (0 and 255 stay exact)
				var level = (cov[y * w + x] * 15 + 127) / 255;
				dst[y * stride + x / 2] |= (byte)(x % 2 == 0 ? level << 4 : level);
			}
		}
		return dst;
	}

	/// <summary>Inverse of <see cref="Pack"/> (to 0/255 resp. 16 levels), for tests and previews.</summary>
	public static byte[] Unpack(int w, int h, ReadOnlySpan<byte> data, BitmapFormat format)
	{
		var cov = new byte[w * h];
		for (var y = 0; y < h; y++)
		{
			for (var x = 0; x < w; x++)
			{
				cov[y * w + x] = format switch
				{
					BitmapFormat.Column8 => (data[y / 8 * w + x] >> (y % 8) & 1) != 0 ? (byte)255 : (byte)0,
					BitmapFormat.Row1 => (data[y * ((w + 7) / 8) + x / 8] & (0x80 >> (x % 8))) != 0 ? (byte)255 : (byte)0,
					BitmapFormat.Row4 => (byte)(((data[y * ((w + 1) / 2) + x / 2] >> (x % 2 == 0 ? 4 : 0)) & 0xF) * 17),
					_ => throw new ArgumentOutOfRangeException(nameof(format)),
				};
			}
		}
		return cov;
	}
}
