// SPDX-License-Identifier: GPL-3.0-or-later
import { beforeEach, describe, expect, it, vi } from "vitest";

vi.mock("../queries", async (importOriginal) => ({ ...((await importOriginal()) as object), executeQuery: vi.fn() }));

import { executeQuery } from "../queries";
import { FIRST_SEEN_KEY, cumulativeGrowth, mergeFirstSeen, registerKey, updateFirstSeen, type FirstSeen } from "../first_seen";
import { FakeStore } from "./loop_fakes";

const register = (devices: Record<string, [string, string]>, since = "2026-09-01"): FirstSeen => ({ since, updated: "2026-12-01", devices });

describe("mergeFirstSeen", () => {
  it("keeps each device's earliest first day and latest last day", () => {
    const stored = register({ a: ["2026-10-01", "2026-11-01"] });
    const next = mergeFirstSeen(stored, [{ key: "a", first: "2026-11-30", last: "2026-12-07" }, { key: "b", first: "2026-12-06", last: "2026-12-07" }], "2026-12-08");
    expect(next.devices).toEqual({ a: ["2026-10-01", "2026-12-07"], b: ["2026-12-06", "2026-12-07"] });
    expect(next.since).toBe("2026-09-01");
    expect(next.updated).toBe("2026-12-08");
  });

  it("never moves a latest day back for a row that arrives late", () => {
    const stored = register({ a: ["2026-10-01", "2026-12-07"] });
    expect(mergeFirstSeen(stored, [{ key: "a", first: "2026-12-05", last: "2026-12-05" }], "2026-12-08").devices.a).toEqual(["2026-10-01", "2026-12-07"]);
  });

  it("drops a device silent for more than a year, and keeps one silent for exactly a year", () => {
    const stored = register({ gone: ["2025-01-01", "2025-12-07"], kept: ["2025-01-01", "2025-12-08"] });
    expect(Object.keys(mergeFirstSeen(stored, [], "2026-12-08").devices)).toEqual(["kept"]);
  });

  it("starts the register at the earliest day the first read saw", () => {
    const next = mergeFirstSeen(null, [{ key: "a", first: "2026-09-10", last: "2026-12-01" }, { key: "b", first: "2026-09-12", last: "2026-09-12" }], "2026-12-08");
    expect(next.since).toBe("2026-09-10");
  });
});

describe("cumulativeGrowth", () => {
  it("starts at every device first seen by the window's first day and adds each later day's newcomers", () => {
    const fs = register({
      old: ["2026-08-01", "2026-12-07"],
      edge: ["2026-12-01", "2026-12-07"],
      d3: ["2026-12-03", "2026-12-07"],
      d3b: ["2026-12-03", "2026-12-04"],
      late: ["2026-12-09", "2026-12-09"],
    });
    expect(cumulativeGrowth(fs, "2026-12-01", "2026-12-04")).toEqual([
      { date: "2026-12-01", total: 2 },
      { date: "2026-12-02", total: 2 },
      { date: "2026-12-03", total: 4 },
      { date: "2026-12-04", total: 4 },
    ]);
  });
});

describe("registerKey", () => {
  it("stores a short one-way hash, the same for the same id and different for another", async () => {
    const id = "f".repeat(64);
    const key = await registerKey(id);
    expect(key).toMatch(/^[0-9a-f]{16}$/);
    expect(id.includes(key)).toBe(false);
    expect(await registerKey(id)).toBe(key);
    expect(await registerKey("e".repeat(64))).not.toBe(key);
  });
});

describe("updateFirstSeen", () => {
  const config = { accountId: "acct", apiToken: "token" };
  beforeEach(() => {
    vi.mocked(executeQuery).mockReset();
    vi.mocked(executeQuery).mockResolvedValue({ data: [{ device: "d".repeat(64), first_day: "2026-12-06 00:00:00", last_day: "2026-12-07" }] });
  });

  it("seeds from all of Analytics Engine's 90 days, then reads only the last few", async () => {
    const store = new FakeStore();
    await updateFirstSeen(store, config, new Date("2026-12-08T02:10:00Z"));
    expect(String(vi.mocked(executeQuery).mock.calls[0][1])).toContain("INTERVAL '90' DAY");
    await updateFirstSeen(store, config, new Date("2026-12-09T02:10:00Z"));
    expect(String(vi.mocked(executeQuery).mock.calls[1][1])).toContain("INTERVAL '3' DAY");
  });

  it("writes hashed ids, never the telemetry id", async () => {
    const store = new FakeStore();
    await updateFirstSeen(store, config, new Date("2026-12-08T02:10:00Z"));
    const raw = store.data.get(FIRST_SEEN_KEY)!;
    expect(raw).not.toContain("d".repeat(16));
    expect(Object.values(JSON.parse(raw).devices)).toEqual([["2026-12-06", "2026-12-07"]]);
  });
});
