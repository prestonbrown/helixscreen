// SPDX-License-Identifier: GPL-3.0-or-later
import { describe, it, expect, afterEach, vi } from "vitest";
import { classifyHangs, type HangCause, type HangRow, type MemSnapshot, type MemWarning } from "../hang_cause";
import { buildHealth, type HealthRowKey } from "../health";
import { findingsFromHealth } from "../loop/findings";
import {
  HANG_APP_RSS_SHARE,
  HANG_HOST_MEMORY_LOW_MB,
  HANG_SNAPSHOT_WINDOW_SEC,
  HANG_SUSPENDED_STALL_SEC,
  HANG_UPLOAD_BATCH_SEC,
  HANG_WARNING_WINDOW_SEC,
} from "../loop/thresholds";
import { fetchHealth } from "../health_source";
import { hangSnapshotsSql, hangWarningsSql, SQL_FALSE } from "../queries";
import { col } from "../schema";

const HANG_UPTIME = 100_000;
const T0 = Date.UTC(2026, 10, 21, 12, 0, 0);

const hang = (over: Partial<HangRow> = {}): HangRow => ({
  device: "d1",
  at: T0,
  uptimeSec: HANG_UPTIME,
  memAvailableMb: null,
  pressure: "",
  platform: "",
  appVersion: "",
  context: "",
  mainState: "",
  mainWchan: "",
  weight: 1,
  ...over,
});
/** A snapshot of the hang's upload taken `secondsBefore` of uptime before the hang. */
const snap = (secondsBefore: number, availableMb: number, device = "d1", atOffsetMs = 0): MemSnapshot => ({
  device,
  at: T0 + atOffsetMs,
  uptimeSec: HANG_UPTIME - secondsBefore,
  availableMb,
});
/** A memory warning of the hang's upload taken `secondsBefore` of uptime before the hang; the app holds 50 of the host's 972 MB. */
const warn = (secondsBefore: number, over: Partial<MemWarning> = {}): MemWarning => ({
  device: "d1",
  at: T0,
  uptimeSec: HANG_UPTIME - secondsBefore,
  level: "warning",
  reason: "available_warning",
  rssKb: 50 * 1024,
  totalMb: 972,
  ...over,
});

type Row = [string, Partial<HangRow>, MemSnapshot[], MemWarning[], HangCause];

/** Every row's cause, by the row's name. */
const decide = (table: Row[]) => {
  for (const [name, over, snaps, warns, cause] of table) {
    expect(classifyHangs([hang(over)], snaps, warns)[0].cause, name).toBe(cause);
  }
};

const LOW = HANG_HOST_MEMORY_LOW_MB - 1;
const UP = HANG_UPLOAD_BATCH_SEC * 1000;
const growth = { level: "elevated", reason: "growth" } as const;

describe("classifyHangs", () => {
  it("decides by the hang's own memory fields when it has them", () => {
    decide([
      ["below the threshold", { memAvailableMb: LOW }, [], [], "host_memory"],
      ["at the threshold", { memAvailableMb: HANG_HOST_MEMORY_LOW_MB }, [], [], "app_blocked"],
      ["0 MB is a reading", { memAvailableMb: 0 }, [], [], "host_memory"],
      ["critical pressure, plenty free", { memAvailableMb: 900, pressure: "critical" }, [], [], "host_memory"],
      ["critical pressure alone", { pressure: "critical" }, [], [], "host_memory"],
      ["warning pressure, plenty free", { memAvailableMb: 900, pressure: "warning" }, [], [], "app_blocked"],
      ["snapshot ignored", { memAvailableMb: 900 }, [snap(1, 5)], [], "app_blocked"],
      ["warning ignored", { memAvailableMb: 900 }, [], [warn(60)], "app_blocked"],
    ]);
  });

  it("reads an older hang by the last snapshot of its upload before it", () => {
    // 24 hourly snapshots from one upload, all with one stored time; only the 14th reads low.
    const day = Array.from({ length: 24 }, (_, i) => ({
      device: "d1",
      at: T0,
      uptimeSec: 1000 + i * 3600,
      availableMb: i === 13 ? 5 : 800,
    }));
    decide([
      ["largest uptime is high", {}, [snap(3000, 5), snap(600, 500)], [], "app_blocked"],
      ["largest uptime is low", {}, [snap(3000, 500), snap(600, 5)], [], "host_memory"],
      ["whatever their order", {}, [snap(600, 5), snap(3000, 500)], [], "host_memory"],
      ["right hour of a day", { uptimeSec: 1000 + 13 * 3600 + 1800 }, day, [], "host_memory"],
      ["the hour after", { uptimeSec: 1000 + 14 * 3600 + 1800 }, day, [], "app_blocked"],
      ["below the threshold", {}, [snap(5, LOW)], [], "host_memory"],
      ["at the threshold", {}, [snap(5, HANG_HOST_MEMORY_LOW_MB)], [], "app_blocked"],
      ["no snapshot", {}, [], [], "unknown"],
      ["past the window", {}, [snap(HANG_SNAPSHOT_WINDOW_SEC + 1, 5)], [], "unknown"],
      ["at the window", {}, [snap(HANG_SNAPSHOT_WINDOW_SEC, 5)], [], "host_memory"],
      ["the hang's own second", {}, [snap(0, 5)], [], "host_memory"],
      ["after the hang", {}, [snap(-5, 5)], [], "unknown"],
      ["another upload", {}, [snap(60, 5, "d1", UP + 1000)], [], "unknown"],
      ["edge of the upload", {}, [snap(60, 5, "d1", UP)], [], "host_memory"],
      ["an earlier boot", { uptimeSec: 500 }, [{ device: "d1", at: T0, uptimeSec: 80_000, availableMb: 5 }], [], "unknown"],
      ["hang without uptime", { uptimeSec: 0 }, [snap(60, 5)], [], "unknown"],
      // Uptime zero is also how a row without an uptime reads.
      ["row of uptime zero", { uptimeSec: 500 }, [{ device: "d1", at: T0, uptimeSec: 0, availableMb: 5 }], [], "unknown"],
      ["another device", {}, [snap(5, 5, "other")], [], "unknown"],
    ]);
  });

  it("reads an older hang by a memory warning before it", () => {
    const low = (reason: string, level = "warning") => [warn(600, { reason, level } as Partial<MemWarning>)];
    const not = (over: object) => [warn(60, over as Partial<MemWarning>)];
    decide([
      ["available_warning", {}, [], low("available_warning"), "host_memory"],
      ["available_critical", {}, [], low("available_critical", "critical"), "host_memory"],
      ["sustained_low_available", {}, [], low("sustained_low_available", "critical"), "host_memory"],
      ["at the window", {}, [], [warn(HANG_WARNING_WINDOW_SEC)], "host_memory"],
      ["past the window", {}, [], [warn(HANG_WARNING_WINDOW_SEC + 1)], "unknown"],
      ["the hang's own second", {}, [], [warn(0)], "host_memory"],
      ["after the hang", {}, [], [warn(-5)], "unknown"],
      ["row of uptime zero", { uptimeSec: 500 }, [], [warn(0, { uptimeSec: 0 })], "unknown"],
      ["hang without uptime", { uptimeSec: 0 }, [], [warn(60)], "unknown"],
      ["edge of the upload", {}, [], not({ at: T0 + UP }), "host_memory"],
      ["another upload", {}, [], not({ at: T0 + UP + 1000 }), "unknown"],
      ["another device", {}, [], not({ device: "other" }), "unknown"],
      ["level elevated", {}, [], not({ level: "elevated" }), "unknown"],
      ["level none", {}, [], not({ level: "none" }), "unknown"],
      ["rss_warning", {}, [], not({ reason: "rss_warning" }), "unknown"],
      ["rss_critical", {}, [], not({ reason: "rss_critical" }), "unknown"],
      ["growth", {}, [], not({ reason: "growth" }), "unknown"],
      ["hysteresis", {}, [], not({ reason: "hysteresis" }), "unknown"],
      ["no reason", {}, [], not({ reason: "" }), "unknown"],
      ["beats an earlier snapshot", {}, [snap(3000, 500)], [warn(600)], "host_memory"],
      ["growth only, low snapshot", {}, [snap(3000, 5)], [warn(60, growth)], "host_memory"],
      ["growth only, high snapshot", {}, [snap(3000, 500)], [warn(60, growth)], "app_blocked"],
    ]);
  });

  it("calls low memory the app's when it held more of the host than the share", () => {
    // The app `mb` MB over its share of a 256 MB host, `secondsBefore` the hang.
    const at = (secondsBefore: number, mb: number, over: Partial<MemWarning> = {}) =>
      warn(secondsBefore, { rssKb: HANG_APP_RSS_SHARE * 256 * 1024 + mb * 1024, totalMb: 256, ...over });
    const stale = { ...growth, uptimeSec: HANG_UPTIME - HANG_WARNING_WINDOW_SEC - 1 };
    const flagged = (level: "elevated" | "warning" | "critical", reason: string) =>
      [warn(600), warn(60, { rssKb: 18 * 1024, totalMb: 114, level, reason })];
    decide([
      ["by a warning", {}, [], [at(600, 10)], "app_blocked"],
      ["by a snapshot", {}, [snap(600, 5)], [at(600, 10, growth)], "app_blocked"],
      ["by its own fields", { memAvailableMb: 30, pressure: "critical" }, [], [at(600, 10)], "app_blocked"],
      ["at the share", {}, [], [at(600, 0)], "host_memory"],
      ["just over the share", {}, [], [at(600, 0.5)], "app_blocked"],
      ["under the share", {}, [snap(600, 5)], [at(600, -10, growth)], "host_memory"],
      ["newest warning under", {}, [], [at(600, 10), at(60, -10, growth)], "host_memory"],
      ["newest warning over", {}, [], [at(600, -10), at(60, 10, growth)], "app_blocked"],
      ["share from before the window", {}, [snap(600, 5)], [at(600, 10, stale)], "host_memory"],
      ["no host total", {}, [], [at(600, 10, { totalMb: 0 })], "host_memory"],
      ["no host total, snapshot", {}, [snap(600, 5)], [at(600, 10, { ...growth, totalMb: 0 })], "host_memory"],
      ["no evidence of low memory", {}, [], [at(600, 10, growth)], "unknown"],
      // The app at its normal size on the smallest board, and the smallest real case of it
      // starving its host (221 of 487 MB).
      ["32 of 114 MB", {}, [], [warn(300, { rssKb: 32 * 1024, totalMb: 114 })], "host_memory"],
      ["221 of 487 MB", {}, [], [warn(300, { rssKb: 221 * 1024, totalMb: 487 })], "app_blocked"],
      // The monitor's own RSS flag at a normal share is not the app starving its host.
      ["flagged growth", {}, [], flagged("elevated", "growth"), "host_memory"],
      ["flagged rss_warning", {}, [], flagged("warning", "rss_warning"), "host_memory"],
      ["flagged rss_critical", {}, [], flagged("critical", "rss_critical"), "host_memory"],
    ]);
  });

  it("calls a hang suspended for an old Android build or a stall past the line", () => {
    const line = HANG_SUSPENDED_STALL_SEC;
    const android = (appVersion: string, over: Partial<HangRow> = {}): Partial<HangRow> => ({ platform: "android", appVersion, ...over });
    const fg = android("1.2.0-alpha.2");
    const stalled = { context: `stalled_${line + 10}s` };
    decide([
      // Android builds that report no backgrounded stall of their own.
      ["android, no version", android("", { memAvailableMb: 900 }), [], [], "suspended"],
      ["android 1.1.0-rc.4", android("1.1.0-rc.4", { memAvailableMb: 900 }), [], [], "suspended"],
      ["android 1.2.0-alpha.1", android("1.2.0-alpha.1", { memAvailableMb: 900 }), [], [], "suspended"],
      ["android alpha.2", android("1.2.0-alpha.2", { memAvailableMb: 900 }), [], [], "app_blocked"],
      ["android alpha.10", android("1.2.0-alpha.10", { memAvailableMb: 900 }), [], [], "app_blocked"],
      ["android beta.1", android("1.2.0-beta.1", { memAvailableMb: 900 }), [], [], "app_blocked"],
      ["android 1.3.0", android("1.3.0", { memAvailableMb: 900 }), [], [], "app_blocked"],
      ["old android, memory low", android("1.2.0-alpha.1", { memAvailableMb: 5, pressure: "critical" }), [], [], "suspended"],
      ["old android, low snapshot", android("1.2.0-alpha.1"), [snap(5, 5)], [], "suspended"],
      ["old android, warning", android("1.2.0-alpha.1"), [], [warn(60)], "suspended"],
      ["old android, big app", android("1.2.0-alpha.1"), [], [warn(600, { rssKb: 200 * 1024, totalMb: 256 })], "suspended"],
      ["new android, no evidence", fg, [], [], "unknown"],
      ["new android, snapshot", fg, [snap(5, 5)], [], "host_memory"],
      ["new android, warning", fg, [], [warn(60)], "host_memory"],
      ["new android, long stall", { ...fg, context: "stalled_161s", memAvailableMb: 900 }, [], [], "suspended"],
      // Any platform. At the line the monitor thread was still sampling.
      ["past the line", { context: `stalled_${line + 1}s` }, [], [], "suspended"],
      ["pi, long past", { platform: "pi", context: "stalled_4071s" }, [], [], "suspended"],
      ["at the line", { context: `stalled_${line}s` }, [], [], "unknown"],
      ["at the line, low", { context: `stalled_${line}s`, memAvailableMb: 5 }, [], [], "host_memory"],
      ...["", "stalled_s", "161", "stalled_161s ", "resumed_161s"].map(
        (context): Row => [`no stall length: ${JSON.stringify(context)}`, { context }, [snap(5, 5)], [], "host_memory"],
      ),
      // A host thrashing out of memory starves the monitor thread too.
      ["stalled, low fields", { ...stalled, memAvailableMb: 5 }, [], [], "host_memory"],
      ["stalled, critical", { ...stalled, memAvailableMb: 900, pressure: "critical" }, [], [], "host_memory"],
      ["stalled, warning", stalled, [], [warn(300)], "host_memory"],
      ["stalled, big app", stalled, [], [warn(300, { rssKb: 110 * 1024, totalMb: 114 })], "app_blocked"],
      ["stalled, memory fine", { ...stalled, memAvailableMb: 900 }, [], [], "suspended"],
      ["stalled alone", stalled, [], [], "suspended"],
      ["stalled, growth only", stalled, [], [warn(300, growth)], "suspended"],
      // A snapshot may be an hour old.
      ["stalled, low snapshot", stalled, [snap(3000, 5)], [], "suspended"],
    ]);
  });
});

const KEYS: HealthRowKey[] = [
  "actives_cur", "actives_prev", "top_versions", "release_cur", "release_prev",
  "release_devices_cur", "release_devices_prev", "prints_cur", "prints_prev",
  "print_sessions_cur", "print_sessions_prev", "errors_cur", "errors_prev", "errors_baseline",
  "errors_by_device", "hangs_cur", "hangs_prev", "hang_snapshots", "hang_warnings", "crashes_cur", "crashes_prev",
  "cdn_latest", "kind_days",
];
const rows = (over: Partial<Record<HealthRowKey, unknown[]>>) =>
  ({ ...Object.fromEntries(KEYS.map((k) => [k, []])), ...over }) as Record<HealthRowKey, unknown[]>;

const hangRow = (device: string, mem: number, extra: object = {}) => ({
  device,
  at: T0 / 1000,
  uptime: HANG_UPTIME,
  mem,
  pressure: "",
  weight: 1,
  ...extra,
});
const hangCode = { category: "ui", code: "main_loop_hang" };

/** Ten hangs from ten devices: `lowMem` of them with the host out of memory (mem is stored + 1). */
function tenHangs(lowMem: number) {
  return Array.from({ length: 10 }, (_, i) => hangRow(`d${i}`, i < lowMem ? 11 : 501));
}

describe("a main_loop_hang finding", () => {
  const build = (over: Partial<Record<HealthRowKey, unknown[]>>) =>
    buildHealth(
      rows({
        errors_cur: [{ ...hangCode, count: over.hangs_cur?.length, devices: over.hangs_cur?.length }],
        ...over,
      }),
      "2026-11-24",
    );
  /** Ten hangs this week, `lowMem` of them with the host out of memory, against one app-blocked hang last week. */
  const week = (lowMem: number) => ({
    errors_prev: [{ ...hangCode, count: 1, devices: 1 }],
    errors_baseline: [{ ...hangCode, count: 1 }],
    hangs_cur: tenHangs(lowMem),
    hangs_prev: [hangRow("p0", 501)],
  });
  const stored = (device: string, secondsBefore: number) => ({ device, at: T0 / 1000, uptime: HANG_UPTIME - secondsBefore });
  const warning = (device: string, rssMb: number, total: number, level = "warning", reason = "available_warning") =>
    ({ ...stored(device, 600), level, reason, rss: rssMb * 1024, total });
  const split = (suspended: number, host_memory: number, app_blocked: number, unknown: number) =>
    ({ split: { suspended, host_memory, app_blocked, unknown } });

  it("counts the app-blocked share, and carries the total and the split", () => {
    // Stored `mem` and `available` are the reading + 1; 0 is none.
    const table: [string, Partial<Record<HealthRowKey, unknown[]>>, object][] = [
      ["host explains the rise", week(7), { cur: 3, prev: 1, devices: 3, total: 10, status: "steady", ...split(0, 7, 3, 0) }],
      ["app blocked", week(0), { cur: 10, status: "rising" }],
      ["every hang the host", week(10), { cur: 0, status: "steady" }],
      ["nothing classified", { hangs_cur: [hangRow("a", 0), hangRow("b", 0), hangRow("c", 0)] }, { cur: 0, prev: 0, total: 3, ...split(0, 0, 0, 3) }],
      [
        "suspended count in neither",
        {
          hangs_cur: [
            hangRow("a", 501, { platform: "android" }),
            hangRow("b", 11, { platform: "android" }),
            hangRow("c", 0, { context: "stalled_161s" }),
            hangRow("d", 11),
            hangRow("e", 501),
          ],
        },
        { cur: 1, prev: 0, devices: 1, total: 5, status: "new", ...split(3, 1, 1, 0) },
      ],
      [
        "every hang suspended",
        { hangs_cur: [hangRow("a", 0, { platform: "android" }), hangRow("b", 0, { context: "stalled_4071s" })] },
        { cur: 0, devices: 0, total: 2, status: "steady", ...split(2, 0, 0, 0) },
      ],
      [
        "by snapshot",
        {
          hangs_cur: [hangRow("a", 0), hangRow("b", 0), hangRow("c", 0)],
          hang_snapshots: [{ ...stored("a", 600), available: 12 }, { ...stored("b", 600), available: 501 }],
        },
        split(0, 1, 1, 1),
      ],
      [
        "by warning",
        {
          hangs_cur: [hangRow("a", 0), hangRow("b", 0), hangRow("c", 0)],
          hang_warnings: [warning("a", 50, 972), warning("b", 50, 972, "elevated", "growth")],
        },
        split(0, 1, 0, 2),
      ],
      [
        "warning stored as text",
        {
          hangs_cur: [hangRow("a", 0)],
          hang_warnings: [warning("a", 50, 485, "critical", "System available 19MB below critical threshold 32MB")],
        },
        split(0, 1, 0, 0),
      ],
      [
        "app held most of the host",
        { hangs_cur: [hangRow("a", 0), hangRow("b", 0)], hang_warnings: [warning("a", 110, 256), warning("b", 50, 972)] },
        { cur: 1, devices: 1, total: 2, ...split(0, 1, 1, 0) },
      ],
    ];
    for (const [name, over, want] of table) expect(build(over).errors[0], name).toMatchObject(want);
  });

  it("classifies by snapshot alone when there are no warning rows, and leaves other codes to the aggregate", () => {
    const r = rows({
      errors_cur: [{ ...hangCode, count: 1, devices: 1 }, { category: "ui", code: "other", count: 4, devices: 2 }],
      hangs_cur: [hangRow("a", 0)],
      hang_snapshots: [{ ...stored("a", 600), available: 12 }],
    });
    Reflect.deleteProperty(r, "hang_warnings");
    const errors = buildHealth(r, "2026-11-24").errors;
    expect(errors.find((e) => e.code === "main_loop_hang")).toMatchObject(split(0, 1, 0, 0));
    const other = errors.find((e) => e.code === "other")!;
    expect(other).toMatchObject({ cur: 4, devices: 2 });
    expect(other.split).toBeUndefined();
  });

  it("shows the split in the issue summary and files on the app-blocked count", () => {
    const f = findingsFromHealth(build(week(7)), [], "2026-W47");
    expect(f[0].summary).toMatchObject({
      count: 3,
      hangs_app_blocked: 3,
      hangs_host_out_of_memory: 7,
      hangs_app_suspended: 0,
      hangs_cause_unknown: 0,
    });
    expect(f[0].actions).not.toContain("issue");
    expect(findingsFromHealth(build(week(0)), [], "2026-W47")[0].actions).toContain("issue");
  });
});

describe("hang queries", () => {
  it("reads snapshots only for the named devices, sanitized", () => {
    const sql = hangSnapshotsSql(["a1", "b'; DROP"], [0, 15]);
    expect(sql).toContain("IN ('a1',");
    expect(sql).not.toContain("DROP TABLE");
    expect(sql).not.toContain("b';");
    expect(hangSnapshotsSql([], [0, 15])).toContain(SQL_FALSE);
  });
  it("reads the warnings of the named uploads only, sanitized, each upload once", () => {
    const sql = hangWarningsSql([{ device: "a1", at: 1000 }, { device: "a1", at: 1000 }, { device: "b'; DROP", at: 2000 }]);
    expect(sql).toContain("index1 = 'memory_warning'");
    expect(sql.match(/'a1'/g)).toHaveLength(1);
    expect(sql).toContain(`${col("memory_warning", "device_id")} = 'b DROP'`);
    expect(sql).not.toContain("';");
    expect(sql).toContain(`toUnixTimestamp(timestamp) >= ${1000 - HANG_UPLOAD_BATCH_SEC}`);
    expect(sql).toContain(`toUnixTimestamp(timestamp) <= ${2000 + HANG_UPLOAD_BATCH_SEC}`);
    expect(hangWarningsSql([])).toContain(SQL_FALSE);
  });
});

describe("fetchHealth hang causes", () => {
  afterEach(() => vi.unstubAllGlobals());

  const storedAt = 1_700_000_000;
  const oneHang = { device: "d0", at: storedAt, uptime: HANG_UPTIME, mem: 0, pressure: "", platform: "pi", weight: 1 };
  /** Answers the Health queries with `hangs`, their error row and `warnings` for the warning query; returns each SQL asked. */
  const serve = (warnings: unknown[] | Response, hangs: object[] = [oneHang]): string[] => {
    const asked: string[] = [];
    vi.stubGlobal("fetch", async (_url: string, init: { body: string }) => {
      const sql = init.body;
      asked.push(sql);
      const respond = (data: unknown) => new Response(JSON.stringify({ data }), { status: 200 });
      if (sql.includes("'memory_warning'")) return warnings instanceof Response ? warnings : respond(warnings);
      if (sql.includes("'main_loop_hang'")) return respond(hangs);
      if (sql.trimEnd().endsWith("GROUP BY category, code")) {
        return respond([{ category: "ui", code: "main_loop_hang", count: hangs.length, devices: hangs.length }]);
      }
      return respond([]);
    });
    return asked;
  };
  const warningQueries = (asked: string[]): string[] => asked.filter((sql) => sql.includes("'memory_warning'"));
  const health = () => fetchHealth({ accountId: "a", apiToken: "t" }, "2026-11-24");

  it("classifies from the hang rows and the warnings of the upload that hung", async () => {
    const hangs = [
      { ...oneHang, device: "d0" },
      { ...oneHang, device: "d1" },
      { ...oneHang, device: "d2", mem: 501, pressure: "none", platform: "android", version: "1.2.0-alpha.1" },
      { ...oneHang, device: "d3", mem: 501, pressure: "none", platform: "android", version: "1.2.0-alpha.2" },
    ];
    const warning = (device: string, rssMb: number, total: number) =>
      ({ device, at: storedAt, uptime: HANG_UPTIME - 600, level: "warning", reason: "available_warning", rss: rssMb * 1024, total });
    const asked = serve([warning("d0", 50, 972), warning("d1", 110, 256)], hangs);
    expect((await health()).errors[0]).toMatchObject({
      cur: 2,
      devices: 2,
      total: 4,
      split: { suspended: 1, host_memory: 1, app_blocked: 2, unknown: 0 },
    });
    const sql = warningQueries(asked)[0];
    expect(sql).toContain(`toUnixTimestamp(timestamp) >= ${storedAt - HANG_UPLOAD_BATCH_SEC}`);
    expect(sql).toContain(`toUnixTimestamp(timestamp) <= ${storedAt + HANG_UPLOAD_BATCH_SEC}`);
  });

  it("still shows the total, and logs, when a side query fails", async () => {
    const unknown = { suspended: 0, host_memory: 0, app_blocked: 0, unknown: 1 };
    // [failing query, log line, the row's count, its total, its split]
    const table: [string, string, number, number | undefined, object | undefined][] = [
      ["'memory_snapshot'", "hang snapshots failed", 1, undefined, undefined],
      ["'memory_warning'", "hang warnings failed", 0, 1, unknown],
    ];
    for (const [failing, message, cur, total, split] of table) {
      vi.stubGlobal("fetch", async (_url: string, init: { body: string }) => {
        const sql = init.body;
        if (sql.includes(failing)) return new Response("boom", { status: 500 });
        const data = sql.includes("'main_loop_hang'")
          ? [oneHang]
          : sql.trimEnd().endsWith("GROUP BY category, code")
            ? [{ category: "ui", code: "main_loop_hang", count: 1, devices: 1 }]
            : [];
        return new Response(JSON.stringify({ data }), { status: 200 });
      });
      const log = vi.spyOn(console, "error").mockImplementation(() => {});
      const error = (await health()).errors[0];
      expect([error.code, error.cur, error.total], failing).toEqual(["main_loop_hang", cur, total]);
      expect(error.split, failing).toEqual(split);
      expect(log, failing).toHaveBeenCalledWith(expect.stringContaining(message));
      log.mockRestore();
    }
  });

  it("asks once per hundred distinct uploads, not once per hundred hangs", async () => {
    const uploads = Array.from({ length: 150 }, (_, i) => ({ ...oneHang, device: `d${i % 50}`, at: storedAt + i }));
    const asked = serve([], [...uploads, ...uploads, ...uploads.slice(0, 100)]);
    await health();
    expect(warningQueries(asked)).toHaveLength(2);
  });
});
