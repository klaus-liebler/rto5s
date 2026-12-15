// SPDX-License-Identifier: MIT
// The system page: firmware, chip, memory, the flash layout with its update slots, confirm, restart
// (include/rtos/web/system_plugin.hpp, web/protocol/systeminfo.cs) and the update upload to
// POST /upload/update (include/rtos/web/update_upload.hpp).
import { systeminfo } from "@protocol/ws-protocol";
import { $, Page, cell, duration, hex, post, request, size, text } from "./shell";

const mac = (m: systeminfo.Mac6) => m.v.every((b) => b === 0) ? "–" : m.v.map((b) => b.toString(16).padStart(2, "0")).join(":");
const regionKinds = ["Bootloader", "Firmware-Slot", "Paket-Slot", "Boot-Record", "Daten", "Dateisystem"];
const slotStates: Record<number, [string, string]> = {
	[systeminfo.SlotState.Empty]: ["leer", "muted"],
	[systeminfo.SlotState.Valid]: ["gültig", "ok"],
	[systeminfo.SlotState.PendingVerify]: ["unbestätigt", "warn"],
	[systeminfo.SlotState.Invalid]: ["ungültig", "bad"],
	[systeminfo.SlotState.Incompatible]: ["passt nicht zur Firmware", "bad"],
	[systeminfo.SlotState.Fresh]: ["neu, startet beim Neustart", "warn"],
};

async function load(): Promise<void> {
	try {
		const view = await request((c) => systeminfo.RequestSystemData.encode({}, c));
		show(systeminfo.ResponseSystemData.decode(view, 0));
	} catch (e) {
		text("upload-note", (e as Error).message);
	}
}

function show(s: systeminfo.ResponseSystemData.Payload): void {
	text("fw-name", s.firmwareName);
	text("fw-version", s.firmwareVersion);
	text("fw-date", s.firmwareDate);
	text("fw-compat", s.compatId ? s.compatId.slice(0, 16) + "…" : "–");
	$("fw-compat").title = s.compatId;
	text("chip-model", s.chipModel);
	text("chip-rev", `v${Math.floor(s.chipRevision / 100)}.${s.chipRevision % 100}`);
	text("chip-cpu", `${s.chipCores} · ${s.cpuHz / 1e6} MHz`);
	text("chip-temp", Number.isFinite(s.chipTemperature) && s.chipTemperature > -100 ? `${s.chipTemperature.toFixed(1)} °C` : "–");
	text("uptime", duration(s.secondsUptime));
	text("epoch", s.secondsEpoch > 0 ? new Date(s.secondsEpoch * 1000).toLocaleString("de-DE") : "nicht gestellt");
	text("flash", size(s.flashSize));
	text("ram", `${size(s.internalRamUsed)} von ${size(s.internalRamSize)}`);
	text("psram", s.psramSize > 0 ? `${size(s.psramUsed)} von ${size(s.psramSize)}` : "–");
	text("mac-sta", mac(s.macAddressWifiSta));
	text("mac-ap", mac(s.macAddressWifiSoftap));
	$("pending").hidden = !s.firmwarePendingVerify;

	const body = $<HTMLTableSectionElement>("partitions");
	body.replaceChildren();
	for (const p of s.partitions) {
		const row = body.insertRow();
		cell(row, p.label + (p.running ? " ▶" : ""));
		cell(row, regionKinds[p.type] ?? String(p.type));
		cell(row, hex(p.offset), "num");
		cell(row, size(p.size), "num");
		cell(row, [p.appName, p.appVersion, p.appDate].filter(Boolean).join(" · ") || "–");
		const slot = p.type === 1 || p.type === 2;
		const [state, cls] = slot ? slotStates[p.state] ?? ["?", ""] : ["", ""];
		cell(row, state, cls);
	}
}

function bind(): void {
	$("confirm").onclick = async () => {
		try {
			const view = await request((c) => systeminfo.RequestConfirmFirmware.encode({}, c));
			const r = systeminfo.ResponseConfirmFirmware.decode(view, 0);
			text("upload-note", r.success ? "Firmware bestätigt" : "Bestätigen fehlgeschlagen");
		} catch (e) {
			text("upload-note", (e as Error).message);
		}
		void load();
	};
	$("restart").onclick = () => {
		if (!confirm("Gerät neu starten?")) return;
		// no answer: the device restarts half a second later
		post(systeminfo.RequestRestart.encode({}, 0));
		text("upload-note", "startet neu …");
	};
	$<HTMLFormElement>("upload").onsubmit = (e) => {
		e.preventDefault();
		const file = $<HTMLInputElement>("file").files?.[0];
		if (!file) return;
		const bar = $("progress");
		const xhr = new XMLHttpRequest();
		xhr.open("POST", "/upload/update");
		xhr.setRequestHeader("Content-Type", "application/octet-stream");
		xhr.upload.onprogress = (p) => {
			if (p.lengthComputable) bar.style.width = `${(100 * p.loaded) / p.total}%`;
		};
		xhr.onload = () => {
			let answer: { ok: boolean; error?: string; firmware?: boolean; package?: boolean } = { ok: false, error: `HTTP ${xhr.status}` };
			try { answer = JSON.parse(xhr.responseText); } catch { /* keep the status */ }
			if (answer.ok) {
				const what = [answer.firmware && "Firmware", answer.package && "Paket"].filter(Boolean).join(" und ");
				text("upload-note", `${what} übernommen${answer.firmware ? " – startet nach einem Neustart" : ""}`);
			} else {
				text("upload-note", `abgelehnt: ${answer.error}`);
				bar.style.width = "0";
			}
			void load();
		};
		xhr.onerror = () => { text("upload-note", "Übertragung abgebrochen"); bar.style.width = "0"; };
		text("upload-note", `lädt ${size(file.size)} …`);
		xhr.send(file);
	};
}

const html = `
  <div id="pending" class="banner" hidden>
    <span>Die Firmware läuft aus einem neuen Slot und ist noch nicht bestätigt: ohne Bestätigung startet das Gerät beim nächsten Neustart die vorige.</span>
    <button id="confirm">Firmware bestätigen</button>
  </div>
  <section>
    <h2>Firmware</h2>
    <dl>
      <dt>Name</dt><dd id="fw-name">–</dd>
      <dt>Version</dt><dd id="fw-version">–</dd>
      <dt>Erstellt</dt><dd id="fw-date">–</dd>
      <dt>Paket-Kennung</dt><dd id="fw-compat" class="muted">–</dd>
    </dl>
  </section>
  <section>
    <h2>Chip</h2>
    <dl>
      <dt>Modell</dt><dd id="chip-model">–</dd>
      <dt>Revision</dt><dd id="chip-rev">–</dd>
      <dt>Kerne · Takt</dt><dd id="chip-cpu">–</dd>
      <dt>Temperatur</dt><dd id="chip-temp">–</dd>
      <dt>Laufzeit</dt><dd id="uptime">–</dd>
      <dt>Uhrzeit</dt><dd id="epoch">–</dd>
    </dl>
  </section>
  <section>
    <h2>Speicher</h2>
    <dl>
      <dt>Flash</dt><dd id="flash">–</dd>
      <dt>RAM (statisch belegt)</dt><dd id="ram">–</dd>
      <dt>PSRAM</dt><dd id="psram">–</dd>
      <dt>MAC Station</dt><dd id="mac-sta">–</dd>
      <dt>MAC Zugangspunkt</dt><dd id="mac-ap">–</dd>
    </dl>
  </section>
  <section class="wide">
    <h2>Flash-Aufteilung</h2>
    <table>
      <thead><tr><th>Bereich</th><th>Art</th><th class="num">Start</th><th class="num">Größe</th><th>Inhalt</th><th>Zustand</th></tr></thead>
      <tbody id="partitions"><tr><td colspan="6" class="muted">–</td></tr></tbody>
    </table>
  </section>
  <section class="wide">
    <h2>Update</h2>
    <form id="upload">
      <label>Update-Datei (Firmware, Paket oder beides)<input id="file" type="file" accept=".upd,.bin,application/octet-stream" required></label>
      <div class="bar"><div id="progress"></div></div>
      <div class="row"><button type="submit">Hochladen</button><button id="restart" type="button" class="secondary">Neu starten</button><span id="upload-note" class="muted"></span></div>
    </form>
  </section>`;

export const systemPage: Page = {
	name: "system", label: "System", icon: "chip", group: "Gerät", description: "Firmware, Chip, Speicher, Flash-Aufteilung, Update",
	html, bind, refresh: load,
	commands: [
		{ label: "Update hochladen", icon: "download", title: "Die gewählte Update-Datei hochladen", target: "upload" },
		{ label: "Neu starten", icon: "reset", title: "Gerät neu starten", target: "restart" },
	],
};
