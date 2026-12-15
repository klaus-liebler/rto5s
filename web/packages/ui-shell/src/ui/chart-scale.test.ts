// SPDX-License-Identifier: MIT
// The y scale of the charts (line-chart.ts, charts.ts): fixed when given, logarithmic per decade, clamped.
import { describe, expect, it } from "vitest";
import { chartScale } from "./line-chart.ts";

describe("chartScale", () => {
	it("a fixed linear scale does not follow the values; outside values lie on the edge", () => {
		const s = chartScale([5, 6], { min: 0, max: 30 });
		expect([s.min, s.max]).toEqual([0, 30]);
		expect(s.ticks).toEqual([0, 15, 30]);
		expect(s.fraction(15)).toBeCloseTo(0.5);
		expect(s.fraction(-3)).toBe(0);
		expect(s.fraction(99)).toBe(1);
	});

	it("without a range it spans the values (+10 %), as before", () => {
		const s = chartScale([10, 20], {});
		expect([s.min, s.max]).toEqual([9, 21]);
		const flat = chartScale([4, 4], {});
		expect(flat.fraction(4)).toBeCloseTo(0.5);
	});

	it("a logarithmic scale: one grid line per decade, 0 and values below min on the bottom", () => {
		const s = chartScale([0, 50], { min: 1, max: 10_000, log: true });
		expect(s.ticks).toEqual([1, 10, 100, 1000, 10_000]);
		expect(s.fraction(100)).toBeCloseTo(0.5);
		expect(s.fraction(0)).toBe(0);
		expect(s.fraction(0.5)).toBe(0);
		expect(s.fraction(1e6)).toBe(1);
		expect(chartScale([], { min: 0.01, max: 10, log: true }).ticks).toEqual([0.01, 0.1, 1, 10]);
	});

	it("log without a positive range falls back to the linear scale", () => {
		const s = chartScale([1, 2], { min: 0, max: 10, log: true });
		expect(s.ticks).toEqual([0, 5, 10]);
	});
});
