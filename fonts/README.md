# Display fonts

Sources of the fonts in `include/rtos/display/fonts/` (generated, checked in so that rto5s builds without
the C# builder):

- `display_fonts.json`: which fonts, sizes, code points, symbols, memory layout and mounting rotation.
- `LiberationSans-*.ttf`: Liberation Sans (SIL Open Font License 1.1, `LiberationSans-LICENSE`), metrics
  of Arial.
- `pixelarticons/`: the symbols used, from [pixelarticons](https://pixelarticons.com) (MIT, `pixelarticons/LICENSE`).
  Add a symbol: copy its SVG here, add its name to `display_fonts.json`, regenerate.

Regenerate (FirmwareBuilder.DisplayFonts in `C:\repos\rto5s\tools\builder\firmware_builder_common`):

    dotnet run --project <firmware_builder_common>/src/FirmwareBuilder.DisplayFonts.Cli -- fonts/display_fonts.json include/rtos/display/fonts --preview build/fonts
    dotnet run --project <firmware_builder_common>/src/FirmwareBuilder.DisplayFonts.Cli -- tests/display/display_fonts.json tests/display

`--preview` writes a PNG per font to check the glyphs before flashing. Firmware that has its own builder
(the FCU) generates its fonts in a build step from its own `display_fonts.json`.
