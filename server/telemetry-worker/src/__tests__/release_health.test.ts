// SPDX-License-Identifier: GPL-3.0-or-later
import { describe, expect, it } from "vitest";
import { RELEASE_WARN, compareRelease, getJson, pickCandidate, type ReleaseRow } from "../../scripts/releaseHealth";

const row = (over: Partial<ReleaseRow> = {}): ReleaseRow => ({
  version: "1.0.3",
  active_devices: 100,
  crash_free_devices: 0.98,
  crash_rate: 0.01,
  update_failure_rate: 0.02,
  update_failures: 2,
  update_successes: 98,
  print_success_rate: 0.9,
  p95_frame_ms: 20,
  p95_rss_kb: 100000,
  ...over,
});
const warned = (c: ReleaseRow, b: ReleaseRow) => compareRelease(c, b).filter((v) => v.warn).map((v) => v.metric);

describe("compareRelease", () => {
  const W = RELEASE_WARN;
  const over = 0.0005;

  it("warns on a metric only past its threshold", () => {
    // [metric, baseline, the candidate's value at the threshold, the smallest step past it]
    const table: [string, keyof ReleaseRow, number, number, number][] = [
      ["crash-free devices", "crash_free_devices", 0.98, 0.98 - W.crashFreeDrop, -over],
      ["crash rate", "crash_rate", 0.02, 0.02 * W.crashRateRatio, over],
      // A tiny base makes any rise a big ratio, and from zero it is unbounded: the delta decides.
      ["crash rate", "crash_rate", 0.0001, 0.0001 + W.crashRateMinDelta, 0.0001],
      ["crash rate", "crash_rate", 0, W.crashRateMinDelta, 0.0001],
      ["update failure rate", "update_failure_rate", 0.02, 0.02 + W.updateFailureRise, over],
      ["print success rate", "print_success_rate", 0.9, 0.9 - W.printSuccessDrop, -over],
      ["p95 frame ms", "p95_frame_ms", 20, 20 * (1 + W.frameRise), 0.1],
      ["p95 rss kb", "p95_rss_kb", 100000, 100000 * (1 + W.rssRise), 100],
    ];
    expect(warned(row(), row())).toEqual([]);
    for (const [metric, key, base, at, step] of table) {
      const b = row({ [key]: base });
      expect(warned(row({ [key]: at }), b), `${metric} at, from ${base}`).not.toContain(metric);
      expect(warned(row({ [key]: at + step }), b), `${metric} past, from ${base}`).toContain(metric);
    }
  });

  it("never warns on a metric either side lacks", () => {
    const nulls = {
      crash_free_devices: null,
      crash_rate: null,
      update_failure_rate: null,
      print_success_rate: null,
      p95_frame_ms: null,
      p95_rss_kb: null,
    };
    expect(warned(row(nulls), row())).toEqual([]);
    expect(warned(row(), row(nulls))).toEqual([]);
    expect(compareRelease(row(nulls), row(nulls))).toHaveLength(6);
  });
});

describe("pickCandidate", () => {
  it("picks the newest prerelease of VERSION.txt's release", () => {
    const seen = ["1.0.3", "1.0.4", "1.1.0-beta.9", "1.1.0-beta.10", "1.1.0-beta.2", "1.2.0-beta.1"];
    expect(pickCandidate("1.1.0\n", seen)).toBe("1.1.0-beta.10");
    expect(pickCandidate("1.1.0-beta.11", seen)).toBe("1.1.0-beta.10");
  });

  it("ignores other releases and stable builds, and returns null when none was seen", () => {
    expect(pickCandidate("1.1.0", ["1.0.3", "1.0.4-beta.1", "1.1.0"])).toBeNull();
    expect(pickCandidate("1.1.0", [])).toBeNull();
  });
});

describe("getJson", () => {
  /** A fetch that never answers, and rejects the way fetch does when its signal aborts. */
  const stalled = (async (_url: string, init: RequestInit = {}) =>
    new Promise((_resolve, reject) => {
      init.signal?.addEventListener("abort", () => reject(init.signal!.reason));
    })) as unknown as typeof fetch;

  it("gives up on a stalled connection with a one-line reason", async () => {
    await expect(getJson("https://x.test/a", undefined, stalled, 10)).rejects.toThrow("https://x.test/a timed out after 0.01s");
  });
});
