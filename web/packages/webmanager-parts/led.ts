// SPDX-License-Identifier: MIT
// The LED page: colour, brightness and pattern of the device's addressable LEDs
// (include/rtos/web/led_plugin.hpp, web/protocol/led.cs).
import { led } from "@protocol/ws-protocol";
import { $, Page, request, text } from "./shell";

let count = 1;
let busy = false;

const hex2 = (v: number) => v.toString(16).padStart(2, "0");

function show(r: led.ResponseLed.Payload): void {
	count = r.count;
	const select = $<HTMLSelectElement>("led-index");
	if (select.options.length !== count) {
		select.replaceChildren(...Array.from({ length: count }, (_, i) => new Option(`LED ${i + 1}`, String(i))));
	}
	select.value = String(r.index);
	$<HTMLInputElement>("led-color").value = `#${hex2(r.r)}${hex2(r.g)}${hex2(r.b)}`;
	$<HTMLInputElement>("led-brightness").value = String(r.brightness);
	$<HTMLSelectElement>("led-pattern").value = String(r.pattern);
	$<HTMLInputElement>("led-period").value = String(r.periodMs || 500);
	$<HTMLInputElement>("led-flashes").value = String(r.flashCount || 3);
	$("led-swatch").style.background = `rgb(${r.r},${r.g},${r.b})`;
	$("led-swatch").style.opacity = String(0.25 + (0.75 * r.brightness) / 255);
	text("led-brightness-value", `${Math.round((100 * r.brightness) / 255)} %`);
	syncPatternFields();
}

function syncPatternFields(): void {
	const p = Number($<HTMLSelectElement>("led-pattern").value);
	$("led-period-row").hidden = p === led.PatternKind.Solid;
	$("led-flashes-row").hidden = p !== led.PatternKind.Flashes;
	text("led-period-label", p === led.PatternKind.Flashes ? "Pause (ms)" : "Takt an/aus (ms)");
}

async function load(): Promise<void> {
	if (busy) return;
	try {
		const index = Number($<HTMLSelectElement>("led-index").value || 0);
		const view = await request((c) => led.RequestLed.encode({ index }, c));
		show(led.ResponseLed.decode(view, 0));
		text("led-note", "");
	} catch (e) {
		text("led-note", (e as Error).message);
	}
}

async function apply(): Promise<void> {
	const v = $<HTMLInputElement>("led-color").value;
	busy = true;
	try {
		const view = await request((c) => led.RequestSetLed.encode({
			index: Number($<HTMLSelectElement>("led-index").value || 0),
			r: parseInt(v.slice(1, 3), 16), g: parseInt(v.slice(3, 5), 16), b: parseInt(v.slice(5, 7), 16),
			brightness: Number($<HTMLInputElement>("led-brightness").value),
			pattern: Number($<HTMLSelectElement>("led-pattern").value) as led.PatternKind,
			periodMs: Math.min(65535, Math.max(20, Number($<HTMLInputElement>("led-period").value) || 500)),
			flashCount: Math.min(20, Math.max(1, Number($<HTMLInputElement>("led-flashes").value) || 3)),
		}, c));
		show(led.ResponseLed.decode(view, 0));
		text("led-note", "");
	} catch (e) {
		text("led-note", (e as Error).message);
	} finally {
		busy = false;
	}
}

function preset(rgb: string): void {
	$<HTMLInputElement>("led-color").value = rgb;
	void apply();
}

function bind(): void {
	for (const id of ["led-color", "led-brightness", "led-period", "led-flashes"]) {
		$<HTMLInputElement>(id).onchange = () => void apply();
	}
	$<HTMLInputElement>("led-brightness").oninput = () =>
		text("led-brightness-value", `${Math.round((100 * Number($<HTMLInputElement>("led-brightness").value)) / 255)} %`);
	$<HTMLSelectElement>("led-pattern").onchange = () => { syncPatternFields(); void apply(); };
	$<HTMLSelectElement>("led-index").onchange = () => void load();
	for (const b of document.querySelectorAll<HTMLButtonElement>("#led-presets button")) {
		b.onclick = () => preset(b.dataset.color!);
		b.style.background = b.dataset.color!;
	}
}

const html = `
  <section>
    <h2>LED</h2>
    <div class="row" style="margin-bottom:14px">
      <div id="led-swatch" class="real-color" style="width:56px;height:56px;border-radius:50%;border:1px solid var(--ui-color-border);background:#000"></div>
      <select id="led-index"><option value="0">LED 1</option></select>
    </div>
    <form onsubmit="return false">
      <label>Farbe<input id="led-color" class="real-color" type="color" value="#000000"></label>
      <label>Helligkeit <span id="led-brightness-value"></span><input id="led-brightness" type="range" min="0" max="255" value="255"></label>
      <label>Muster
        <select id="led-pattern">
          <option value="0">dauerhaft</option>
          <option value="1">blinken</option>
          <option value="2">Blitze</option>
        </select>
      </label>
      <label id="led-period-row" hidden><span id="led-period-label">Takt (ms)</span><input id="led-period" type="number" min="20" max="65535" step="10" value="500"></label>
      <label id="led-flashes-row" hidden>Blitze je Zyklus<input id="led-flashes" type="number" min="1" max="20" value="3"></label>
    </form>
    <span id="led-note" class="muted"></span>
  </section>
  <section>
    <h2>Schnellwahl</h2>
    <div id="led-presets" class="row">
      <button type="button" class="swatch real-color" data-color="#ff0000" title="Rot"></button>
      <button type="button" class="swatch real-color" data-color="#00ff00" title="Grün"></button>
      <button type="button" class="swatch real-color" data-color="#0000ff" title="Blau"></button>
      <button type="button" class="swatch real-color" data-color="#ffff00" title="Gelb"></button>
      <button type="button" class="swatch real-color" data-color="#00ffff" title="Cyan"></button>
      <button type="button" class="swatch real-color" data-color="#ff00ff" title="Magenta"></button>
      <button type="button" class="swatch real-color" data-color="#ffffff" title="Weiß"></button>
      <button type="button" class="swatch real-color" data-color="#000000" title="Aus"></button>
    </div>
  </section>`;

export const ledPage: Page = {
	name: "led", label: "LED", icon: "light", group: "Ein- und Ausgänge", description: "Farbe, Helligkeit und Muster der LEDs",
	html, bind, refresh: load,
	commands: [
		{ label: "Weiß", icon: "light", title: "LED weiß einschalten", run: () => preset("#ffffff") },
		{ label: "Aus", icon: "stop", title: "LED ausschalten", run: () => preset("#000000") },
	],
};
