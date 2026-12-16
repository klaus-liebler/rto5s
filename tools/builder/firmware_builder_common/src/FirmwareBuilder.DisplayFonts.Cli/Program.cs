// SPDX-License-Identifier: MIT
using FirmwareBuilder.DisplayFonts;

// display-fonts <display_fonts.json> <C++ output dir> [--preview <dir>]
if (args.Length < 2)
{
	Console.Error.WriteLine("usage: display-fonts <display_fonts.json> <C++ output dir> [--preview <dir>]");
	return 2;
}
var preview = Array.IndexOf(args, "--preview") is var i and >= 0 && i + 1 < args.Length ? args[i + 1] : null;
try
{
	var r = DisplayFontBuildService.Generate(args[0], args[1], preview);
	foreach (var f in r.WrittenFiles)
	{
		Console.WriteLine($"geschrieben: {f}");
	}
	return 0;
}
catch (Exception e) when (e is IOException or InvalidDataException)
{
	Console.Error.WriteLine(e.Message);
	return 1;
}
