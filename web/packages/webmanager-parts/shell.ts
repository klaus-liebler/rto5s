// SPDX-License-Identifier: MIT
// The shell of a device web app: the WebSocket to the device's web manager (/ws, BestBinaryBuffers
// frames from web/protocol/*.cs) with request/response correlation, the header with the pages'
// navigation and the connection state, and the pages an app composes:
//
//   import { start } from "@rto5s/webmanager-parts";
//   import { wifiPage } from "@rto5s/webmanager-parts/wifi";
//   start([wifiPage, systemPage]);      // the first page is shown first
//
// The app's index.html has <header> with #title, <nav id="nav"> and #conn, and imports style.css.
import { FLAG_ERROR, HEADER_SIZE, decodeError, readHeader } from "@protocol/ws-protocol";

export const $ = <T extends HTMLElement = HTMLElement>(id: string) => document.getElementById(id) as T;
export const text = (id: string, value: string) => { $(id).textContent = value; };

/// A page: its markup (a <main> is made around it), its handlers (bind, once, after the markup is in
/// the document) and what it loads when it is shown and every 5 s while it is.
export interface Page {
	name: string;
	label: string;
	html: string;
	bind(): void;
	refresh(): Promise<void>;
}

// ---- WebSocket with request/response correlation ------------------------------------------------
type Waiter = { resolve: (v: DataView) => void; reject: (e: Error) => void; timer: number };
let ws: WebSocket | null = null;
let nextCorrelation = 1;
const waiting = new Map<number, Waiter>();
let retryMs = 250;
let current: Page | null = null;

function connect(): void {
	ws = new WebSocket(`${location.protocol === "https:" ? "wss" : "ws"}://${location.host}/ws`);
	ws.binaryType = "arraybuffer";
	ws.onopen = () => {
		retryMs = 250;
		setConnected(true);
		void current?.refresh();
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
export function request(encode: (correlation: number) => Uint8Array, timeoutMs = 8000): Promise<DataView> {
	return new Promise((resolve, reject) => {
		if (!ws || ws.readyState !== WebSocket.OPEN) { reject(new Error("nicht verbunden")); return; }
		const id = nextCorrelation;
		nextCorrelation = nextCorrelation >= 0xFFFF ? 1 : nextCorrelation + 1;
		const timer = window.setTimeout(() => { waiting.delete(id); reject(new Error("keine Antwort")); }, timeoutMs);
		waiting.set(id, { resolve, reject, timer });
		ws.send(encode(id));
	});
}

/// Sends a frame that gets no answer (a restart request, for example).
export function post(frame: Uint8Array): boolean {
	if (!ws || ws.readyState !== WebSocket.OPEN) return false;
	ws.send(frame);
	return true;
}

// ---- pages --------------------------------------------------------------------------------------
export function start(pages: Page[]): void {
	const nav = $("nav");
	const mains: HTMLElement[] = [];
	for (const p of pages) {
		const main = document.createElement("main");
		main.id = `page-${p.name}`;
		main.innerHTML = p.html;
		main.hidden = p !== pages[0];
		document.body.appendChild(main);
		mains.push(main);
		const b = document.createElement("button");
		b.textContent = p.label;
		b.classList.toggle("active", p === pages[0]);
		b.onclick = () => {
			current = p;
			for (const o of nav.querySelectorAll("button")) o.classList.toggle("active", o === b);
			mains.forEach((m, i) => { m.hidden = pages[i] !== p; });
			void p.refresh();
		};
		nav.appendChild(b);
	}
	for (const p of pages) p.bind();
	current = pages[0] ?? null;
	setInterval(() => { if (ws?.readyState === WebSocket.OPEN) void current?.refresh(); }, 5000);
	connect();
}

// ---- formatting ---------------------------------------------------------------------------------
export const ip = (v: number) => v === 0 ? "–" : [v & 255, (v >>> 8) & 255, (v >>> 16) & 255, v >>> 24].join(".");
export const hex = (v: number) => "0x" + v.toString(16).padStart(6, "0");
export function size(v: number): string {
	if (v >= 1 << 20 && v % (1 << 20) === 0) return `${v >> 20} MiB`;
	if (v >= 1024) return `${(v / 1024).toLocaleString("de-DE", { maximumFractionDigits: 1 })} KiB`;
	return `${v} B`;
}
export function duration(s: number): string {
	const d = Math.floor(s / 86400), h = Math.floor(s / 3600) % 24, m = Math.floor(s / 60) % 60;
	return d > 0 ? `${d} d ${h} h` : h > 0 ? `${h} h ${m} min` : `${m} min ${s % 60} s`;
}
export function cell(row: HTMLTableRowElement, value: string, cls = ""): HTMLTableCellElement {
	const td = row.insertCell();
	td.textContent = value;
	if (cls) td.className = cls;
	return td;
}
