// SPDX-License-Identifier: MIT
// The web manager: Wi-Fi set-up (wifimanager) and system view with update (systeminfo) over the
// device's WebSocket (/ws, BestBinaryBuffers frames from web/protocol/*.cs); update files go to
// POST /upload/update (rtos/web/update_upload.hpp).
import {
	FLAG_ERROR,
	HEADER_SIZE,
	decodeError,
	readHeader,
	systeminfo,
	wifimanager,
} from "@protocol/ws-protocol";

const $ = <T extends HTMLElement = HTMLElement>(id: string) => document.getElementById(id) as T;
const text = (id: string, value: string) => { $(id).textContent = value; };

// ---- WebSocket with request/response correlation ------------------------------------------------
type Waiter = { resolve: (v: DataView) => void; reject: (e: Error) => void; timer: number };
let ws: WebSocket | null = null;
let nextCorrelation = 1;
const waiting = new Map<number, Waiter>();
let retryMs = 250;

function connect(): void {
	ws = new WebSocket(`${location.protocol === "https:" ? "wss" : "ws"}://${location.host}/ws`);
	ws.binaryType = "arraybuffer";
	ws.onopen = () => {
		retryMs = 250;
		setConnected(true);
		void refresh();
	};
	ws.onclose = () => {
		setConnected(false);
		for (const [, w] of waiting) { clearTimeout(w.timer); w.reject(new Error("Verbindung getrennt")); }
		waiting.clear();
		setTimeout(connect, retryMs);
		retryMs = Math.min(retryMs * 2, 4000);
	};
	ws.onmessage = (e) => {
		const view = new DataView(e.data as ArrayBuffer);
		if (view.byteLength < HEADER_SIZE) return;
		const h = readHeader(view);
		const w = waiting.get(h.correlationId);
		if (!w) return;
		waiting.delete(h.correlationId);
		clearTimeout(w.timer);
		if (h.flags & FLAG_ERROR) w.reject(new Error(decodeError(view).message));
		else w.resolve(view);
	};
}

function setConnected(on: boolean): void {
	const c = $("conn");
	c.textContent = on ? "verbunden" : "getrennt";
	c.className = `pill ${on ? "on" : "off"}`;
}

/// Sends a request built by `encode(correlationId)`, resolves with the answer frame.
function request(encode: (correlation: number) => Uint8Array, timeoutMs = 8000): Promise<DataView> {
	return new Promise((resolve, reject) => {
		if (!ws || ws.readyState !== WebSocket.OPEN) { reject(new Error("nicht verbunden")); return; }
		const id = nextCorrelation;
		nextCorrelation = nextCorrelation >= 0xFFFF ? 1 : nextCorrelation + 1;
		const timer = window.setTimeout(() => { waiting.delete(id); reject(new Error("keine Antwort")); }, timeoutMs);
		waiting.set(id, { resolve, reject, timer });
		ws.send(encode(id));
	});
}

// ---- formatting ---------------------------------------------------------------------------------
const ip = (v: number) => v === 0 ? "–" : [v & 255, (v >>> 8) & 255, (v >>> 16) & 255, v >>> 24].join(".");
const mac = (m: systeminfo.Mac6) => m.v.every((b) => b === 0) ? "–" : m.v.map((b) => b.toString(16).padStart(2, "0")).join(":");
const hex = (v: number) => "0x" + v.toString(16).padStart(6, "0");
function size(v: number): string {
	if (v >= 1 << 20 && v % (1 << 20) === 0) return `${v >> 20} MiB`;
	if (v >= 1024) return `${(v / 1024).toLocaleString("de-DE", { maximumFractionDigits: 1 })} KiB`;
	return `${v} B`;
}
function duration(s: number): string {
	const d = Math.floor(s / 86400), h = Math.floor(s / 3600) % 24, m = Math.floor(s / 60) % 60;
	return d > 0 ? `${d} d ${h} h` : h > 0 ? `${h} h ${m} min` : `${m} min ${s % 60} s`;
}
const securityNames = ["offen", "WEP", "WPA", "WPA2", "WPA3", "WPA2/WPA3", "802.1X"];
const stationStates: Record<number, [string, string]> = {
	[wifimanager.StationState.Idle]: ["nicht eingerichtet", "muted"],
	[wifimanager.StationState.Connecting]: ["verbindet …", "warn"],
	[wifimanager.StationState.Connected]: ["verbunden", "ok"],
	[wifimanager.StationState.Failed]: ["fehlgeschlagen", "bad"],
};
const regionKinds = ["Bootloader", "Firmware-Slot", "Paket-Slot", "Boot-Record", "Daten", "Dateisystem"];
const slotStates: Record<number, [string, string]> = {
	[systeminfo.SlotState.Empty]: ["leer", "muted"],
	[systeminfo.SlotState.Valid]: ["gültig", "ok"],
	[systeminfo.SlotState.PendingVerify]: ["unbestätigt", "warn"],
	[systeminfo.SlotState.Invalid]: ["ungültig", "bad"],
	[systeminfo.SlotState.Incompatible]: ["passt nicht zur Firmware", "bad"],
	[systeminfo.SlotState.Fresh]: ["neu, startet beim Neustart", "warn"],
};

function cell(row: HTMLTableRowElement, value: string, cls = ""): HTMLTableCellElement {
	const td = row.insertCell();
	td.textContent = value;
	if (cls) td.className = cls;
	return td;
}

// ---- Wi-Fi --------------------------------------------------------------------------------------
async function loadNetwork(scan: boolean): Promise<void> {
	if (scan) text("scan-note", "sucht … (das Gerät verlässt dafür kurz seinen Kanal)");
	try {
		const view = await request((c) => wifimanager.RequestNetworkInformation.encode({ forceNewSearch: scan }, c), scan ? 15000 : 8000);
		showNetwork(wifimanager.ResponseNetworkInformation.decode(view, 0));
		text("scan-note", "");
	} catch (e) {
		text("scan-note", (e as Error).message);
	}
}

function showNetwork(n: wifimanager.ResponseNetworkInformation.Payload): void {
	text("title", n.hostname || "Gerät");
	const [state, cls] = stationStates[n.staState] ?? ["?", ""];
	text("sta-ssid", n.ssidSta || "–");
	$("sta-state").textContent = state;
	$("sta-state").className = cls;
	text("sta-ip", ip(n.ipSta));
	text("sta-mask", ip(n.netmaskSta));
	text("sta-gw", ip(n.gatewaySta));
	text("sta-rssi", n.isConnectedSta ? `${n.rssiSta} dBm` : "–");
	$<HTMLButtonElement>("disconnect").disabled = n.ssidSta === "";
	text("ap-ssid", n.apActive ? n.ssidAp : "geschlossen");
	text("ap-pass", n.apActive ? (n.passwordAp || "(offen)") : "–");
	text("ap-channel", n.apActive ? String(n.apChannel) : "–");
	text("ap-stations", n.apActive ? String(n.apStations) : "–");
	text("ap-ip", n.apActive ? ip(n.ipAp) : "–");
	text("ap-closes", n.apActive && n.apClosesInS > 0 ? duration(n.apClosesInS) : "–");

	const body = $<HTMLTableSectionElement>("scan");
	body.replaceChildren();
	const seen = new Set<string>();
	const list = [...n.accesspoints].sort((a, b) => b.rssi - a.rssi).filter((a) => a.ssid && !seen.has(a.ssid) && seen.add(a.ssid));
	for (const a of list) {
		const row = body.insertRow();
		row.className = "pick";
		cell(row, a.ssid);
		cell(row, securityNames[a.authMode] ?? "?");
		cell(row, String(a.primaryChannel), "num");
		cell(row, `${a.rssi} dBm`, "num");
		row.onclick = () => {
			$<HTMLInputElement>("ssid").value = a.ssid;
			$<HTMLInputElement>("password").focus();
		};
	}
	if (list.length === 0) {
		const row = body.insertRow();
		cell(row, "keine Netze gefunden").colSpan = 4;
	}
}

$<HTMLFormElement>("connect").onsubmit = async (e) => {
	e.preventDefault();
	const ssid = $<HTMLInputElement>("ssid").value;
	const password = $<HTMLInputElement>("password").value;
	text("connect-note", "verbindet …");
	try {
		const view = await request((c) => wifimanager.RequestWifiConnect.encode({ ssid, password }, c), 30000);
		const r = wifimanager.ResponseWifiConnect.decode(view, 0);
		text("connect-note", r.success
			? `verbunden, IP ${ip(r.ip)} – das Gerät ist jetzt auch unter dieser Adresse erreichbar`
			: "Verbindung fehlgeschlagen: Name oder Passwort prüfen");
		$<HTMLInputElement>("password").value = "";
	} catch (err) {
		text("connect-note", (err as Error).message);
	}
	void loadNetwork(false);
};

$("disconnect").onclick = async () => {
	if (!confirm("Netz trennen und Zugangsdaten vergessen? Der Einrichtungs-Zugangspunkt öffnet wieder.")) return;
	try {
		await request((c) => wifimanager.RequestWifiDisconnect.encode({}, c));
	} catch (err) {
		text("connect-note", (err as Error).message);
	}
	void loadNetwork(false);
};
$("rescan").onclick = () => void loadNetwork(true);

// ---- system -------------------------------------------------------------------------------------
async function loadSystem(): Promise<void> {
	try {
		const view = await request((c) => systeminfo.RequestSystemData.encode({}, c));
		showSystem(systeminfo.ResponseSystemData.decode(view, 0));
	} catch (e) {
		text("upload-note", (e as Error).message);
	}
}

function showSystem(s: systeminfo.ResponseSystemData.Payload): void {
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

$("confirm").onclick = async () => {
	try {
		const view = await request((c) => systeminfo.RequestConfirmFirmware.encode({}, c));
		const r = systeminfo.ResponseConfirmFirmware.decode(view, 0);
		text("upload-note", r.success ? "Firmware bestätigt" : "Bestätigen fehlgeschlagen");
	} catch (e) {
		text("upload-note", (e as Error).message);
	}
	void loadSystem();
};

$("restart").onclick = () => {
	if (!confirm("Gerät neu starten?")) return;
	// no answer: the device restarts half a second later
	if (ws && ws.readyState === WebSocket.OPEN) ws.send(systeminfo.RequestRestart.encode({}, 0));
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
		void loadSystem();
	};
	xhr.onerror = () => { text("upload-note", "Übertragung abgebrochen"); bar.style.width = "0"; };
	text("upload-note", `lädt ${size(file.size)} …`);
	xhr.send(file);
};

// ---- pages --------------------------------------------------------------------------------------
let page = "wifi";
for (const b of document.querySelectorAll<HTMLButtonElement>("nav button")) {
	b.onclick = () => {
		page = b.dataset.page!;
		for (const o of document.querySelectorAll<HTMLButtonElement>("nav button")) o.classList.toggle("active", o === b);
		$("page-wifi").hidden = page !== "wifi";
		$("page-system").hidden = page !== "system";
		void refresh();
	};
}

async function refresh(): Promise<void> {
	if (page === "wifi") await loadNetwork(false);
	else await loadSystem();
}
setInterval(() => { if (ws?.readyState === WebSocket.OPEN) void refresh(); }, 5000);
connect();
