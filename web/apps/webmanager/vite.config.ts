// SPDX-License-Identifier: MIT
// The builder (tools/builder/rto5s_builder, BuildWebApps) runs "vite build --outDir <dir> --emptyOutDir"
// with RTO5S_PROTOCOL_DIR set to the generated WebSocket protocol (ws-protocol.ts, from
// web/protocol/*.cs); the plugin writes index.html.br.
import { defineConfig } from "vite";
import { singleFileFirmwareAssetPlugin } from "@rto5s/vite-firmware-single-file";

const protocol = process.env.RTO5S_PROTOCOL_DIR;
if (!protocol) throw new Error("RTO5S_PROTOCOL_DIR is not set: build through the builder (BuildWebApps)");

export default defineConfig({
	resolve: { alias: { "@protocol": protocol } },
	plugins: [singleFileFirmwareAssetPlugin("index.html.br")],
});
