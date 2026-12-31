// SPDX-License-Identifier: GPL-3.0-or-later
import { describe, expect, it } from "vitest";
import {
  filterSets,
  DEFAULT_DELAY_MS,
  parseSmokeArgs,
  pickMatrix,
  releasesVersionsPath,
} from "../../scripts/smoke";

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
