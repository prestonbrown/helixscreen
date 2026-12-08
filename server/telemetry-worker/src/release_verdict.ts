// SPDX-License-Identifier: GPL-3.0-or-later
// Whether one release does better, worse or the same as another, metric by metric, and the
// verdict over all of them. The release email, the alerts and the dashboard's compare view all
// call this; each renders the calls its own way. Pure, so the dashboard imports it.

import type { ReleaseCounts } from "./health";
import { fisherGreater, rateRatioGreater } from "./stats";
import {
  RELEASE_COMPARE_ALPHA,
  RELEASE_COMPARE_CRASH_FREE_DROP,
  RELEASE_COMPARE_FRAME_CHANGE,
  RELEASE_COMPARE_MIN_DEVICES,
  RELEASE_COMPARE_MIN_EVENTS,
  RELEASE_COMPARE_MIN_PRINTS,
  RELEASE_COMPARE_MIN_UPDATES,
  RELEASE_COMPARE_PRINT_SUCCESS_DROP,
  RELEASE_COMPARE_RSS_CHANGE,
  RELEASE_COMPARE_UPDATE_FAILURE_RISE,
} from "./loop/thresholds";

/** One release's counts over one window. Hangs and the p95s are optional: not every source has them. */
export interface ReleaseSample extends ReleaseCounts {
  /** App-blocked hangs (the Health split), with the device-hours they happened in. */
  hangs?: number;
  device_hours?: number;
  p95_frame_ms?: number | null;
  p95_rss_kb?: number | null;
}

export type MetricId =
  | "crash_free"
  | "crash_rate"
  | "hang_rate"
  | "update_failure"
  | "print_success"
  | "p95_frame"
  | "p95_rss";

/** Each metric as a reader names it. */
export const METRIC_NAMES: Record<MetricId, string> = {
  crash_free: "crash-free devices",
  crash_rate: "crashes per session",
  hang_rate: "app hangs per device-hour",
  update_failure: "update failure rate",
  print_success: "print success",
  p95_frame: "p95 frame time",
  p95_rss: "p95 memory",
};

export type Call = "better" | "same" | "worse" | "too_few";

/** A worse crash or hang metric is a regression; any other worse metric is worth watching. */
export type Severity = "regression" | "watch";

export interface MetricCall {
  metric: MetricId;
  severity: Severity;
  /** The metric's value on each release, null when that release has nothing to compute it from. */
  a: number | null;
  b: number | null;
  call: Call;
  /** The one-sided p of the direction called, for the metrics decided by a test. */
  p?: number;
}

export type Verdict = "ok" | "watch" | "regressed" | "too_early";

export interface ReleaseVerdict {
  verdict: Verdict;
  metrics: MetricCall[];
}

const ratio = (n: number, d: number): number | null => (d > 0 ? n / d : null);

/** One direction of a tested difference: the release with more of the bad thing and its p. */
interface Tested {
  /** p that A has more of the bad thing than B. */
  aWorse: number;
  /** p that B has more of it than A. */
  bWorse: number;
}

/**
 * The call for a tested metric. `badA`/`badB` are each release's count of the bad event, `gap`
 * how far apart the two shares are (positive when A is worse), and `minGap` the smallest gap
 * that counts.
 */
function testedCall(t: Tested, badA: number, badB: number, gap: number, minGap: number): { call: Call; p: number } {
  if (gap >= minGap && badA >= RELEASE_COMPARE_MIN_EVENTS && t.aWorse < RELEASE_COMPARE_ALPHA) return { call: "worse", p: t.aWorse };
  if (-gap >= minGap && badB >= RELEASE_COMPARE_MIN_EVENTS && t.bWorse < RELEASE_COMPARE_ALPHA) return { call: "better", p: t.bWorse };
  return { call: "same", p: Math.min(t.aWorse, t.bWorse) };
}

/** A share of bad outcomes (crashing devices, failed updates, failed prints) compared by Fisher's test. */
function shareCall(
  metric: MetricId,
  severity: Severity,
  bad: [number, number],
  total: [number, number],
  minTotal: number,
  minGap: number,
  goodShare: boolean,
): MetricCall {
  const [badA, badB] = bad;
  const [nA, nB] = total;
  const shareA = ratio(badA, nA);
  const shareB = ratio(badB, nB);
  const shown = (s: number | null) => (s === null ? null : goodShare ? 1 - s : s);
  const base = { metric, severity, a: shown(shareA), b: shown(shareB) };
  if (nA < minTotal || nB < minTotal || shareA === null || shareB === null) return { ...base, call: "too_few" };
  const t = { aWorse: fisherGreater(badA, nA, badB, nB), bWorse: fisherGreater(badB, nB, badA, nA) };
  return { ...base, ...testedCall(t, badA, badB, shareA - shareB, minGap) };
}

/** Events over exposure (crashes per session, hangs per device-hour) compared by the rate-ratio test. */
function rateCall(metric: MetricId, events: [number, number], exposure: [number, number], enough: boolean): MetricCall {
  const [kA, kB] = events;
  const [eA, eB] = exposure;
  const base = { metric, severity: "regression" as const, a: ratio(kA, eA), b: ratio(kB, eB) };
  if (!enough || base.a === null || base.b === null) return { ...base, call: "too_few" };
  const t = { aWorse: rateRatioGreater(kA, eA, kB, eB), bWorse: rateRatioGreater(kB, eB, kA, eA) };
  return { ...base, ...testedCall(t, kA, kB, base.a - base.b, 0) };
}

/** A value with no counts behind it, called on its relative change alone. Higher is worse. */
function changeCall(metric: MetricId, a: number | null, b: number | null, limit: number, enough: boolean): MetricCall {
  const base = { metric, severity: "watch" as const, a, b };
  if (!enough || base.a === null || base.b === null || base.b <= 0) return { ...base, call: "too_few" };
  const change = (base.a - base.b) / base.b;
  return { ...base, call: change > limit ? "worse" : -change > limit ? "better" : "same" };
}

/** Release A (the newer one) against release B, usually the previous stable at the same age. */
export function releaseVerdict(a: ReleaseSample, b: ReleaseSample): ReleaseVerdict {
  const devicesEnough = a.session_devices >= RELEASE_COMPARE_MIN_DEVICES && b.session_devices >= RELEASE_COMPARE_MIN_DEVICES;
  const metrics: MetricCall[] = [
    shareCall(
      "crash_free",
      "regression",
      [a.crash_devices, b.crash_devices],
      [a.session_devices, b.session_devices],
      RELEASE_COMPARE_MIN_DEVICES,
      RELEASE_COMPARE_CRASH_FREE_DROP,
      true,
    ),
    rateCall("crash_rate", [a.crashes, b.crashes], [a.sessions, b.sessions], devicesEnough),
  ];
  if ((a.device_hours ?? 0) > 0 && (b.device_hours ?? 0) > 0) {
    metrics.push(rateCall("hang_rate", [a.hangs ?? 0, b.hangs ?? 0], [a.device_hours!, b.device_hours!], devicesEnough));
  }
  metrics.push(
    shareCall(
      "update_failure",
      "watch",
      [a.update_failures, b.update_failures],
      [a.update_failures + a.update_successes, b.update_failures + b.update_successes],
      RELEASE_COMPARE_MIN_UPDATES,
      RELEASE_COMPARE_UPDATE_FAILURE_RISE,
      false,
    ),
    shareCall(
      "print_success",
      "watch",
      [a.print_total - a.print_successes, b.print_total - b.print_successes],
      [a.print_total, b.print_total],
      RELEASE_COMPARE_MIN_PRINTS,
      RELEASE_COMPARE_PRINT_SUCCESS_DROP,
      true,
    ),
  );
  // A source that does not carry the p95s leaves them undefined, and they are left out; null is a release with none.
  if (a.p95_frame_ms !== undefined && b.p95_frame_ms !== undefined) {
    metrics.push(changeCall("p95_frame", a.p95_frame_ms, b.p95_frame_ms, RELEASE_COMPARE_FRAME_CHANGE, devicesEnough));
  }
  if (a.p95_rss_kb !== undefined && b.p95_rss_kb !== undefined) {
    metrics.push(changeCall("p95_rss", a.p95_rss_kb, b.p95_rss_kb, RELEASE_COMPARE_RSS_CHANGE, devicesEnough));
  }
  const worse = metrics.filter((m) => m.call === "worse");
  const verdict: Verdict =
    a.session_devices < RELEASE_COMPARE_MIN_DEVICES
      ? "too_early"
      : worse.some((m) => m.severity === "regression")
        ? "regressed"
        : worse.length > 0
          ? "watch"
          : "ok";
  return { verdict, metrics };
}

const VERDICT_WORDS: Record<Verdict, string> = { ok: "OK", watch: "WATCH", regressed: "REGRESSED", too_early: "TOO EARLY" };

/** "OK", or the verdict with the metrics that made it: "REGRESSED: crash-free devices". */
export function verdictLine(v: ReleaseVerdict): string {
  const word = VERDICT_WORDS[v.verdict];
  const worse = v.metrics.filter((m) => m.call === "worse").map((m) => METRIC_NAMES[m.metric]);
  return worse.length && (v.verdict === "regressed" || v.verdict === "watch") ? `${word}: ${worse.join(", ")}` : word;
}
