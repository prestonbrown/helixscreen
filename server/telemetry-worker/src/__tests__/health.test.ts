// SPDX-License-Identifier: GPL-3.0-or-later
import { describe, it, expect } from "vitest";
import { buildHealth, LOW_MIN_MEDIAN, releaseRates, type ReleaseCounts } from "../health";
import { healthQueries, versionInClause, type HealthQueryKey } from "../queries";

const KEYS: HealthQueryKey[] = [
  "actives_cur", "actives_prev", "top_versions", "release_cur", "release_prev",
  "release_devices_cur", "release_devices_prev", "prints_cur", "prints_prev",
  "print_sessions_cur", "print_sessions_prev", "errors_cur", "errors_prev", "errors_baseline", "errors_by_device", "hangs_cur", "hangs_prev", "crashes_cur", "crashes_prev",
  "cdn_latest", "kind_days",
];

function emptyRows(): Record<HealthQueryKey, unknown[]> {
  return Object.fromEntries(KEYS.map((k) => [k, []])) as unknown as Record<HealthQueryKey, unknown[]>;
}

describe("healthQueries", () => {
  it("restricts release queries to sanitized versions", () => {
    const q = healthQueries({ version: "1.0.4" }, ["1.0.4", "v1.0.3", "x'; DROP"]);
    expect(q.release_cur).toContain("'1.0.3'");
    expect(q.release_cur).not.toContain("'v1.0.3'");
    expect(q.release_cur).not.toContain("';");
  });
  it("matches nothing when there are no versions", () => {
    expect(healthQueries().release_cur).toContain("1 = 0");
  });
});

describe("releaseRates", () => {
  const counts: ReleaseCounts = {
    sessions: 200, crashes: 10, session_devices: 100, crash_devices: 4,
    update_failures: 1, update_successes: 3, print_successes: 90, print_total: 100,
  };

  it("computes every rate from its own numerator and denominator", () => {
    const r = releaseRates(counts);
    expect(r.crash_free).toBeCloseTo(0.96);
    expect(r.crash_rate).toBeCloseTo(0.05);
    expect(r.update_failure_rate).toBeCloseTo(0.25);
    expect(r.print_success).toBeCloseTo(0.9);
  });

  it("clamps crash-free to [0, 1]", () => {
    expect(releaseRates({ ...counts, session_devices: 2, crash_devices: 5 }).crash_free).toBe(0);
    expect(releaseRates({ ...counts, session_devices: 2, crash_devices: -1 }).crash_free).toBe(1);
  });

  it("is null, never 0 or NaN, at a zero denominator", () => {
    const zero: ReleaseCounts = {
      sessions: 0, crashes: 0, session_devices: 0, crash_devices: 0,
      update_failures: 0, update_successes: 0, print_successes: 0, print_total: 0,
    };
    expect(releaseRates(zero)).toEqual({ crash_free: null, crash_rate: null, update_failure_rate: null, print_success: null });
  });

  it("nulls only the crash rates when crashes are not reported", () => {
    const r = releaseRates({ ...counts, crashes: 0, crash_devices: 0 }, false);
    expect(r.crash_free).toBeNull();
    expect(r.crash_rate).toBeNull();
    expect(r.update_failure_rate).toBeCloseTo(0.25);
    expect(r.print_success).toBeCloseTo(0.9);
  });
});

describe("buildHealth", () => {
  it("gives empty arrays and zero actives for no rows", () => {
    const h = buildHealth(emptyRows(), "2026-10-15");
    expect(h.fleet).toEqual({ actives_cur: 0, actives_prev: 0, cdn_sources: null, cdn_date: null });
    expect(h.releases).toEqual([]);
    expect(h.errors).toEqual([]);
    expect(h.crash_clusters).toEqual([]);
    expect(h.data_health).toEqual([]);
    expect(h.not_applicable).toEqual({ crashes: null, errors: null, prints: null, updates: null });
  });

  it("calls an error code new, rising or steady, and drops one with no rows this week", () => {
    // [case, this week, its devices, last week, seen in the baseline, busiest device's counts, status]
    const table: [string, number, number, number, boolean, number[], string | undefined][] = [
      ["no baseline row", 3, 2, 0, false, [], "new"],
      ["under 5", 4, 2, 1, true, [], "steady"],
      ["double last week", 10, 2, 5, true, [], "rising"],
      ["under double", 9, 2, 5, true, [], "steady"],
      ["one device over half", 10, 4, 2, true, [6, 3], "steady"],
      ["one device exactly half", 10, 4, 2, true, [5], "rising"],
      ["a single device", 10, 1, 2, true, [], "steady"],
      ["none this week", 0, 2, 4, true, [], undefined],
    ];
    for (const [name, cur, devices, prev, inBaseline, busiest, status] of table) {
      const r = emptyRows();
      const row = (count: number, n: number) => ({ category: "net", code: "E1", count, devices: n });
      r.errors_cur = [row(cur, devices)];
      r.errors_prev = prev ? [row(prev, 1)] : [];
      r.errors_baseline = inBaseline ? [row(prev, 1)] : [];
      r.errors_by_device = busiest.map((count) => row(count, 1));
      expect(buildHealth(r, "2026-10-15").errors[0]?.status, name).toBe(status);
    }
  });

  it("orders errors new, rising, steady, then by count", () => {
    const r = emptyRows();
    const row = (code: string, count: number, devices = 1) => ({ category: "a", code, count, devices });
    r.errors_cur = [row("steady_big", 50), row("new_small", 1), row("rising", 12, 2), row("steady_small", 6), row("new_big", 3)];
    r.errors_prev = [row("steady_big", 40), row("rising", 5), row("steady_small", 6)];
    r.errors_baseline = r.errors_prev;
    expect(buildHealth(r, "2026-10-15").errors.map((e) => e.code)).toEqual([
      "new_big", "new_small", "rising", "steady_big", "steady_small",
    ]);
  });

  it("keeps crashes at two frames apart, each matched to its own previous week", () => {
    const r = emptyRows();
    const at = (frame: string, count: number) => ({ sig: "SIGSEGV", fault: "SEGV_MAPERR", ver: "1.2.0", board: "pi", frame, count, devices: count });
    r.crashes_cur = [at("0x1a2b0", 5), at("0x88f4", 3)];
    r.crashes_prev = [at("0x88f4", 2)];
    const c = buildHealth(r, "2026-10-15").crash_clusters;
    expect(c.map((x) => [x.frame, x.cur, x.prev])).toEqual([["0x1a2b0", 5, 0], ["0x88f4", 3, 2]]);
  });

  // What warns that ingest broke.
  it("flags a kind of row that stopped arriving", () => {
    // today is 2026-10-15: latest is 10-14, previous 10-13, the median covers 10-06 .. 10-12.
    type Days = Record<number, number>;
    const day = (n: number) => `2026-10-${String(n).padStart(2, "0")}`;
    const flat = (count: number): Days => Object.fromEntries(Array.from({ length: 7 }, (_, i) => [6 + i, count]));
    const steady = (latest: number, previous = latest): Days => ({ ...flat(100), 14: latest, 13: previous });
    const swinging: Days = { 14: 1, 13: 8, 12: 24, 11: 4, 10: 31, 9: 3, 8: 13, 7: 21, 6: 25 };
    const run = (kind: string, byDay: Days) => {
      const r = emptyRows();
      r.kind_days = Object.entries(byDay).map(([d, count]) => ({ day: day(Number(d)), event: kind, count }));
      return buildHealth(r, "2026-10-15").data_health;
    };
    // [case, kind, rows per day, [latest, previous, median, low], or null for a kind not listed]
    const table: [string, string, Days, [number, number, number, boolean] | null][] = [
      ["two days of 40", "session", steady(40), [40, 40, 100, true]],
      ["one low day after a normal one", "session", steady(40, 100), [40, 100, 100, false]],
      ["one low day before a normal one", "session", steady(100, 40), [100, 40, 100, false]],
      ["60 of 100", "session", steady(60), [60, 60, 100, false]],
      ["no rows on the judged days", "session", flat(100), [0, 0, 100, true]],
      ["ordinary swing", "session", swinging, [1, 8, 21, false]],
      ["below its ordinary swing", "session", { ...swinging, 13: 2 }, [1, 2, 21, true]],
      ["tiny median", "session", flat(2), [0, 0, 2, false]],
      ["just under LOW_MIN_MEDIAN", "session", flat(LOW_MIN_MEDIAN - 1), [0, 0, LOW_MIN_MEDIAN - 1, false]],
      ["at LOW_MIN_MEDIAN", "session", flat(LOW_MIN_MEDIAN), [0, 0, LOW_MIN_MEDIAN, true]],
      ["update_success", "update_success", steady(0), [0, 0, 100, false]],
      ["update_failed", "update_failed", steady(0), [0, 0, 100, false]],
      ["feature_adoption", "feature_adoption", steady(0), [0, 0, 100, false]],
      ["sporadic", "crash", { 14: 1, 9: 2 }, [1, 0, 0, false]],
      ["today and the day before the window", "session", { ...steady(100), 15: 1, 5: 1 }, [100, 100, 100, false]],
      ["missing median days count as 0", "session", { 14: 1, 13: 1, 12: 100, 11: 100, 10: 100 }, [1, 1, 0, false]],
      ["cdn_fleet_daily", "cdn_fleet_daily", steady(1), null],
    ];
    for (const [name, kind, days, want] of table) {
      const expected = want ? [{ kind, latest: want[0], previous: want[1], median: want[2], low: want[3] }] : [];
      expect(run(kind, days), name).toEqual(expected);
    }
  });
});

describe("versionInClause", () => {
  it("strips a v prefix and quotes each version", () => {
    expect(versionInClause("blob2", ["1.0.4", "v1.0.3"])).toBe("blob2 IN ('1.0.4', '1.0.3')");
  });
  it("drops quotes and semicolons", () => {
    expect(versionInClause("blob2", ["1.0';x"])).toBe("blob2 IN ('1.0x')");
  });
  it("is SQL_FALSE for an empty or all-empty list", () => {
    expect(versionInClause("blob2", [])).toBe("1 = 0");
    expect(versionInClause("blob2", ["';"])).toBe("1 = 0");
  });
});
