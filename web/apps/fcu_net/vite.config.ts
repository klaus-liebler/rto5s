// SPDX-License-Identifier: MIT
// The builder (tools/builder/rto5s_builder, BuildWebApps) runs "vite build --outDir <dir> --emptyOutDir";
// the plugin writes index.html.br there.
import { defineConfig } from "vite";
import { singleFileFirmwareAssetPlugin } from "@rto5s/vite-firmware-single-file";

export default defineConfig({
	plugins: [singleFileFirmwareAssetPlugin("index.html.br")],
});
