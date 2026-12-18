// SPDX-License-Identifier: MIT
// The shell of a device web app: the WebSocket to the device's web manager (/ws, BestBinaryBuffers
// frames from web/protocol/*.cs) with request/response correlation, and the application window of
// @klaus-liebler/ui-shell (title bar, workspace switcher with ribbon, status bar) around the pages an
// app composes. Every page is a workspace:
//
//   import { start, wifiPage, systemPage } from "@rto5s/webmanager-parts";
//   start({ productName: "Web-Manager" }, [wifiPage, systemPage]);   // the first page is the home
//
// The app's index.html has <app-shell></app-shell> in its body and imports style.css.
import "@klaus-liebler/ui-shell/ui/base.css";
import "@klaus-liebler/ui-shell/ui/components.css";
import "@klaus-liebler/ui-shell/shell/app-shell.ts";
import type { AppShell, ConnectionState } from "@klaus-liebler/ui-shell/shell/app-shell.ts";
import type { IconName } from "@klaus-liebler/ui-shell/shell/icons.ts";
import { setAppRibbon, type RibbonCommand } from "@klaus-liebler/ui-shell/shell/ribbon.ts";
import { useHashRouting } from "@klaus-liebler/ui-shell/shell/router.ts";
import { setAppStatus } from "@klaus-liebler/ui-shell/shell/status-bar.ts";
import { FLAG_ERROR, HEADER_SIZE, decodeError, readHeader } from "@protocol/ws-protocol";

export const $ = <T extends HTMLElement = HTMLElement>(id: string) => document.getElementById(id) as T;
export const text = (id: string, value: string) => { $(id).textContent = value; };

/// A ribbon command of a page: clicks the page's element `target` (its button or form), or runs `run`.
export interface PageCommand {
	label: string;
	icon: IconName;
	title?: string;
	target?: string;
	run?: () => void;
}

/// A page: its markup (the workspace element is made around it), its handlers (bind, once, after the
/// markup is in the document) and what it loads when it is shown and every 5 s while it is; its place
/// in the workspace switcher (icon, group, description) and the commands of its ribbon (an
/// "Aktualisieren" command comes first by itself).
export interface Page {
	name: string;
	label: string;
	icon: IconName;
	group: string;
	description: string;
	html: string;
	bind(): void;
	refresh(): Promise<void>;
	commands?: PageCommand[];
}

// ---- WebSocket with request/response correlation ------------------------------------------------
type Waiter = { resolve: (v: DataView) => void; reject: (e: Error) => void; timer: number };
let ws: WebSocket | null = null;
let nextCorrelation = 1;
const waiting = new Map<number, Waiter>();
let retryMs = 250;
let current: Page | null = null;
let state: ConnectionState = "connecting";
const stateListeners: (() => void)[] = [];

function connect(): void {
	ws = new WebSocket(`${location.protocol === "https:" ? "wss" : "ws"}://${location.host}/ws`);
	ws.binaryType = "arraybuffer";
	ws.onopen = () => {
		retryMs = 250;
		setConnected(true);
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
	state = on ? "open" : "closed";
	for (const l of stateListeners) l();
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

// ---- pages ------------------------------------------------------------------------------------
const elements = new Map<Page, HTMLElement>();

/// Loads the page and shows how that went in the status bar.
async function refresh(p: Page): Promise<void> {
	const el = elements.get(p);
	if (!el) return;
	if (state !== "open") { setAppStatus(el, { text: "keine Verbindung zum Gerät", kind: "error" }); return; }
	try {
		await p.refresh();
		setAppStatus(el, { text: `aktualisiert ${new Date().toLocaleTimeString("de-DE")}`, kind: "ok" });
	} catch (e) {
		setAppStatus(el, { text: (e as Error).message, kind: "error" });
	}
}

/// A page as a workspace of the application window: created once, kept in the document, refreshed
/// while it is shown (onShow/onHide of @klaus-liebler/ui-shell/shell/workspace-app.ts).
class PageElement extends HTMLElement {
	page!: Page;
	onShow(): void {
		current = this.page;
		void refresh(this.page);
	}
	onHide(): void {
		if (current === this.page) current = null;
	}
}
customElements.define("rto5s-page", PageElement);

function ribbonOf(p: Page): RibbonCommand[] {
	const own = (p.commands ?? []).map((c, i): RibbonCommand => ({
		id: `${p.name}-${i}`, label: c.label, icon: c.icon, title: c.title,
		run: c.run ?? (() => { const t = $(c.target!); t instanceof HTMLFormElement ? t.requestSubmit() : t.click(); }),
	}));
	return [{ id: "refresh", label: "Aktualisieren", icon: "refresh", run: () => void refresh(p) }, ...own];
}

export interface AppConfig {
	/// The product in the title bar and the page title.
	productName: string;
	/// The logo as SVG markup (default: a chip).
	logoSvg?: string;
}

const defaultLogo = `<svg viewBox="0 0 32 32" xmlns="http://www.w3.org/2000/svg"><rect x="7" y="7" width="18" height="18" rx="3" fill="#0b6e4f"/><path d="M11 3v4M16 3v4M21 3v4M11 25v4M16 25v4M21 25v4M3 11h4M3 16h4M3 21h4M25 11h4M25 16h4M25 21h4" stroke="#0b6e4f" stroke-width="2"/><path d="M12 17a6 6 0 0 1 8 0M14 19.5a3 3 0 0 1 4 0" stroke="#fff" stroke-width="1.6" fill="none"/></svg>`;

export function start(app: AppConfig, pages: Page[]): void {
	const shell = document.querySelector("app-shell") as AppShell;
	for (const p of pages) {
		const el = document.createElement("rto5s-page") as PageElement;
		el.page = p;
		el.className = "rto5s-page";
		el.innerHTML = p.html;
		elements.set(p, el);
		shell.RegisterApp(p === pages[0] ? "/" : `/${p.name}`, p.label, p.icon, el, { group: p.group, description: p.description });
	}
	// "#/wifi": the device serves the app at "/" only
	useHashRouting();
	shell.Start({
		productName: app.productName,
		logoSvg: app.logoSvg ?? defaultLogo,
		hostLabel: location.host,
		connection: { state: () => state, onChange: (cb) => void stateListeners.push(cb), title: "WebSocket-Verbindung zum Gerät" },
	});
	// the shell puts the pages into the document after its first render: bind then
	void shell.updateComplete.then(() => {
		for (const p of pages) p.bind();
	});
	for (const p of pages) {
		setAppRibbon(elements.get(p)!, [{ id: "start", label: "Start", groups: [{ label: p.label, commands: ribbonOf(p) }] }]);
	}
	setInterval(() => { if (state === "open" && current) void refresh(current); }, 5000);
	stateListeners.push(() => { if (current) void refresh(current); });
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
