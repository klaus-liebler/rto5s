// SPDX-License-Identifier: MIT
// The Wi-Fi page: the station's connection, the set-up access point, scan and join
// (include/rtos/web/wifi_manager.hpp, web/protocol/wifimanager.cs).
import { wifimanager } from "@protocol/ws-protocol";
import { $, Page, cell, duration, ip, request, text } from "./shell";

const securityNames = ["offen", "WEP", "WPA", "WPA2", "WPA3", "WPA2/WPA3", "802.1X"];
const stationStates: Record<number, [string, string]> = {
	[wifimanager.StationState.Idle]: ["nicht eingerichtet", "muted"],
	[wifimanager.StationState.Connecting]: ["verbindet …", "warn"],
	[wifimanager.StationState.Connected]: ["verbunden", "ok"],
	[wifimanager.StationState.Failed]: ["fehlgeschlagen", "bad"],
};

async function load(scan: boolean): Promise<void> {
	if (scan) text("scan-note", "sucht … (das Gerät verlässt dafür kurz seinen Kanal)");
	try {
		const view = await request((c) => wifimanager.RequestNetworkInformation.encode({ forceNewSearch: scan }, c), scan ? 15000 : 8000);
		show(wifimanager.ResponseNetworkInformation.decode(view, 0));
		text("scan-note", "");
	} catch (e) {
		text("scan-note", (e as Error).message);
	}
}

function show(n: wifimanager.ResponseNetworkInformation.Payload): void {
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

function bind(): void {
	$<HTMLFormElement>("connect").onsubmit = async (e) => {
		e.preventDefault();
		const ssid = $<HTMLInputElement>("ssid").value;
		const password = $<HTMLInputElement>("password").value;
		text("connect-note", "verbindet …");
		try {
			const view = await request((c) => wifimanager.RequestWifiConnect.encode({ ssid, password }, c), 40000);  // longer than the device's connect_timeout_ms (30 s)
			const r = wifimanager.ResponseWifiConnect.decode(view, 0);
			text("connect-note", r.success
				? `verbunden, IP ${ip(r.ip)} – das Gerät ist jetzt auch unter dieser Adresse erreichbar`
				: "Verbindung fehlgeschlagen: Name oder Passwort prüfen");
			$<HTMLInputElement>("password").value = "";
		} catch (err) {
			text("connect-note", (err as Error).message);
		}
		void load(false);
	};
	$("disconnect").onclick = async () => {
		if (!confirm("Netz trennen und Zugangsdaten vergessen? Der Einrichtungs-Zugangspunkt öffnet wieder.")) return;
		try {
			await request((c) => wifimanager.RequestWifiDisconnect.encode({}, c));
		} catch (err) {
			text("connect-note", (err as Error).message);
		}
		void load(false);
	};
	$("rescan").onclick = () => void load(true);
}

const html = `
  <section>
    <h2>Verbindung</h2>
    <dl>
      <dt>Netz</dt><dd id="sta-ssid">–</dd>
      <dt>Zustand</dt><dd id="sta-state">–</dd>
      <dt>IP-Adresse</dt><dd id="sta-ip">–</dd>
      <dt>Netzmaske</dt><dd id="sta-mask">–</dd>
      <dt>Gateway</dt><dd id="sta-gw">–</dd>
      <dt>Signal</dt><dd id="sta-rssi">–</dd>
    </dl>
    <div class="row" style="margin-top:12px"><button id="disconnect" class="secondary" disabled>Trennen und vergessen</button></div>
  </section>
  <section>
    <h2>Einrichtungs-Zugangspunkt</h2>
    <dl>
      <dt>Name (SSID)</dt><dd id="ap-ssid">–</dd>
      <dt>Passwort</dt><dd id="ap-pass">–</dd>
      <dt>Kanal</dt><dd id="ap-channel">–</dd>
      <dt>Verbundene Geräte</dt><dd id="ap-stations">–</dd>
      <dt>IP-Adresse</dt><dd id="ap-ip">–</dd>
      <dt>Schließt in</dt><dd id="ap-closes">–</dd>
    </dl>
  </section>
  <section class="wide">
    <h2>Netze in Reichweite</h2>
    <table>
      <thead><tr><th>Name</th><th>Sicherheit</th><th class="num">Kanal</th><th class="num">Signal</th></tr></thead>
      <tbody id="scan"><tr><td colspan="4" class="muted">–</td></tr></tbody>
    </table>
    <div class="row" style="margin-top:12px"><button id="rescan" class="secondary">Neu suchen</button><span id="scan-note" class="muted"></span></div>
  </section>
  <section class="wide">
    <h2>Mit Netz verbinden</h2>
    <form id="connect">
      <label>Name (SSID)<input id="ssid" maxlength="32" required autocomplete="off"></label>
      <label>Passwort<input id="password" type="password" maxlength="63" autocomplete="off"></label>
      <div class="row"><button type="submit">Verbinden</button><span id="connect-note" class="muted"></span></div>
    </form>
  </section>`;

export const wifiPage: Page = {
	name: "wifi", label: "WLAN", icon: "wifi", group: "Gerät", description: "Netz suchen, verbinden, Zugangspunkt",
	html, bind, refresh: () => load(false),
	commands: [
		{ label: "Neu suchen", icon: "network", title: "Nach WLAN-Netzen suchen", target: "rescan" },
		{ label: "Trennen", icon: "logout", title: "Netz trennen und vergessen", target: "disconnect" },
	],
};
