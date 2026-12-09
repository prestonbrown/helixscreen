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
  it("is ok when the two releases match", () => {
    const v = releaseVerdict(sample(), sample());
    expect(v.verdict).toBe("ok");
    expect(v.metrics.every((m) => m.call === "same")).toBe(true);
  });

  it("regresses when four times the devices crash on 200 devices", () => {
    const a = sample({ crash_devices: 12 });
    expect(callOf(a, sample(), "crash_free")).toBe("worse");
    expect(releaseVerdict(a, sample()).verdict).toBe("regressed");
  });

  it("calls it better the other way round", () => {
    expect(callOf(sample(), sample({ crash_devices: 12 }), "crash_free")).toBe("better");
  });

  // The stored weekly reports' false alarms: one or two crashing devices.
  it("stays quiet on two crashing devices of 98 against none", () => {
    const a = sample({ session_devices: 98, crash_devices: 2 });
    const b = sample({ session_devices: 100, crash_devices: 0 });
    expect(callOf(a, b, "crash_free")).toBe("same");
    expect(releaseVerdict(a, b).verdict).toBe("ok");
  });

  it("needs three crashing devices however small the population", () => {
    const a = sample({ session_devices: 25, crash_devices: 2 });
    const b = sample({ session_devices: 2000, crash_devices: 0 });
    expect(callOf(a, b, "crash_free")).toBe("same");
  });

  it("needs a drop of at least a point however large the population", () => {
    const a = sample({ session_devices: 100000, crash_devices: 1300 });
    const b = sample({ session_devices: 100000, crash_devices: 1000 });
    expect(callOf(a, b, "crash_free")).toBe("same");
  });

  it("is too early under 20 devices on the new release", () => {
    const a = sample({ session_devices: 19, crash_devices: 10 });
    const v = releaseVerdict(a, sample());
    expect(v.verdict).toBe("too_early");
    expect(v.metrics.find((m) => m.metric === "crash_free")?.call).toBe("too_few");
  });

  it("compares crash rate per session", () => {
    expect(callOf(sample({ crashes: 20 }), sample(), "crash_rate")).toBe("worse");
    expect(callOf(sample({ crashes: 2 }), sample({ crashes: 0 }), "crash_rate")).toBe("same");
  });

  it("compares app hangs per device-hour only when both report them", () => {
    const a = sample({ hangs: 15, device_hours: 1000 });
    const b = sample({ hangs: 3, device_hours: 1000 });
    expect(callOf(a, b, "hang_rate")).toBe("worse");
    expect(releaseVerdict(a, b).verdict).toBe("regressed");
    expect(releaseVerdict(sample(), sample()).metrics.some((m) => m.metric === "hang_rate")).toBe(false);
  });

  it("watches, never regresses, on update failures and print success", () => {
    const a = sample({ update_failures: 15, update_successes: 85, print_successes: 600, print_total: 1000 });
    const v = releaseVerdict(a, sample());
    expect(v.metrics.find((m) => m.metric === "update_failure")?.call).toBe("worse");
    expect(v.metrics.find((m) => m.metric === "print_success")?.call).toBe("worse");
    expect(v.verdict).toBe("watch");
  });

  it("is too few with under 20 update attempts or 50 prints", () => {
    const a = sample({ update_failures: 5, update_successes: 10, print_successes: 10, print_total: 40 });
    expect(callOf(a, sample(), "update_failure")).toBe("too_few");
    expect(callOf(a, sample(), "print_success")).toBe("too_few");
  });

  it("watches a p95 frame or RSS rise past its threshold", () => {
    const a = sample({ p95_frame_ms: 13, p95_rss_kb: 100000 });
    const b = sample({ p95_frame_ms: 10, p95_rss_kb: 100000 });
    expect(callOf(a, b, "p95_frame")).toBe("worse");
    expect(callOf(a, b, "p95_rss")).toBe("same");
    expect(callOf(sample({ p95_frame_ms: 11 }), b, "p95_frame")).toBe("same");
    expect(callOf(b, a, "p95_frame")).toBe("better");
  });

  it("carries the values and the p it decided on", () => {
    const m = releaseVerdict(sample({ crash_devices: 12 }), sample()).metrics.find((x) => x.metric === "crash_free")!;
    expect(m.a).toBeCloseTo(0.94, 9);
    expect(m.b).toBeCloseTo(0.985, 9);
    expect(m.p).toBeCloseTo(0.015933520756, 9);
  });
});
