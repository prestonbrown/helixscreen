// SPDX-License-Identifier: GPL-3.0-or-later
// Expected p-values come from exact combinatorics computed independently (Python math.comb),
// not from the code under test.
import { describe, expect, it } from "vitest";
import { fisherGreater, rateRatioGreater, wilson } from "../stats";

describe("fisherGreater", () => {
  it("matches the exact one-sided p of a 2x2 table", () => {
    expect(fisherGreater(12, 200, 3, 200)).toBeCloseTo(0.015933520756, 9);
    expect(fisherGreater(2, 98, 0, 100)).toBeCloseTo(0.243706096498, 9);
    expect(fisherGreater(1, 25, 0, 25)).toBeCloseTo(0.5, 9);
    expect(fisherGreater(3, 192, 9, 235)).toBeCloseTo(0.959772419627, 9);
    expect(fisherGreater(30, 1000, 10, 1000)).toBeCloseTo(0.001004166781, 9);
  });

  it("is 1 when the first share is no higher and nothing happened", () => {
    expect(fisherGreater(0, 100, 0, 100)).toBe(1);
  });

  it("returns 1 for an empty side", () => {
    expect(fisherGreater(0, 0, 3, 10)).toBe(1);
  });
});

describe("rateRatioGreater", () => {
  it("is the binomial tail of the first count given the total", () => {
    // 12 of 15 events where exposure is split evenly
    expect(rateRatioGreater(12, 100, 3, 100)).toBeCloseTo(0.017578125, 9);
    // 30 of 40 events with exposure 1000 vs 800
    expect(rateRatioGreater(30, 1000, 10, 800)).toBeCloseTo(0.008970992598, 9);
    expect(rateRatioGreater(4, 50, 1, 50)).toBeCloseTo(0.1875, 9);
  });

  it("returns 1 without events or exposure", () => {
    expect(rateRatioGreater(0, 100, 0, 100)).toBe(1);
    expect(rateRatioGreater(3, 0, 1, 100)).toBe(1);
  });
});

describe("wilson", () => {
  it("brackets the share and stays inside [0, 1]", () => {
    const [lo, hi] = wilson(0, 20);
    expect(lo).toBe(0);
    expect(hi).toBeCloseTo(0.161125, 5);
    const [lo2, hi2] = wilson(10, 20);
    expect(lo2).toBeCloseTo(0.299298, 5);
    expect(hi2).toBeCloseTo(0.700702, 5);
  });

  it("is the whole range for n = 0", () => {
    expect(wilson(0, 0)).toEqual([0, 1]);
  });
});
