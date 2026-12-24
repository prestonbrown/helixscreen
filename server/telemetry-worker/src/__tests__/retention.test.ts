// SPDX-License-Identifier: GPL-3.0-or-later
import { describe, expect, it } from "vitest";
import { buildRetention } from "../retention";

const TODAY = "2026-10-15";

function dayOffset(offset: number): string {
  const d = new Date(Date.parse(`${TODAY}T00:00:00Z`) + offset * 86400000);
  return d.toISOString().slice(0, 10);
}

describe("buildRetention", () => {
  it("returns 13 oldest-first weekly cohorts, all empty with no devices", () => {
    const cohorts = buildRetention([], TODAY);
    expect(cohorts).toHaveLength(13);
    expect(cohorts[0].label).toBe("before window");
    expect([cohorts[11].start, cohorts[12].start]).toEqual([dayOffset(-14), dayOffset(-7)]);
    cohorts.forEach((c, i) => {
      expect(c.size, `cohort ${i}`).toBe(0);
      // Weeks that have not begun are null.
      expect(c.survival, `cohort ${i}`).toEqual([...Array(13 - i).fill(0), ...Array(i).fill(null)]);
    });
  });

  it("puts each device in its cohort and counts the share still seen each week", () => {
    // [case, [first, last] day offsets of each device, cohort index, size, its first weeks' survival]
    const table: [string, [number, number][], number, number, (number | null)[]][] = [
      ["seen 30 days: weeks 0..4, not 5", [[-70, -40]], 3, 1, [1, 1, 1, 1, 1, 0]],
      ["7 days ago and newer", [[-7, 0], [-1, 0], [-8, 0]], 12, 2, [1, null]],
      ["8 days ago", [[-7, 0], [-8, 0]], 11, 1, [1, 1, null]],
      ["predates the window", [[-89, 0]], 0, 1, [1]],
      ["one of two came back", [[-20, -20], [-20, 0]], 10, 2, [1, 0.5]],
    ];
    for (const [name, devices, index, size, survival] of table) {
      const rows = devices.map(([first, last]) => ({ first_day: dayOffset(first), last_day: dayOffset(last) }));
      const cohort = buildRetention(rows, TODAY)[index];
      expect(cohort.size, name).toBe(size);
      expect(cohort.survival.slice(0, survival.length), name).toEqual(survival);
    }
  });
});
