// SPDX-License-Identifier: MIT
// @vitest-environment happy-dom
// The application window: workspaces in the switcher, the ribbon of the active workspace (plus the shell's
// "Ansicht" tab), commands, group menus, collapsing, and the lifecycle of the apps when the workspace changes.
import { describe, expect, it } from "vitest";
import "./app-shell.ts";
import type { AppShell } from "./app-shell.ts";
import { setAppRibbon } from "./ribbon.ts";

class FakeApp extends HTMLElement {
	shown = 0;
	hidden_ = 0;
	ran: string[] = [];
	onShow(): void {
		this.shown++;
		setAppRibbon(this, [{ id: "t", label: `Tab ${this.id}`, groups: [{ label: "Gruppe", commands: [
			{ id: "a", label: "Aktion", icon: "run", run: () => this.ran.push("a") },
			{ id: "b", label: "Gesperrt", icon: "stop", disabled: true, run: () => this.ran.push("b") },
			{ id: "c", label: "Klein", icon: "add", size: "small", run: () => this.ran.push("c") },
		] }] }]);
	}
	onHide(): void {
		this.hidden_++;
	}
}
customElements.define("fake-app", FakeApp);

const tick = () => new Promise((r) => setTimeout(r, 0));

async function setup() {
	window.history.replaceState(null, "", "/");
	document.body.innerHTML = "";
	const shell = document.createElement("app-shell") as AppShell;
	document.body.appendChild(shell);
	const a = document.createElement("fake-app") as FakeApp;
	a.id = "A";
	const b = document.createElement("fake-app") as FakeApp;
	b.id = "B";
	shell.RegisterApp("/", "Dashboard", "dashboard", a, { group: "Übersicht", description: "Start" });
	shell.RegisterApp("/b", "Zweites", "plc", b, { group: "Automatisierung", description: "Zweiter Arbeitsbereich" });
	shell.Start({ productName: "Test" });
	await shell.updateComplete;
	await tick();
	await shell.updateComplete;
	return { shell, a, b };
}

describe("app-shell", () => {
	it("starts with the first workspace and shows its ribbon and the Ansicht tab", async () => {
		const { shell, a, b } = await setup();
		expect(a.shown).toBe(1);
		expect(a.hidden).toBe(false);
		expect(b.hidden).toBe(true);
		expect(shell.querySelector(".rb-switcher-name")?.textContent).toBe("Dashboard");
		expect([...shell.querySelectorAll(".rb-tab")].map((t) => t.textContent)).toEqual(["Tab A", "Ansicht"]);
		expect(shell.querySelectorAll(".rb-large")).toHaveLength(2);
		expect(shell.querySelectorAll(".rb-small")).toHaveLength(1);
	});

	it("puts the groups of a workspace tab with id shell-view first into the Ansicht tab", async () => {
		const { shell, a } = await setup();
		setAppRibbon(a, [{ id: "t", label: "Tab A", groups: [] }, { id: "shell-view", label: "egal", groups: [{ label: "Seiten", commands: [
			{ id: "start", label: "Startseite", icon: "dashboard", run: () => a.ran.push("start") }] }] }]);
		await tick();
		expect([...shell.querySelectorAll(".rb-tab")].map((t) => t.textContent)).toEqual(["Tab A", "Ansicht"]);
		([...shell.querySelectorAll(".rb-tab")].find((t) => t.textContent === "Ansicht") as HTMLButtonElement).click();
		await tick();
		expect([...shell.querySelectorAll(".rb-group-caption")].map((g) => g.textContent?.replace("▾", "").trim())).toEqual(["Seiten", "Navigation", "Darstellung", "Fenster"]);
		([...shell.querySelectorAll(".rb-cmd")].find((c) => c.textContent?.includes("Startseite")) as HTMLButtonElement).click();
		expect(a.ran).toEqual(["start"]);
	});

	it("puts context tabs after all others, with their colour on tab and groups", async () => {
		const { shell, a } = await setup();
		setAppRibbon(a, [{ id: "ctx", label: "Trace", groups: [{ label: "Darstellung", commands: [] }], contextual: { color: "#c05600" } }, { id: "t", label: "Tab A", groups: [] }]);
		await tick();
		const tabs = [...shell.querySelectorAll<HTMLButtonElement>(".rb-tab")];
		expect(tabs.map((t) => t.textContent)).toEqual(["Tab A", "Ansicht", "Trace"]);
		expect(tabs.map((t) => t.classList.contains("rb-tab-ctx"))).toEqual([false, false, true]);
		expect(tabs[2].style.getPropertyValue("--rb-ctx")).toBe("#c05600");
		tabs[2].click();
		await tick();
		expect([...shell.querySelectorAll(".rb-group-caption")].map((g) => g.textContent?.replace("▾", "").trim())).toEqual(["Darstellung"]);
	});

	it("runs commands, not disabled ones, also from the group menu", async () => {
		const { shell, a } = await setup();
		(shell.querySelector(".rb-large") as HTMLButtonElement).click();
		expect(a.ran).toEqual(["a"]);
		expect((shell.querySelectorAll(".rb-large")[1] as HTMLButtonElement).disabled).toBe(true);
		(shell.querySelector(".rb-group-caption") as HTMLButtonElement).click();
		await shell.updateComplete;
		const items = [...shell.querySelectorAll(".rb-menu-item")] as HTMLButtonElement[];
		expect(items.map((i) => i.textContent?.trim())).toEqual(["Aktion", "Gesperrt", "Klein"]);
		items[2].click();
		await shell.updateComplete;
		expect(a.ran).toEqual(["a", "c"]);
		expect(shell.querySelector(".rb-menu")).toBeNull();
	});

	it("switches the workspace from the switcher: hide/show, ribbon, URL", async () => {
		const { shell, a, b } = await setup();
		(shell.querySelector(".rb-switcher") as HTMLButtonElement).click();
		await shell.updateComplete;
		const items = [...shell.querySelectorAll(".ws-menu-item")] as HTMLButtonElement[];
		expect(items).toHaveLength(2);
		expect([...shell.querySelectorAll(".ws-menu-group")].map((g) => g.textContent)).toEqual(["Übersicht", "Automatisierung"]);
		items[1].click();
		await tick();
		await shell.updateComplete;
		await tick();
		await shell.updateComplete;
		expect(window.location.pathname).toBe("/b");
		expect([a.hidden_, b.shown, a.hidden, b.hidden]).toEqual([1, 1, true, false]);
		expect(shell.querySelector(".rb-switcher-name")?.textContent).toBe("Zweites");
		expect(shell.querySelector(".rb-tab")?.textContent).toBe("Tab B");
		expect(shell.querySelector(".ws-switcher-menu")).toBeNull();
	});

	it("shows the user with logout, the status info and reacts to the logo", async () => {
		const { shell } = await setup();
		let loggedOut = 0, logo = 0;
		shell.Start({ productName: "Test", logoSvg: "<svg></svg>", user: { name: "admin", logout: () => loggedOut++ }, statusInfo: "Build abc123", onLogoClick: () => logo++ });
		await shell.updateComplete;
		expect(shell.querySelector(".tb-user")?.textContent?.trim()).toBe("admin");
		(shell.querySelector(".tb-logout") as HTMLButtonElement).click();
		(shell.querySelector(".tb-logo") as HTMLElement).click();
		expect([loggedOut, logo]).toEqual([1, 1]);
		expect(shell.querySelector(".sb-info")?.textContent).toBe("Build abc123");
	});

	it("shows a standing warning in the status bar, only when given", async () => {
		let { shell } = await setup();
		shell.Start({ productName: "Test", logoSvg: "<svg></svg>", statusWarning: { text: "Offen", title: "ohne Anmeldung" } });
		await shell.updateComplete;
		const w = shell.querySelector(".sb-shell-warning") as HTMLElement;
		expect(w.textContent).toBe("⚠ Offen");
		expect(w.title).toBe("ohne Anmeldung");
		({ shell } = await setup());
		shell.Start({ productName: "Test", logoSvg: "<svg></svg>" });
		await shell.updateComplete;
		expect(shell.querySelector(".sb-shell-warning")).toBeNull();
	});

	it("offers a change-password button only when given", async () => {
		let { shell } = await setup();
		let opened = 0;
		shell.Start({ productName: "Test", logoSvg: "<svg></svg>", user: { name: "admin", changePassword: () => opened++ } });
		await shell.updateComplete;
		const b = shell.querySelector(".tb-password") as HTMLButtonElement;
		expect(b.title).toBe("Kennwort ändern");
		b.click();
		expect(opened).toBe(1);
		({ shell } = await setup());
		shell.Start({ productName: "Test", logoSvg: "<svg></svg>", user: { name: "admin", logout: () => {} } });
		await shell.updateComplete;
		expect(shell.querySelector(".tb-password")).toBeNull();
	});

	it("without a login it offers a login button instead of logout", async () => {
		const { shell } = await setup();
		let login = 0;
		shell.Start({ productName: "Test", logoSvg: "<svg></svg>", user: { name: "ohne Anmeldung", login: () => login++ } });
		await shell.updateComplete;
		expect(shell.querySelector(".tb-logout")).toBeNull();
		const b = shell.querySelector(".tb-login") as HTMLButtonElement;
		expect(b.title).toBe("Anmelden");
		b.click();
		expect(login).toBe(1);
	});

	it("collapses the ribbon (Ansicht tab or double click) and expands it with a tab click", async () => {
		const { shell } = await setup();
		const tabs = () => [...shell.querySelectorAll(".rb-tab")] as HTMLButtonElement[];
		tabs()[0].dispatchEvent(new MouseEvent("dblclick", { bubbles: true }));
		await shell.updateComplete;
		expect(shell.querySelector(".rb-groups")).toBeNull();
		expect(shell.classList.contains("shell-ribbon-collapsed")).toBe(true);
		tabs()[1].click();
		await shell.updateComplete;
		expect(shell.querySelector(".rb-groups")).not.toBeNull();
		const collapse = [...shell.querySelectorAll(".rb-cmd")].find((c) => c.textContent?.includes("Ribbon einklappen")) as HTMLButtonElement;
		collapse.click();
		await shell.updateComplete;
		expect(shell.querySelector(".rb-groups")).toBeNull();
	});
});
