// SPDX-License-Identifier: MIT
using FirmwareBuilder.DisplayFonts;

namespace FirmwareBuilder.DisplayFonts.Tests;

public class DisplayFontTests
{
	private static readonly string Assets = Path.Combine(AppContext.BaseDirectory, "assets");

	private static FontSpec Spec(string format, int rotation, string extraFonts = "") => FontSpec.Parse($$"""
		{
		  "namespace": "test_fonts",
		  "fonts": [
		    { "name": "sans", "format": "{{format}}", "rotation": {{rotation}}, "lineHeight": 16,
		      "text": { "file": "LiberationSans-Regular.ttf", "pixelSize": 14, "ranges": ["0x20-0x7E", "Ä", "0xB0"] },
		      "symbols": [ { "svgDirectory": "svg", "size": 12, "names": ["check", "minus"] } ] }
		    {{extraFonts}}
		  ]
		}
		""", Assets);

	private static FontData Build(string format = "Column8", int rotation = 0) => FontBuilder.Build(Spec(format, rotation)).Single();

	// First test of the file: the basic one.
	[Fact]
	public void BuildsTextAndSymbols()
	{
		var f = Build();
		Assert.Equal(16, f.LineHeight);
		Assert.Equal(13, f.Ascent);
		Assert.Equal(1 + 95 + 2 + 2, f.Glyphs.Count); // replacement, ASCII, Ä and °, two symbols
		var h = f.Glyphs[f.GlyphIndex('H')!.Value];
		Assert.True(h.Height >= 9 && h.Y < 0 && h.Y + h.Height == 0, $"H sits on the baseline: {h}");
		Assert.Equal(0xE000, f.Symbols["check"]);
		Assert.Equal(0xE001, f.Symbols["minus"]);
		Assert.Null(f.GlyphIndex(0x4E00));
	}

	[Theory]
	[InlineData("0x20-0x22", new[] { 0x20, 0x21, 0x22 })]
	[InlineData("U+20AC", new[] { 0x20AC })]
	[InlineData("€", new[] { 0x20AC })]
	[InlineData("65", new[] { 65 })]
	public void ParsesCodepointRanges(string range, int[] expected) => Assert.Equal(expected, TextDef.ParseRange(range));

	[Theory]
	[InlineData(BitmapFormat.Column8)]
	[InlineData(BitmapFormat.Row1)]
	[InlineData(BitmapFormat.Row4)]
	public void PackUnpackRoundTrip(BitmapFormat format)
	{
		var rnd = new Random(7);
		foreach (var (w, h) in new[] { (1, 1), (7, 9), (8, 8), (13, 17), (3, 24) })
		{
			var cov = Enumerable.Range(0, w * h).Select(_ => (byte)(format == BitmapFormat.Row4 ? rnd.Next(16) * 17 : rnd.Next(2) * 255)).ToArray();
			var packed = BitmapPacker.Pack(w, h, cov, format, 128);
			Assert.Equal(BitmapPacker.PackedSize(w, h, format), packed.Length);
			Assert.Equal(cov, BitmapPacker.Unpack(w, h, packed, format));
		}
	}

	[Fact]
	public void Column8IsSsd1306PageLayout()
	{
		// a 2x9 glyph: top left pixel and bottom right pixel
		var cov = new byte[18];
		cov[0] = 255;
		cov[8 * 2 + 1] = 255;
		var packed = BitmapPacker.Pack(2, 9, cov, BitmapFormat.Column8, 128);
		Assert.Equal(new byte[] { 0x01, 0x00, 0x00, 0x01 }, packed);
	}

	[Theory]
	[InlineData(90)]
	[InlineData(180)]
	[InlineData(270)]
	public void RotatedFontsRenderTheSameText(int rotation)
	{
		string[] text = ["AVATAR Wa 0123", " x "];
		var upright = Preview.RenderLines(Build(), text);
		var rotated = Preview.RenderLines(Build(rotation: rotation), text);
		Assert.Equal((upright.Width, upright.Height), (rotated.Width, rotated.Height));
		Assert.Equal(upright.Coverage, rotated.Coverage);
	}

	[Fact]
	public void RotationTurnsTheBitmapClockwise()
	{
		// 2x1: left pixel set -> after 90 degrees clockwise a 1x2 bitmap with the top pixel set
		var g = new RasterGlyph(65, "A", 2, 1, 0, 0, 2, [255, 0]);
		var (w, h, cov) = BitmapPacker.Rotate(g, 90);
		Assert.Equal((1, 2), (w, h));
		Assert.Equal(new byte[] { 255, 0 }, cov);
		(w, h, cov) = BitmapPacker.Rotate(g, 270);
		Assert.Equal(new byte[] { 0, 255 }, cov);
	}

	[Fact]
	public void KerningPullsAvTogether()
	{
		var f = Build();
		var a = f.GlyphIndex('A')!.Value;
		var v = f.GlyphIndex('V')!.Value;
		var k = f.Kerning.Single(p => p.Left == a && p.Right == v);
		Assert.True(k.Value16 < 0, $"AV kerning {k.Value16}");
		Assert.Equal(f.Kerning.OrderBy(p => p.Left).ThenBy(p => p.Right), f.Kerning); // binary search in the firmware
	}

	[Fact]
	public void ThinSymbolStrokesSurviveDownscaling()
	{
		// pixelarticons' minus is 2 units thick at an odd offset of the 24 grid: at 12 pixels it covers two
		// rows half each and vanished with the text threshold
		var f = Build();
		var minus = f.Glyphs[f.GlyphIndex(0xE001)!.Value];
		Assert.True(minus.Width >= 6 && minus.Height >= 1, $"minus {minus.Width}x{minus.Height}");
	}

	[Fact]
	public void SymbolsKeepTheirCodepointInEveryFont()
	{
		var spec = Spec("Column8", 0, """
			, { "name": "big", "format": "Row4", "lineHeight": 24,
			    "symbols": [ { "svgDirectory": "svg", "size": 24, "names": ["minus", "wifi"] } ] }
			""");
		var fonts = FontBuilder.Build(spec);
		Assert.Equal(fonts[0].Symbols["minus"], fonts[1].Symbols["minus"]);
		Assert.Equal(0xE002, fonts[1].Symbols["wifi"]);
		var header = CppWriter.SymbolsHeader(fonts, "G_", "x.json");
		Assert.Contains("#define G_MINUS \"\\xee\\x80\\x81\"  // U+E001 in sans, big", header);
		Assert.Single(header.Split('\n'), l => l.StartsWith("#define G_MINUS", StringComparison.Ordinal));
	}

	[Fact]
	public void HeaderDeclaresTheFont()
	{
		var f = Build();
		var h = CppWriter.FontHeader(f, "test_fonts", "spec.json");
		Assert.Contains("namespace test_fonts::sans {", h);
		Assert.Contains($"std::array<rtos::display::Glyph, {f.Glyphs.Count}> glyphs", h);
		Assert.Contains("rtos::display::BitmapFormat::Column8, rtos::display::Rotation::R0}", h);
		Assert.DoesNotContain("\\\n", h); // a backslash at the end of a comment line would swallow the next line
	}

	[Fact]
	public void UnknownSymbolIsAnError()
	{
		var spec = FontSpec.Parse("""
			{ "fonts": [ { "name": "s", "lineHeight": 16, "symbols": [ { "svgDirectory": "svg", "names": ["nope"] } ] } ] }
			""", Assets);
		Assert.Throws<FileNotFoundException>(() => FontBuilder.Build(spec));
	}
}
