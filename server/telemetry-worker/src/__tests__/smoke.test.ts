// SPDX-License-Identifier: GPL-3.0-or-later
import { readFileSync } from "node:fs";
import { resolve } from "node:path";
import { describe, expect, it } from "vitest";
import {
  FILTERED_ENDPOINTS,
  UNFILTERED_ENDPOINTS,
  filterSets,
  DEFAULT_DELAY_MS,
  formatSmokeTable,
  parseSmokeArgs,
  passed,
  pickMatrix,
  releasesVersionsPath,
  shouldRetry,
} from "../../scripts/smoke";

describe("formatSmokeTable", () => {
  it("marks each row against its expected status, retried ones included", () => {
    // [status, expected, retried, the row's line, passes]
    const table: [number | string, number, boolean, RegExp, boolean][] = [
      [200, 200, false, /^PASS +200 +health 7d/, true],
      [200, 400, false, /^FAIL +200 +health 7d/, false],
      ["fetch failed", 200, false, /^FAIL +fetch failed/, false],
      [200, 200, true, /^PASS \(retry\) +200 +health 7d/, true],
      [502, 200, true, /^FAIL +502/, false],
    ];
    const rows = table.map(([status, expected, retried]) => ({ label: "health 7d", path: "/p", expected, status, retried }));
    table.forEach(([status, , , line, ok], i) => {
      expect(passed(rows[i]), `row ${i}: ${status}`).toBe(ok);
      expect(formatSmokeTable([rows[i]]).split("\n")[0], `row ${i}: ${status}`).toMatch(line);
    });
    expect(formatSmokeTable(rows.slice(0, 2))).toContain("1/2 passed, 1 FAILED");
    expect(formatSmokeTable([rows[0]])).toMatch(/1\/1 passed$/);
  });
});

describe("pickMatrix / filterSets", () => {
  it("picks the newest two versions and the busiest model, and leaves out what it has no value for", () => {
    const m = pickMatrix({
      versions: [{ name: "1.0.4" }, { name: "1.0.10" }, { name: "0.99.118" }],
      printer_models: [
        { name: "A", count: 3 },
        { name: "Voron 2.4", count: 9 },
      ],
    });
    expect(m).toEqual({ newestVersion: "1.0.10", newestTwo: ["1.0.10", "1.0.4"], topModel: "Voron 2.4" });
    expect(releasesVersionsPath(m)).toBe("/v1/dashboard/releases?range=30d&versions=1.0.10,1.0.4");
    expect(releasesVersionsPath(pickMatrix({ versions: [{ name: "1.1.0-beta.8" }] }))).toBe(
      "/v1/dashboard/releases?range=30d&versions=1.1.0-beta.8",
    );
    expect(releasesVersionsPath(pickMatrix({}))).toBeNull();
    expect(filterSets({ newestVersion: "1.1.0-beta.8", topModel: "Voron 2.4" }).map((s) => s.qs)).toEqual([
      "",
      "platform=pi",
      "version=1.1.0-beta.8",
      "model=Voron%202.4",
      "board=rpi4",
    ]);
    expect(filterSets({}).map((s) => s.qs)).toEqual(["", "platform=pi", "board=rpi4"]);
  });
});

describe("smoke endpoint coverage", () => {
  it("lists every /v1/dashboard/ route index.ts serves", () => {
    const src = readFileSync(resolve(__dirname, "../index.ts"), "utf8");
    const served = new Set<string>();
    for (const m of src.matchAll(/url\.pathname === "\/v1\/dashboard\/([a-z\/-]+)"/g)) served.add(m[1]);
    expect(served.size).toBeGreaterThan(10);
    const covered = new Set([...FILTERED_ENDPOINTS, ...UNFILTERED_ENDPOINTS, "device/", "reports/"]);
    for (const route of served) expect(covered.has(route), route).toBe(true);
    expect(src).toContain('startsWith("/v1/dashboard/device/")');
    expect(src).toContain('startsWith("/v1/dashboard/reports/")');
  });
});

describe("parseSmokeArgs", () => {
  it("takes a base URL and --delay-ms in either order, and rejects anything else", () => {
    const table: [string[], string, number][] = [
      [[], "https://telemetry.helixscreen.org", DEFAULT_DELAY_MS],
      [["http://localhost:8787/", "--delay-ms", "50"], "http://localhost:8787", 50],
      [["--delay-ms", "0", "http://x"], "http://x", 0],
    ];
    for (const [argv, base, delayMs] of table) expect(parseSmokeArgs(argv), argv.join(" ")).toEqual({ base, delayMs });
    for (const argv of [["--delay-ms"], ["--delay-ms", "-1"], ["--delay-ms", "fast"], ["--delay-ms", "1.5"], ["--bogus"]])
      expect(() => parseSmokeArgs(argv), argv.join(" ")).toThrow();
  });
});

describe("shouldRetry", () => {
  it("retries only a 5xx the request did not expect", () => {
    const table: [number | string, number, boolean][] = [
      [502, 200, true],
      [500, 200, true],
      [599, 404, true],
      [200, 200, false],
      [404, 200, false],
      [600, 200, false],
      ["fetch failed", 200, false],
    ];
    for (const [status, expected, retry] of table) expect(shouldRetry(status, expected), `${status}`).toBe(retry);
  });
});
