// SPDX-License-Identifier: GPL-3.0-or-later
import { describe, expect, it } from "vitest";
import { releaseVerdict, type ReleaseSample } from "../release_verdict";

const sample = (over: Partial<ReleaseSample> = {}): ReleaseSample => ({
  session_devices: 200,
  crash_devices: 3,
  sessions: 2000,
  crashes: 4,
  update_failures: 1,
  update_successes: 99,
  print_successes: 700,
  print_total: 1000,
  ...over,
});

const callOf = (a: ReleaseSample, b: ReleaseSample, metric: string) =>
  releaseVerdict(a, b).metrics.find((m) => m.metric === metric)?.call;

describe("releaseVerdict", () => {
  it("calls each metric only past its floors", () => {
    const s = sample;
    const hangs = (n: number) => s({ hangs: n, device_hours: 1000 });
    const frames = (ms: number) => s({ p95_frame_ms: ms, p95_rss_kb: 100000 });
    const worseSoft = s({ update_failures: 15, update_successes: 85, print_successes: 600, print_total: 1000 });
    const few = s({ update_failures: 5, update_successes: 10, print_successes: 10, print_total: 40 });
    // [case, new release, baseline, metric, its call, the verdict]
    const table: [string, ReleaseSample, ReleaseSample, string, string | undefined, string][] = [
      ["matching", s(), s(), "crash_free", "same", "ok"],
      ["four times the devices crash", s({ crash_devices: 12 }), s(), "crash_free", "worse", "regressed"],
      ["the other way round", s(), s({ crash_devices: 12 }), "crash_free", "better", "ok"],
      // One or two crashing devices are noise.
      ["2 of 98 against none", s({ session_devices: 98, crash_devices: 2 }), s({ session_devices: 100, crash_devices: 0 }), "crash_free", "same", "ok"],
      ["fewer than 3 crashing", s({ session_devices: 25, crash_devices: 2 }), s({ session_devices: 2000, crash_devices: 0 }), "crash_free", "same", "ok"],
      ["drop under a point", s({ session_devices: 100000, crash_devices: 1300 }), s({ session_devices: 100000, crash_devices: 1000 }), "crash_free", "same", "ok"],
      ["under 20 devices", s({ session_devices: 19, crash_devices: 10 }), s(), "crash_free", "too_few", "too_early"],
      ["crash rate per session", s({ crashes: 20 }), s(), "crash_rate", "worse", "regressed"],
      ["2 crashes against none", s({ crashes: 2 }), s({ crashes: 0 }), "crash_rate", "same", "ok"],
      ["hangs per device-hour", hangs(15), hangs(3), "hang_rate", "worse", "regressed"],
      ["hangs not reported", s(), s(), "hang_rate", undefined, "ok"],
      ["update failures", worseSoft, s(), "update_failure", "worse", "watch"],
      ["print success", worseSoft, s(), "print_success", "worse", "watch"],
      ["under 20 update attempts", few, s(), "update_failure", "too_few", "ok"],
      ["under 50 prints", few, s(), "print_success", "too_few", "ok"],
      ["p95 frame rise", frames(13), frames(10), "p95_frame", "worse", "watch"],
      ["p95 rss flat", frames(13), frames(10), "p95_rss", "same", "watch"],
      ["p95 frame under the threshold", frames(11), frames(10), "p95_frame", "same", "ok"],
      ["p95 frame fall", frames(10), frames(13), "p95_frame", "better", "ok"],
    ];
    for (const [name, a, b, metric, call, verdict] of table)
      expect([callOf(a, b, metric), releaseVerdict(a, b).verdict], name).toEqual([call, verdict]);
  });

  it("carries the values and the p it decided on", () => {
    const m = releaseVerdict(sample({ crash_devices: 12 }), sample()).metrics.find((x) => x.metric === "crash_free")!;
    expect(m.a).toBeCloseTo(0.94, 9);
    expect(m.b).toBeCloseTo(0.985, 9);
    expect(m.p).toBeCloseTo(0.015933520756, 9);
  });
});
