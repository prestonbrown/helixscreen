// SPDX-License-Identifier: GPL-3.0-or-later
import { beforeEach, describe, expect, it, vi } from "vitest";

vi.mock("../queries", async (importOriginal) => ({ ...((await importOriginal()) as object), executeQuery: vi.fn() }));

import { comparisonWindows, compareView, CompareRequestError, releasesToCheck, samplesOf, COMPARE_MAX_AGE_DAYS } from "../release_sample";
import { executeQuery, releaseWindowQueries } from "../queries";
import { FakeStore } from "./loop_fakes";
import type { ReleaseIndex } from "../release_index";

const INDEX: ReleaseIndex = {
  generated_at: "2026-12-08T02:10:00.000Z",
  releases: [
    { version: "1.1.0", published_at: "2026-11-10T00:00:00Z", prerelease: false },
    { version: "1.1.1", published_at: "2026-11-28T00:00:00Z", prerelease: false },
    { version: "1.2.0-beta.1", published_at: "2026-12-01T00:00:00Z", prerelease: true },
    { version: "1.1.2", published_at: "2026-12-04T00:00:00Z", prerelease: false },
    { version: "1.2.0-beta.2", published_at: "2026-12-06T12:00:00Z", prerelease: true },
  ],
};
const rel = (v: string) => INDEX.releases.find((r) => r.version === v)!;
const sec = (iso: string) => Date.parse(iso) / 1000;
const NOW = new Date("2026-12-08T13:00:00Z");

describe("comparisonWindows", () => {
  it("reads both releases over the days the new one has had, from each one's own release time", () => {
    const plan = comparisonWindows(INDEX, rel("1.1.2"), NOW)!;
    expect(plan.baseline.version).toBe("1.1.1");
    expect(plan.age_days).toBe(4);
    expect(plan.windows).toEqual([
      { version: "1.1.2", fromSec: sec("2026-12-04T00:00:00Z"), toSec: sec("2026-12-08T00:00:00Z") },
      { version: "1.1.1", fromSec: sec("2026-11-28T00:00:00Z"), toSec: sec("2026-12-02T00:00:00Z") },
    ]);
  });

  it("takes a shorter age when asked, never a longer one than the release has had", () => {
    expect(comparisonWindows(INDEX, rel("1.1.2"), NOW, 1)!.age_days).toBe(1);
    expect(comparisonWindows(INDEX, rel("1.1.2"), NOW, 7)!.age_days).toBe(4);
  });

  it("caps the age at two weeks", () => {
    expect(comparisonWindows(INDEX, rel("1.1.1"), new Date("2026-12-30T00:00:00Z"))!.age_days).toBe(COMPARE_MAX_AGE_DAYS);
  });

  it("compares a beta with the newest stable before it", () => {
    expect(comparisonWindows(INDEX, rel("1.2.0-beta.2"), NOW)!.baseline.version).toBe("1.1.2");
  });

  it("is null for a release under a day old, the oldest release, or a baseline gone from Analytics Engine", () => {
    expect(comparisonWindows(INDEX, rel("1.2.0-beta.2"), new Date("2026-12-07T11:00:00Z"))).toBeNull();
    expect(comparisonWindows(INDEX, rel("1.1.0"), NOW)).toBeNull();
    expect(comparisonWindows(INDEX, rel("1.1.1"), new Date("2027-02-09T00:00:00Z"))).toBeNull();
  });
});

describe("releasesToCheck", () => {
  it("is the newest stable and the newest prerelease newer than it", () => {
    expect(releasesToCheck(INDEX).map((r) => r.version)).toEqual(["1.1.2", "1.2.0-beta.2"]);
  });

  it("leaves out a prerelease older than the newest stable", () => {
    const idx = { ...INDEX, releases: INDEX.releases.filter((r) => !r.version.startsWith("1.2.0")).concat([{ version: "1.1.2-beta.1", published_at: "2026-12-01T00:00:00Z", prerelease: true }]) };
    expect(releasesToCheck(idx).map((r) => r.version)).toEqual(["1.1.2"]);
  });
});

describe("samplesOf", () => {
  it("folds each version's counts, attributing a print with no version through its device's session", () => {
    const s = samplesOf(
      {
        stats: [{ ver: "1.1.2", sessions: 500, crashes: 4, update_failures: 1, update_successes: 60 }],
        devices: [
          { ver: "1.1.2", event: "session", devices: 120 },
          { ver: "1.1.2", event: "crash", devices: 3 },
          { ver: "1.1.1", event: "session", devices: 90 },
        ],
        prints: [
          { device_id: "d1", ver: "1.1.2", print_successes: 7, print_total: 10 },
          { device_id: "d2", ver: "", print_successes: 1, print_total: 2 },
        ],
        print_sessions: [{ device_id: "d2", ver: "1.1.1" }],
        frame: [{ ver: "1.1.2", p95_frame_ms: 8.5 }],
        rss: [{ ver: "1.1.1", p95_rss_kb: 200000 }],
      },
      ["1.1.2", "1.1.1"],
    );
    expect(s.get("1.1.2")).toEqual({
      sessions: 500, crashes: 4, session_devices: 120, crash_devices: 3, update_failures: 1, update_successes: 60,
      print_successes: 7, print_total: 10, p95_frame_ms: 8.5, p95_rss_kb: null,
    });
    expect(s.get("1.1.1")).toEqual({
      sessions: 0, crashes: 0, session_devices: 90, crash_devices: 0, update_failures: 0, update_successes: 0,
      print_successes: 1, print_total: 2, p95_frame_ms: null, p95_rss_kb: 200000,
    });
  });
});

describe("releaseWindowQueries", () => {
  it("bounds each version by its own window", () => {
    const q = releaseWindowQueries([
      { version: "1.1.2", fromSec: 1000, toSec: 2000 },
      { version: "1.1.1", fromSec: 500, toSec: 1500 },
    ]);
    for (const sql of [q.stats, q.devices, q.frame, q.rss]) {
      expect(sql).toMatch(/IN \('1\.1\.2'\) AND toUnixTimestamp\(timestamp\) >= 1000 AND toUnixTimestamp\(timestamp\) < 2000/);
      expect(sql).toMatch(/IN \('1\.1\.1'\) AND toUnixTimestamp\(timestamp\) >= 500 AND toUnixTimestamp\(timestamp\) < 1500/);
    }
  });
});

describe("compareView", () => {
  const config = { accountId: "acct", apiToken: "token" };
  /** Analytics Engine answering the device query with `devices` sessions per version, and every other query with no rows. */
  function ae(devices: Record<string, number>) {
    const sqls: string[] = [];
    const exec = vi.mocked(executeQuery).mockImplementation(async (_c, sql) => {
      sqls.push(sql);
      if (sql.includes("as devices")) {
        return { data: Object.entries(devices).flatMap(([ver, n]) => [{ ver, event: "session", devices: n }]) } as never;
      }
      return { data: [] } as never;
    });
    return { sqls, exec };
  }
  const store = (extra: Record<string, unknown> = {}) => {
    const s = new FakeStore();
    s.data.set("releases/index.json", JSON.stringify(INDEX));
    for (const [k, v] of Object.entries(extra)) s.data.set(k, JSON.stringify(v));
    return s;
  };
  beforeEach(() => {
    vi.mocked(executeQuery).mockReset();
  });

  it("reads the frozen snapshot for a release against the stable before it", async () => {
    const { sqls } = ae({});
    const snap = { version: "1.1.2", baseline: "1.1.1", age_days: 3, windows: [], a: {}, b: {}, verdict: { verdict: "ok", metrics: [] }, generated_at: "2026-12-07T14:00:00.000Z" };
    const view = await compareView(store({ "releases/1.1.2/age-3d.json": snap }), config, { a: "1.1.2", age: "3" }, NOW);
    expect(view.source).toBe("snapshot");
    expect(view.generated_at).toBe("2026-12-07T14:00:00.000Z");
    expect(view.comparison?.baseline).toBe("1.1.1");
    expect(sqls).toEqual([]);
  });

  it("reads Analytics Engine for any other pair, over each one's own first days", async () => {
    const { sqls } = ae({ "1.1.2": 40, "1.1.0": 90 });
    const frozen = { version: "1.1.2", baseline: "1.1.1", age_days: 3, generated_at: "2026-12-07T14:00:00.000Z" };
    const view = await compareView(store({ "releases/1.1.2/age-3d.json": frozen }), config, { a: "1.1.2", b: "1.1.0", age: "3" }, NOW);
    expect(view.source).toBe("live");
    expect(view.comparison).toMatchObject({ version: "1.1.2", baseline: "1.1.0", age_days: 3 });
    expect(view.comparison?.a.session_devices).toBe(40);
    expect(view.comparison?.b.session_devices).toBe(90);
    expect(sqls.length).toBeGreaterThan(0);
  });

  it("defaults to the newest stable against the stable before it, at a week or what it has had", async () => {
    ae({});
    const view = await compareView(store(), config, {}, NOW);
    expect(view.comparison).toMatchObject({ version: "1.1.2", baseline: "1.1.1", age_days: 4 });
  });

  it("refuses a version the index does not hold and an age it never freezes, before any query", async () => {
    const { exec } = ae({});
    await expect(compareView(store(), config, { a: "1.1.2' OR 1=1" }, NOW)).rejects.toThrow(CompareRequestError);
    await expect(compareView(store(), config, { a: "1.1.2", age: "5" }, NOW)).rejects.toThrow("age must be one of 1, 3, 7, 14");
    expect(exec).not.toHaveBeenCalled();
  });

  it("says why when there is nothing to compare", async () => {
    ae({});
    expect((await compareView(new FakeStore(), config, {}, NOW)).reason).toBe("no release index yet");
    expect((await compareView(store(), config, { a: "1.1.0" }, NOW)).reason).toBe("no stable release before 1.1.0");
  });
});
