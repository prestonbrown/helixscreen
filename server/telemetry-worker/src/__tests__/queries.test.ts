// SPDX-License-Identifier: GPL-3.0-or-later
import { describe, it, expect } from "vitest";
import * as queries from "../queries";
import {
  DELTA_KINDS,
  filterNotApplicable,
  filterFor,
  filterForKinds,
  releaseScorecardQueries,
  releaseStatsSql,
  SQL_FALSE,
  wAvg,
  wCountIf,
  type FilterParams,
} from "../queries";
import { col } from "../schema";

describe("filterFor", () => {
  it("filters on the kind's own column, and excludes a kind that lacks the field", () => {
    const is = (kind: string, field: string, list: string) => ` AND ${col(kind, field)} IN (${list})`;
    const none = ` AND ${SQL_FALSE}`;
    const table: [string, FilterParams | undefined, string][] = [
      ["print_outcome", { platform: "pi" }, is("print_outcome", "app_platform", "'pi'")],
      ["memory_warning", { model: "Voron 2.4" }, none],
      ["memory_snapshot", { board: "k1" }, none],
      ["session", { model: "Voron 2.4" }, is("session", "printer_model", "'Voron 2.4'")],
      ["hardware_profile", { model: "Voron 2.4" }, is("hardware_profile", "printer_model", "'Voron 2.4'")],
      ["crash", { board: "k1" }, is("crash", "app_board", "'k1'")],
      // Update events filter on the version the device was running.
      ["update_failed", { version: "1.0.0" }, is("update_failed", "from_version", "'1.0.0'")],
      ["update_success", { version: "1.0.0" }, is("update_success", "version", "'1.0.0'")],
      ["crash", { version: "1.0.0" }, is("crash", "app_version", "'1.0.0'")],
      ["session", { platform: "pi, k1", version: "1.0.0" }, is("session", "app_platform", "'pi', 'k1'") + is("session", "app_version", "'1.0.0'")],
      ["session", { model: "Creality K1 (Max)/A+" }, is("session", "printer_model", "'Creality K1 (Max)/A+'")],
      ["session", undefined, ""],
      ["session", {}, ""],
      ["memory_warning", { model: " , '" }, ""],
    ];
    for (const [kind, filters, clause] of table)
      expect(filterFor(kind, filters), `${kind} ${JSON.stringify(filters)}`).toBe(clause);
  });

  it("strips quotes, backslashes and semicolons", () => {
    expect(filterFor("session", { model: "x'; DROP\\\"" })).toBe(
      ` AND ${col("session", "printer_model")} IN ('x DROP')`,
    );
  });
});

describe("filterForKinds", () => {
  it("ORs one branch per kind that has the field, else one IN list or nothing", () => {
    const branch = (kind: string, field: string, value: string) => `(index1 = '${kind}' AND ${col(kind, field)} IN ('${value}'))`;
    const all = " AND index1 IN ('crash', 'session')";
    const table: [string[], FilterParams | undefined, string][] = [
      [["crash", "session"], { platform: "pi" }, ` AND (${branch("crash", "app_platform", "pi")} OR ${branch("session", "app_platform", "pi")})`],
      [["memory_warning", "session"], { model: "Voron 2.4" }, ` AND (${branch("session", "printer_model", "Voron 2.4")})`],
      [["memory_warning", "crash"], { model: "Voron 2.4" }, ` AND ${SQL_FALSE}`],
      [["crash", "session"], undefined, all],
      [["crash", "session"], { model: " , '" }, all],
    ];
    for (const [kinds, filters, clause] of table)
      expect(filterForKinds(kinds, filters), `${kinds} ${JSON.stringify(filters)}`).toBe(clause);
  });
});

/** The text between the parenthesis at `open` and its match. */
function parenBody(sql: string, open: number): string {
  let depth = 0;
  for (let i = open; i < sql.length; i++) {
    if (sql[i] === "(") depth++;
    else if (sql[i] === ")" && --depth === 0) return sql.slice(open + 1, i);
  }
  throw new Error(`unbalanced parenthesis at ${open}: ${sql.slice(open, open + 40)}`);
}

const WEIGHTS = ["_sample_interval", "device_weight", "delta_weight"];

/** Every count, sum and avg in `sql` that is not one of the weighted forms. */
function unweightedAggregates(sql: string): string[] {
  const bad: string[] = [];
  if (/\bcount\(\s*\)/.test(sql)) bad.push("count()");
  if (/\bavg\(/.test(sql)) bad.push("avg(");
  for (const m of sql.matchAll(/\b(sum|sumIf)\(/g)) {
    const open = m.index! + m[0].length - 1;
    const body = parenBody(sql, open);
    const ok =
      m[1] === "sumIf"
        ? WEIGHTS.some((w) => body.startsWith(`${w}, `))
        : WEIGHTS.some(
            (w) =>
              body === w ||
              (body.endsWith(` * ${w}`) &&
                body.startsWith("(") &&
                parenBody(body, 0).length === body.length - ` * ${w}`.length - 2),
          );
    if (!ok) bad.push(`${m[1]}(${body})`);
  }
  return bad;
}

describe("query builders", () => {
  const SINGLE_FILTERS: Array<FilterParams | undefined> = [
    undefined,
    { platform: "pi" },
    { version: "1.0.0" },
    { model: "Voron 2.4" },
    { board: "k1" },
  ];

  const builders = Object.entries(queries).filter(
    ([name]) => /Quer(y|ies)$/.test(name) && name !== "executeQuery" && name !== "aeCountsQuery",
  );

  function run(name: string, fn: unknown, filters?: FilterParams): string[] {
    if (name === "healthQueries") {
      return Object.values((fn as (f?: FilterParams, v?: string[]) => Record<string, string>)(filters, ["1.0.0", "v1.1.0"]));
    }
    const out =
      name === "crashListQuery"
        ? (fn as (d: number, l: number, f?: FilterParams) => string)(30, 10, filters)
        : name === "updateFailureGroupsQuery"
          ? (fn as (w: readonly [number, number]) => string)([0, 7])
        : name === "releaseWindowQueries"
          ? Object.values((fn as unknown as (w: unknown[]) => Record<string, string>)([{ version: "1.1.2", fromSec: 1000, toSec: 2000 }, { version: "1.1.1", fromSec: 500, toSec: 1500 }]))
        : name === "releaseScorecardQueries"
          ? (fn as (v: string[], d: number, f?: FilterParams) => string[])(["1.0.0", "v1.1.0"], 30, filters)
          : name === "usageSplitQueries"
          ? (fn as (d: number, f: FilterParams | undefined, s: string) => string[])(30, filters, "model")
          : name === "retentionQuery"
          ? (fn as (f?: FilterParams) => string)(filters)
          : name === "deviceQueries"
            ? (fn as unknown as (id: string) => string[])("0".repeat(64))
            : (fn as (d: number, f?: FilterParams) => string | string[])(30, filters);
    return Array.isArray(out) ? out : [out];
  }

  it("cover every dashboard builder", () => {
    expect(builders.length).toBeGreaterThan(14);
  });

  it("never nest a subquery inside a subquery, which the Analytics Engine SQL API refuses with a 422", () => {
    for (const [name, fn] of builders) {
      for (const f of [undefined, { platform: "pi", model: "Voron 2.4" }] as (FilterParams | undefined)[]) {
        for (const sql of run(name, fn, f)) expect(subqueryDepth(sql), `${name}: ${sql}`).toBeLessThanOrEqual(1);
      }
    }
  });

  it("weight every count, sum and avg by the sample interval under every filter", () => {
    for (const [name, fn] of builders) {
      for (const filters of SINGLE_FILTERS) {
        run(name, fn, filters).forEach((sql, i) => {
          expect(unweightedAggregates(sql), `${name}[${i}] ${JSON.stringify(filters)}`).toEqual([]);
        });
      }
    }
  });

  it("the checker catches each unweighted form", () => {
    expect(unweightedAggregates("SELECT count() FROM t")).toEqual(["count()"]);
    expect(unweightedAggregates("SELECT avg(x) FROM t")).toEqual(["avg("]);
    expect(unweightedAggregates("SELECT sum(x) FROM t")).toEqual(["sum(x)"]);
    expect(unweightedAggregates("SELECT sumIf(1, a = 1) FROM t")).toEqual(["sumIf(1, a = 1)"]);
    expect(unweightedAggregates("SELECT sum((a) * b) * _sample_interval FROM t")).toEqual([
      "sum((a) * b)",
    ]);
    expect(unweightedAggregates("SELECT sum((a) + (b) * _sample_interval) FROM t")).toEqual([
      "sum((a) + (b) * _sample_interval)",
    ]);
    expect(unweightedAggregates(`SELECT ${wAvg("x")}, ${wCountIf("y = 1")}, count(DISTINCT z) FROM t`)).toEqual([]);
  });
});

describe("releaseScorecardQueries", () => {
  it("sanitizes the version list", () => {
    const sql = releaseScorecardQueries(["v1.0.0'; DROP TABLE x --"], 30).join("\n");
    expect(sql).toContain("'1.0.0 DROP TABLE x --'");
    expect(sql).not.toContain("';");
  });

  it("matches nothing rather than emitting an empty IN list", () => {
    for (const sql of releaseScorecardQueries(["';"], 30)) {
      expect(sql).not.toMatch(/IN \(\s*\)/);
    }
  });
});

describe("filterNotApplicable", () => {
  it("names the filter that excludes every one of the kinds, else null", () => {
    const usage = ["panel_usage", "widget_interaction", "overlay_visit", "modal_open", "feature_action"];
    const table: [string[], FilterParams | undefined, string | null][] = [
      [["connection_stability", "screensaver_usage"], { model: "Voron 2.4" }, "model"],
      [["crash"], { model: "Voron 2.4", board: "k1" }, "model"],
      [["connection_stability"], { model: "Voron 2.4", board: "k1" }, "model"],
      [["connection_stability"], { board: "k1" }, null],
      [["panel_usage", "widget_interaction", "overlay_visit"], { board: "k1" }, null],
      [["panel_usage"], { platform: "pi" }, null],
      [["panel_usage"], undefined, null],
      [["panel_usage", "session"], { model: "Voron 2.4" }, null],
      [usage, { model: "Voron 2.4" }, null],
    ];
    for (const [kinds, filters, name] of table)
      expect(filterNotApplicable(kinds, filters), `${kinds} ${JSON.stringify(filters)}`).toBe(name);
  });
});

describe("queries over delta kinds", () => {
  const SKIP = new Set(["overviewQueries", "releaseScorecardQueries", "retentionQuery", "aeCountsQuery", "executeQuery", "deviceQueries", "healthQueries"]);
  const builders = Object.entries(queries).filter(
    ([name]) => /Quer(y|ies)$/.test(name) && !SKIP.has(name),
  ) as Array<[string, (d: number, l: number | undefined) => string | string[]]>;

  it("read only deduplicated schema-3 rows", () => {
    let checked = 0;
    for (const [name, fn] of builders) {
      const out =
        name === "crashListQuery"
          ? fn(30, 10)
          : name === "updateFailureGroupsQuery"
            ? (fn as unknown as (w: readonly [number, number]) => string)([0, 7])
            : name === "releaseWindowQueries"
              ? Object.values((fn as unknown as (w: unknown[]) => Record<string, string>)([{ version: "1.1.2", fromSec: 1000, toSec: 2000 }, { version: "1.1.1", fromSec: 500, toSec: 1500 }]))
              : fn(30, undefined);
      for (const sql of Array.isArray(out) ? out : [out]) {
        for (const kind of DELTA_KINDS) {
          if (!sql.includes(`'${kind}'`)) continue;
          checked++;
          expect(sql, `${name}: ${sql}`).toContain(`${col(kind, "schema_version")} >= 3`);
          // A distinct count and the first-use argMin come out the same over a resent copy.
          if (!sql.includes("as delta_era_devices") && !sql.includes("as days_to_first_use")) {
            const key = ["device_id", "boot_id", "snapshot_seq"].map((f) => col(kind, f)).join(", ");
            expect(sql, `${name}: ${sql}`).toContain(`GROUP BY ${key}`);
            expect(sql, `${name}: ${sql}`).toMatch(/FROM \(\s*SELECT/);
          }
        }
      }
    }
    expect(checked).toBeGreaterThan(10);
  });
});

describe("constant predicates", () => {
  const filterSets: FilterParams[] = [
    { model: "Voron 2.4" },
    { board: "k1" },
    { platform: "pi" },
    { version: "1.0.0" },
  ];
  it("never emit a bare integer as a boolean", () => {
    const builders = Object.entries(queries).filter(
      ([name, fn]) => name.endsWith("Queries") && name !== "releaseScorecardQueries" && name !== "retentionQuery" && name !== "deviceQueries" && name !== "healthQueries" && name !== "releaseWindowQueries" && typeof fn === "function",
    ) as [string, (days: number, f?: FilterParams) => string[]][];
    expect(builders.length).toBeGreaterThan(5);
    for (const [name, build] of builders) {
      for (const f of filterSets) {
        for (const sql of build(7, f)) {
          expect(sql, `${name} ${JSON.stringify(f)}`).not.toMatch(/AND 0\b|OR 0\b|AND 1\b(?! =)/);
        }
      }
    }
    for (const sql of releaseScorecardQueries([], 30)) expect(sql).not.toMatch(/AND 0\b|OR 0\b|AND 1\b(?! =)|\bWHERE 0\b/);
    for (const windows of [[], [{ version: "1.1.2", fromSec: 1000, toSec: 2000 }]]) {
      for (const sql of Object.values(queries.releaseWindowQueries(windows))) {
        expect(sql).not.toMatch(/AND 0\b|OR 0\b|AND 1\b(?! =)|\bWHERE 0\b/);
      }
    }
    for (const f of filterSets) {
      for (const [k, sql] of Object.entries(queries.healthQueries(f, ["1.0.0"]))) {
        expect(sql, `healthQueries.${k} ${JSON.stringify(f)}`).not.toMatch(/AND 0\b|OR 0\b|AND 1\b(?! =)|\bWHERE 0\b/);
      }
    }
  });
});

describe("release update failures", () => {
  it("does not count an update deferred because a print is running", () => {
    const sql = releaseStatsSql("timestamp >= NOW() - INTERVAL '7' DAY", ["1.0.4"]);
    const reason = col("update_failed", "reason");
    expect(sql).toContain(`sumIf(_sample_interval, index1 = 'update_failed' AND ${reason} != 'print_in_progress') as update_failures`);
  });
});

describe("frictionQueries", () => {
  const sqls = queries.frictionQueries(7);
  const prints = sqls.find((s) => s.includes("index1 = 'print_outcome'"))!;

  it("counts a print as after a recent run when the run was 0 to 7 days before, stored as 1 to 8", () => {
    for (const field of Object.values(queries.CALIBRATION_AGES)) {
      expect(prints).toContain(`${col("print_outcome", field)} >= 1 AND ${col("print_outcome", field)} <= 8`);
    }
  });
});

/** How deep SELECTs sit inside parenthesized subqueries: 0 for a flat query, 1 for FROM (SELECT ...). */
function subqueryDepth(sql: string): number {
  const open: boolean[] = [];
  let max = 0;
  for (let i = 0; i < sql.length; i++) {
    if (sql[i] === "(") {
      open.push(/^\(\s*SELECT\b/i.test(sql.slice(i, i + 40)));
      max = Math.max(max, open.filter(Boolean).length);
    } else if (sql[i] === ")") open.pop();
  }
  return max;
}

describe("Analytics Engine subquery depth", () => {
  it("measures nesting", () => {
    expect(subqueryDepth("SELECT a FROM t WHERE b IN (1, 2)")).toBe(0);
    expect(subqueryDepth("SELECT a FROM (SELECT a FROM t) GROUP BY a")).toBe(1);
    expect(subqueryDepth("SELECT a FROM (SELECT a FROM (SELECT a FROM t))")).toBe(2);
  });
});
