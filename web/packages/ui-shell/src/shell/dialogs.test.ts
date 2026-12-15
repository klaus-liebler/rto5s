// SPDX-License-Identifier: MIT
// @vitest-environment happy-dom
// listDialog: groups, selecting, opening (button, double click, Enter), deleting with confirmation, cancelling.
import { afterEach, describe, expect, it } from "vitest";
import { listDialog, type ListDialogItem } from "./dialogs.ts";

const tick = () => new Promise((r) => setTimeout(r, 0));

const ITEMS: ListDialogItem[] = [
	{ id: "dev:A", label: "A", detail: "1 KB", group: "Gerät", removable: true },
	{ id: "ex:B", label: "B", group: "Beispiele" },
	{ id: "dev:C", label: "C", group: "Gerät", removable: true },
];

function dialogs(): HTMLDialogElement[] {
	return [...document.querySelectorAll("dialog")];
}
function rows(d: HTMLDialogElement): HTMLButtonElement[] {
	return [...d.querySelectorAll<HTMLButtonElement>(".ui-dialog-list-item")];
}
function button(d: HTMLDialogElement, label: string): HTMLButtonElement {
	const b = [...d.querySelectorAll<HTMLButtonElement>(".ui-dialog-buttons button")].find((x) => x.textContent === label);
	if (!b) throw new Error(`no button ${label}`);
	return b;
}

afterEach(() => {
	for (const d of dialogs()) d.remove();
});

describe("listDialog", () => {
	it("lists the items under their group headings, in the order of the groups' first items", () => {
		void listDialog({ title: "Öffnen", items: ITEMS });
		const d = dialogs()[0];
		expect([...d.querySelectorAll(".ui-dialog-list-group")].map((g) => g.textContent)).toEqual(["Gerät", "Beispiele"]);
		expect(rows(d).map((r) => r.dataset.id)).toEqual(["dev:A", "dev:C", "ex:B"]);
		expect(d.querySelector(".ui-dialog-list-detail")?.textContent).toBe("1 KB");
		d.close();
	});

	it("opens the selected item; nothing selected: the button is off", async () => {
		const result = listDialog({ title: "Öffnen", items: ITEMS });
		const d = dialogs()[0];
		expect(button(d, "Öffnen").disabled).toBe(true);
		rows(d)[2].click();
		expect(button(d, "Öffnen").disabled).toBe(false);
		expect(rows(d)[2].getAttribute("aria-selected")).toBe("true");
		button(d, "Öffnen").click();
		expect(await result).toBe("ex:B");
	});

	it("a double click or Enter opens at once", async () => {
		let result = listDialog({ title: "Öffnen", items: ITEMS });
		rows(dialogs()[0])[1].dispatchEvent(new MouseEvent("dblclick", { bubbles: true }));
		expect(await result).toBe("dev:C");
		result = listDialog({ title: "Öffnen", items: ITEMS });
		rows(dialogs()[0])[0].dispatchEvent(new KeyboardEvent("keydown", { key: "Enter", bubbles: true }));
		expect(await result).toBe("dev:A");
	});

	it("cancel gives null", async () => {
		const result = listDialog({ title: "Öffnen", items: ITEMS });
		button(dialogs()[0], "Abbrechen").click();
		expect(await result).toBeNull();
	});

	it("deletes a removable item after the confirmation; a failure is shown and the item stays", async () => {
		const removed: string[] = [];
		let fail = true;
		const result = listDialog({
			title: "Öffnen", items: ITEMS,
			remove: async (i) => {
				if (fail) return "keine SD-Karte";
				removed.push(i.id);
				return null;
			},
		});
		const d = dialogs()[0];
		rows(d)[2].click();  // B: not removable
		expect(button(d, "Löschen").disabled).toBe(true);
		rows(d)[0].click();
		expect(button(d, "Löschen").disabled).toBe(false);

		button(d, "Löschen").click();
		await tick();
		button(dialogs()[1], "Löschen").click();  // the confirmation
		await tick();
		await tick();
		expect(d.querySelector(".ui-dialog-problem")?.textContent).toBe("keine SD-Karte");
		expect(rows(d).length).toBe(3);

		fail = false;
		button(d, "Löschen").click();
		await tick();
		button(dialogs()[1], "Löschen").click();
		await tick();
		await tick();
		expect(removed).toEqual(["dev:A"]);
		expect(rows(d).map((r) => r.dataset.id)).toEqual(["dev:C", "ex:B"]);
		expect(button(d, "Öffnen").disabled).toBe(true);
		button(d, "Abbrechen").click();
		expect(await result).toBeNull();
	});

	it("an empty list says so", () => {
		void listDialog({ title: "Öffnen", items: [], empty: "Keine Projekte auf dem Gerät" });
		const d = dialogs()[0];
		expect(d.querySelector(".ui-dialog-list-empty")?.textContent).toBe("Keine Projekte auf dem Gerät");
		d.close();
	});
});
