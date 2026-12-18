<!-- SPDX-License-Identifier: MIT -->
# Web apps of rto5s

npm workspace: `apps/*` are the web apps the firmware embeds, `packages/*` what they share.

The application window (title bar, workspace switcher with ribbon, status bar, dialogs, icons) and
design system is `@klaus-liebler/ui-shell` from
[npm-packages](https://github.com/klaus-liebler/npm-packages). `packages/webmanager-parts` links it
with `file:`, so clone npm-packages next to rto5s:

    git clone https://github.com/klaus-liebler/npm-packages ../npm-packages

- `packages/vite-firmware-single-file`: Vite plugin, one `index.html` with JS and CSS inlined,
  minified (Lit templates included) and Brotli-compressed as `index.html.br`.
- `packages/webmanager-parts`: a device web app in that window (WebSocket to the web manager,
  `include/rtos/web/manager.hpp`; every page a workspace with its ribbon commands) and the pages of
  its plugins: `wifiPage`, `systemPage` (with the update upload), `ledPage`. An app composes the
  pages it needs.
- `apps/fcu_net`: the page of `fcu_net` (apps/net).
- `apps/webmanager`: Wi-Fi and system pages (apps/esp32s3/webmanager.cpp).
- `apps/esp32s3_io`: LED, Wi-Fi and system pages (apps/esp32s3/io_demo.cpp).

The builder builds them (docs/build-pipeline.md):

    dotnet run --project tools/builder/rto5s_builder -- BuildWebApps --preset arm-h743

A new app: a directory under `apps/` with `package.json`, `index.html` and `vite.config.ts`
(as `apps/fcu_net`), a line in `Steps.WebApps` (tools/builder/rto5s_builder/Program.cs), and
`rtos_generated(<target> web/apps/<app> EMBED)` in the firmware's CMakeLists.txt.
