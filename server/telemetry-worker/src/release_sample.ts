// SPDX-License-Identifier: GPL-3.0-or-later
// A new release against the previous stable, each read over the same number of days since it
// went out: early adopters against early adopters. The daily loop's regression alert, the
// release email and the dashboard's compare view all start here. SQL lives in queries.ts.

import { printsByVersion } from "./prints";
import { executeQuery, releaseWindowQueries, type QueryConfig, type ReleaseWindowQueryKey, type VersionWindow } from "./queries";
import { releaseVerdict, type ReleaseSample, type ReleaseVerdict } from "./release_verdict";
import { loadReleaseIndex, priorStable, type IndexedRelease, type ReleaseIndex } from "./release_index";
import { SNAPSHOT_AGES, snapshotKey, type ReleaseSnapshot } from "./release_snapshot";
import type { ObjectStore } from "./loop/types";
import { num, rowsOf, str, type RawRow } from "./schema";
import { compareVersions } from "./versions";

const DAY_SEC = 86_400;

/** Longest age compared: a release two weeks out has said what it will. */
export const COMPARE_MAX_AGE_DAYS = 14;
/** A release under a day old has too few devices to say anything. */
export const COMPARE_MIN_AGE_DAYS = 1;
/** The age the compare view opens at: a week says more than the first days and is still early. */
export const DEFAULT_COMPARE_AGE = 7;
/** Days Analytics Engine keeps; a baseline window must sit inside them. */
const AE_RETENTION_DAYS = 90;

export interface ReleaseComparison {
  version: string;
  baseline: string;
  /** Whole days since each release went out that both windows cover. */
  age_days: number;
  windows: VersionWindow[];
  a: ReleaseSample;
  b: ReleaseSample;
  verdict: ReleaseVerdict;
}

const epoch = (iso: string): number => Math.floor(Date.parse(iso) / 1000);

/**
 * The windows that compare `release` with `baseline` (default: the stable before it) at `ageDays`
 * (whole days, capped at what `release` has had and at COMPARE_MAX_AGE_DAYS), or null when there
 * is no baseline, the release is under COMPARE_MIN_AGE_DAYS old, or the baseline's window has
 * left Analytics Engine.
 */
export function comparisonWindows(
  index: ReleaseIndex,
  release: IndexedRelease,
  now: Date,
  ageDays?: number,
  baseline: IndexedRelease | null = priorStable(index, release.version),
): { baseline: IndexedRelease; age_days: number; windows: VersionWindow[] } | null {
  if (!baseline) return null;
  const nowSec = Math.floor(now.getTime() / 1000);
  const had = Math.floor((nowSec - epoch(release.published_at)) / DAY_SEC);
  const age = Math.min(ageDays ?? had, had, COMPARE_MAX_AGE_DAYS);
  if (age < COMPARE_MIN_AGE_DAYS) return null;
  const from = (r: IndexedRelease) => epoch(r.published_at);
  if (from(baseline) < nowSec - AE_RETENTION_DAYS * DAY_SEC) return null;
  const span = age * DAY_SEC;
  return {
    baseline,
    age_days: age,
    windows: [
      { version: release.version, fromSec: from(release), toSec: from(release) + span },
      { version: baseline.version, fromSec: from(baseline), toSec: from(baseline) + span },
    ],
  };
}

/** The releases the daily loop checks: the newest stable, and the newest prerelease newer than it. */
export function releasesToCheck(index: ReleaseIndex): IndexedRelease[] {
  const newest = (rs: IndexedRelease[]) => rs.reduce<IndexedRelease | null>((a, r) => (!a || compareVersions(r.version, a.version) > 0 ? r : a), null);
  const stable = newest(index.releases.filter((r) => !r.prerelease));
  const pre = newest(index.releases.filter((r) => r.prerelease && (!stable || compareVersions(r.version, stable.version) > 0)));
  return [stable, pre].filter((r): r is IndexedRelease => r !== null);
}

/** Folds the releaseWindowQueries rows into one sample per version. */
export function samplesOf(rows: Record<ReleaseWindowQueryKey, RawRow[]>, versions: string[]): Map<string, ReleaseSample> {
  const byVer = (rs: RawRow[]) => new Map(rs.map((r) => [str(r.ver), r]));
  const stats = byVer(rows.stats);
  const prints = byVer(printsByVersion(rows.prints, rows.print_sessions));
  const frame = byVer(rows.frame);
  const rss = byVer(rows.rss);
  const devices = (ver: string, event: string) => num(rows.devices.find((r) => str(r.ver) === ver && str(r.event) === event)?.devices);
  const nullable = (r: RawRow | undefined, field: string): number | null => (r === undefined || r[field] === null || r[field] === undefined ? null : num(r[field]));
  return new Map(
    versions.map((ver) => {
      const st = stats.get(ver);
      const pr = prints.get(ver);
      return [
        ver,
        {
          sessions: num(st?.sessions),
          crashes: num(st?.crashes),
          session_devices: devices(ver, "session"),
          crash_devices: devices(ver, "crash"),
          update_failures: num(st?.update_failures),
          update_successes: num(st?.update_successes),
          print_successes: num(pr?.print_successes),
          print_total: num(pr?.print_total),
          p95_frame_ms: nullable(frame.get(ver), "p95_frame_ms"),
          p95_rss_kb: nullable(rss.get(ver), "p95_rss_kb"),
        },
      ];
    }),
  );
}

/** Runs the six window queries for `windows` and folds them. */
export async function fetchSamples(config: QueryConfig, windows: VersionWindow[]): Promise<Map<string, ReleaseSample>> {
  const queries = releaseWindowQueries(windows);
  const keys = Object.keys(queries) as ReleaseWindowQueryKey[];
  const results = await Promise.all(keys.map((k) => executeQuery(config, queries[k])));
  const rows = Object.fromEntries(keys.map((k, i) => [k, rowsOf(results[i])])) as Record<ReleaseWindowQueryKey, RawRow[]>;
  return samplesOf(rows, windows.map((w) => w.version));
}

/**
 * `release` against `baseline` (default: the stable before it) at `ageDays` (default: as old as
 * it is, up to two weeks); null when there is nothing to compare.
 */
export async function compareRelease(
  config: QueryConfig,
  index: ReleaseIndex,
  release: IndexedRelease,
  now: Date,
  ageDays?: number,
  baseline?: IndexedRelease,
): Promise<ReleaseComparison | null> {
  const plan = comparisonWindows(index, release, now, ageDays, baseline);
  if (!plan) return null;
  const samples = await fetchSamples(config, plan.windows);
  const a = samples.get(release.version)!;
  const b = samples.get(plan.baseline.version)!;
  return { version: release.version, baseline: plan.baseline.version, age_days: plan.age_days, windows: plan.windows, a, b, verdict: releaseVerdict(a, b) };
}

/** What the dashboard's compare view shows: a frozen snapshot when one answers the question, else a live read. */
export interface CompareView {
  index: ReleaseIndex | null;
  comparison: ReleaseComparison | null;
  /** "snapshot": frozen by the release run at `generated_at`; "live": read from Analytics Engine now. */
  source: "snapshot" | "live" | null;
  generated_at?: string;
  /** Why `comparison` is null. */
  reason?: string;
}

export class CompareRequestError extends Error {}

/**
 * `a` (default: the newest stable) against `b` (default: the stable before `a`) at `age` days
 * (one of SNAPSHOT_AGES, default 7). A pair the release run freezes reads its snapshot when one
 * exists; anything else reads Analytics Engine. Throws CompareRequestError for a version the
 * index does not hold or an age it never freezes, so only indexed versions reach the SQL.
 */
export async function compareView(
  store: ObjectStore,
  config: QueryConfig,
  params: { a?: string | null; b?: string | null; age?: string | null },
  now: Date,
): Promise<CompareView> {
  const index = await loadReleaseIndex(store);
  if (!index) return { index, comparison: null, source: null, reason: "no release index yet" };
  const age = params.age ? Number(params.age) : DEFAULT_COMPARE_AGE;
  if (!(SNAPSHOT_AGES as readonly number[]).includes(age)) throw new CompareRequestError(`age must be one of ${SNAPSHOT_AGES.join(", ")}`);
  const find = (v: string) => {
    const r = index.releases.find((x) => x.version === v);
    if (!r) throw new CompareRequestError(`${v} is not a release`);
    return r;
  };
  const a = params.a ? find(params.a) : releasesToCheck(index).find((r) => !r.prerelease);
  if (!a) return { index, comparison: null, source: null, reason: "no stable release yet" };
  const prior = priorStable(index, a.version);
  const b = params.b ? find(params.b) : prior;
  if (!b) return { index, comparison: null, source: null, reason: `no stable release before ${a.version}` };
  if (prior && b.version === prior.version) {
    const stored = await store.get(snapshotKey(a.version, age));
    if (stored !== null) {
      const snap = JSON.parse(stored) as ReleaseSnapshot;
      const { generated_at, ...comparison } = snap;
      return { index, comparison, source: "snapshot", generated_at };
    }
  }
  const comparison = await compareRelease(config, index, a, now, age, b);
  if (!comparison) return { index, comparison: null, source: null, reason: `${a.version} cannot be compared with ${b.version} yet` };
  return { index, comparison, source: "live" };
}
