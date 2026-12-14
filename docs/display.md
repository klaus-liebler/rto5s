# Display, menu and dashboard

Small displays with one button: `rtos/display` draws, `rtos/devices/ssd1306.hpp` drives an OLED,
`rtos/devices/st7789.hpp` a colour TFT,
`rtos/ui` puts a settings menu and a dashboard behind a single button.

## Fonts (`rtos/display/font.hpp`)

Fonts are generated before the build by FirmwareBuilder.DisplayFonts (C#, in
`tools/builder/firmware_builder_common`) from a `display_fonts.json` (see `fonts/README.md`):

- text from a TTF/OTF font in the code point ranges asked for, with kerning (HarfBuzz),
- symbols from icon libraries, only those named: SVG directories (pixelarticons) or icon fonts
  (Font Awesome). They get code points in the Private Use Area and macros (`G_WIFI`) in
  `display_symbols.hpp`, string literals that concatenate: `"%d " G_ZAP`,
- the bitmaps in the display controller's memory layout (`Column8` = SSD1306 pages, `Row1`, `Row4`
  anti-aliased) and already turned for the mounting (`rotation`), so that drawing copies rectangles.

rto5s carries `fonts::sans_16` (Liberation Sans 14 px in 16 px lines, Latin-1, euro sign, 32 symbols).

## Drawing (`rtos/display/canvas.hpp`)

`MonoFramebuffer<W, H>` holds the picture in page layout and remembers the changed columns of every
page; `Canvas<Framebuffer, Rotation>` draws in the reader's coordinates (text with kerning, aligned
and clipped in a box, rectangles, inverted areas) for every mounting. The font's rotation must match.

## SSD1306 (`rtos/devices/ssd1306.hpp`)

`Ssd1306<I2cBus, Config>`: initialisation after the application note, `flush()` sends only the changed
columns of changed pages (a value that changes costs a few bytes, not 1 KB), `scroll_to()` sets the
start line (hardware scrolling).

## ST7789 (`rtos/devices/st7789.hpp`)

`St7789<Spi, Pins, Config>` for the Sitronix ST7789V on the 4-line serial interface (datasheet V1.6):
the picture stays a 1-bit `MonoFramebuffer`, so canvas, fonts, menu and dashboard are the same as on
the OLED, and `flush(fb, colors)` sends the changed columns of every changed band of 8 rows in two
RGB565 colours (COLMOD 55h). `init()` waits as the datasheet says (SWRESET: 120 ms in sleep before
SLPOUT, SLPOUT: 5 ms) and fills the panel before DISPON, because the frame memory holds random data
after power-up. `define_scroll()`/`scroll_to()` are VSCRDEF (33h, TFA + VSA + BFA = 320) and VSCSAD
(37h). `Config` has the panel size, its offset in the 240 x 320 frame memory, MADCTL and INVON (IPS).

SPI: the ST7789 samples SDA on the rising edge of SCL and resets its bit counter at every falling edge
of CSX. Modules without a CS pin tie CSX low, so nothing ever resynchronises it; they work in SPI mode 3
(SCL idles high), as the ESP-IDF driver (espidf-components-lcd) does. SCL write cycle at least 66 ns: 12.5 MHz from
the 100 MHz kernel clock.

## Colour (`rtos/display/color.hpp`)

`Rgb565Framebuffer<W, H>` is a target of the same `Canvas`: `Ink::On` draws in its `pen`, `Ink::Off` in
its `paper`, so text and rectangles need nothing new. The pixels are stored as they go over the wire
(big-endian), and only a pixel that changes its value widens the dirty rectangle, which
`St7789::flush(fb)` sends: an animation that clears and redraws every frame sends only what moved.
240 x 240 take 115 KB of RAM (`.bss`: every member starts at zero). On such a canvas `render3d` fills
each polygon in its `Scene::paint` colour scaled by its brightness instead of dithering. Fonts in the 4 bpp format
`Row4` (`sans_30`, `title_48`) are mixed with what is under them: smooth edges. Rows that were
cleared and drawn again the same are not sent (a checksum per row of what was sent).

Hardware scrolling: `Rgb565Framebuffer<240, 240, 320>` holds the whole frame memory, and `scroll(fixed,
ring, offset)` maps the canvas rows below a fixed top area into a ring of memory rows, as VSCRDEF/VSCSAD
do on the panel (`Menu::first_line()` tells where the list starts): the lines still shown stay where they
are in memory, only the new line is sent. (The demo now uses the menu's line backend below instead.)

## Without a frame buffer: draw list and bands (`rtos/display/draw_list.hpp`)

A 240 x 240 RGB565 frame buffer takes 115 KB, 150 KB with the scrolling rows. `DrawList<W, H>` has the
drawing interface of `Canvas` but keeps the elements instead of pixels: rectangles, text (a copy of the
string), the polygons and lines of `render3d` (`fill_convex()` and `line()` record into a canvas that
has `convex()`/`line()`). `clear()` starts a new list. The pens are `target().pen` / `target().paper`, as
on the colour frame buffer, so the menu, the dashboard and the 3D intro draw on it unchanged.

`BandRenderer<W, H, Band, MemoryRows>` renders the list band by band (10 rows: 4.8 KB) into two strips
and hands them to the panel (`write_rows(memory_row, rows, bytes)`, `wait()`). Which bands changed is
known without rendering: each band has a hash of the elements that touch it, in coordinates relative to
the band and clipped to it; only a band whose hash differs from the one last sent to the same frame
memory rows is rendered and sent. With `Scroll{fixed, ring, offset}` the bands below the fixed area lie
in the ring of memory rows (fixed, ring and offset multiples of the band height), as with the frame
buffer above: a list moved by a line sends three bands.

The ST7789 driver sends the rows in the background when its bus is an `AsyncSpiWriter`
(`start_write()`, `wait_write()`): the SPI master's `start_dma_write<Dma>()` feeds the TX FIFO from a
GPDMA channel (H5) or a DMA stream (H7) and the SPI's end-of-transfer interrupt (`finish_dma_write()`)
wakes the thread. Every command waits for the last rows first: D/CX must not change while pixels are
still going out (regression test `St7789.BandsGoOutInTheBackgroundAndTheNextCommandWaits`). The strips
must lie where the DMA reaches them (`RTOS_DMA_BUFFER`). In the demo the UI thread renders the next
band while the previous one goes out and sleeps until it is: the intro runs at 32 frames/s on the
NUCLEO-H563ZI (with the frame buffer and polled SPI: 19), the UI thread asleep for 44 % of it.

## The menu on a TFT: a line backend (`rtos/ui/menu_lines.hpp`)

On a TFT the menu does not draw a picture: `Menu::render(writer)` tells a `MenuLineWriter` exactly which
line changed (the ESP-IDF original's line writer): after a short press the line that loses the selection
and the one that gets it plus the title (it shows the position, e.g. "8/33"); when the list moves by a
line, the line that comes into view first, then `show(top, glide)`; everything only for a new folder,
an editor, a jump (from "Back" to the first line) or after `invalidate()`. `Menu::draw()` stays for
canvases (the OLED).

`TftMenuLines<Panel, W, H, Band>` keeps the lines in the frame memory: the title is the fixed top area
(VSCRDEF TFA = one line), the list lines lie in a ring of whole lines below it (nine of 30 rows on the
ST7789: VSA = 270, the last 20 rows fixed and not shown), list line i in slot i mod 9. A line is
rendered band by band (10 rows) straight from the 4 bpp glyph bitmaps with 16 colours computed per line
for text and value over the background, into the same two strips the band renderer uses, and sent by
DMA while the next band is rendered. A step of one line glides in six VSCSAD steps. The dashboard and the
intro use the same scrolling area with offset 0 (`home()`); the demo invalidates the other side when the
screen changes.

The dashboard and the menu take their colours from a `ui::Theme` (`rtos/ui/theme.hpp`, members
`Dashboard::theme`, `Menu::theme`): title bars in accent colours one after the other, an alert in red,
labels dimmer than values, the selected menu line highlighted. On a monochrome canvas the theme has no
effect.

## 3D on a monochrome display (`rtos/display/render3d.hpp`)

Flat-shaded polygons (Lambert, a light in view space), drawn far to near (painter's algorithm), the
brightness as 4 x 4 Bayer dithering, optional outlines. `Scene::quad_facing` takes the corners in any
order and an outward direction; `Back::Only` draws only the inside of a face, so an open box is drawn
in three layers: inside, contents, outside. The demo's start animation
(`apps/display_demo/intro.hpp`) is computed frame by frame: a few KB of code instead of stored frames.

## One button (`rtos/ui`)

- `Button`: debounced; `Short` on release before 400 ms, `Long` once the button was held 400 ms.
- `Menu`: folders, and an editor per kind of setting: `BoolItem`, `NumberItem` (limits, step, decimal
  places, unit), `ChoiceItem` (one of several), `ConfirmItem` ("Sure? Yes"), `ActionItem`, `InfoItem`
  (live value). In a list a short press moves on, a long press opens/edits/runs; while editing a short
  press changes the value, a long press takes it. Every list ends with "Back"; leaving a folder selects the parent's "Back". New values reach the
  application through hooks; `NvsSave` stores them with `rtos::storage::Nvs`.
- `Dashboard`: tiles (symbol, title, "label value" lines, `alert()` outlines the title). A display of
  200 x 200 pixels or more shows 2 x 2 tiles, a wide one 2, a small one one tile per page.
- `NetworkTile<Stack>` (`rtos/ui/network_tile.hpp`): the IPv4 address of every interface (or "no
  link", "checking", "DHCP ...") and the mDNS name.
- `Ui`: dashboard and menu: short press turns the page, long press opens the menu; leaving the menu or
  a minute without a press returns to the dashboard (an unfinished edit is dropped).

## Demo on the NUCLEO-H743ZI or NUCLEO-H563ZI

`apps/display_demo/main.cpp` (target `h743_display_demo`, preset `nucleo-h743`: HSI clock, LQFP144;
or target `fcu_display_demo`, preset `nucleo-h563`: FCU revision 0) shows three dashboard pages (system, button counts, a climate tile with an alarm) and a
settings menu (display invert and contrast, a set point, a mode, the alarm, a confirmed reset of the
counts, an info line).

| OLED pin | NUCLEO-H743ZI(2) / NUCLEO-H563ZI | |
|---|---|---|
| VCC | 3V3 | |
| GND | GND | |
| SCL | PB8 (Arduino D15) | I2C1, 400 kHz |
| SDA | PB9 (Arduino D14) | |

Without an SSD1306 the demo drives an ST7789 240 x 240 in colour (it has no MISO to be asked) through
a draw list and the menu's line backend (no frame buffer, the pixel rows by DMA: SPI1 TX on GPDMA1
channel 0 / DMA1 stream 0) with the
large font `sans_30` and one tile per page (`Ui` takes the grid; a short press turns the page):

| TFT pin | NUCLEO-H743ZI(2) / NUCLEO-H563ZI | |
|---|---|---|
| VCC, GND | 3V3, GND | |
| SCL | PA5 (Arduino D13) | SPI1 SCK, mode 3, 12.5 MHz |
| SDA | PB5 (Arduino D11) | SPI1 MOSI |
| DC | PD15 (Arduino D9) | |
| RES | PD14 (Arduino D10) | |
| BLK | open or 3V3 | backlight |

The button is B1 USER (PC13). The level read at start counts as "released", so the demo works with
either polarity. The display is looked for at 0x3C, then 0x3D. The console (ST-LINK VCP, 115200 Bd)
reports the display found and every button event.

    cmake --preset nucleo-h743
    cmake --build --preset nucleo-h743 --target h743_display_demo
    STM32_Programmer_CLI -c port=SWD mode=UR -w build/nucleo-h743/apps/stm32h743/h743_display_demo.elf -v -rst

For the NUCLEO-H563ZI: preset `nucleo-h563`, target `fcu_display_demo`, image
`build/nucleo-h563/apps/fcu_display_demo.elf`.

## Tests

- [display_test.cpp](../tests/display_test.cpp) (27 cases): text on the baseline, UTF-8, kerning,
  replacement glyphs, every mounting, clipping and alignment, changed columns per page; SSD1306 and
  ST7789 against recording buses (init sequences with the datasheet's waits, only changed columns,
  bands and rectangles go out, the scrolled list in the frame memory ring), RGB565 dirty rectangles,
  4-bit fonts, the 3D renderer, draw lists against a frame buffer.
- [ui_test.cpp](../tests/ui_test.cpp) (13 cases): the button (short, long, glitches), the menu with
  one button, editors and confirmations, the dashboard pages, the TFT line backend.
