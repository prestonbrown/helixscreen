// SPDX-License-Identifier: GPL-3.0-or-later
// The Usage page's numbers from its query rows: feature reach among eligible devices, funnels,
// reach split by platform or model, and where awake time goes.

import { AE_RETENTION_DAYS, executeQuery, firstUseQuery, screenTimeQueries, usageReachQueries, type FilterParams, type QueryConfig } from "./queries";
import { num, rowsOf } from "./schema";
import { FUNNELS, USAGE_CATALOG, type CatalogEntry } from "./usage_catalog";
import { compareVersions } from "./versions";

export interface UseRow {
  action: string;
  devices: number;
  uses: number;
  grp?: string;
}

export interface EligibleRow {
  version: string;
  devices: number;
  grp?: string;
}

export interface FeatureRow {
  key: string;
  area: string;
  label: string;
  devices: number;
  uses: number;
  /** Devices that could have used it: on a counting client at or past its `since`. */
  eligible: number;
  /** devices / eligible, or null with nobody eligible. */
  reach: number | null;
  /** Devices that used it in the period before; 0 when that period is past the data kept. */
  prev_devices: number;
  /** The same in the period before the range; null when that period is past the data kept. */
  prev_reach: number | null;
  uses_per_device: number | null;
}

export interface FunnelStep {
  key: string;
  label: string;
  devices: number;
  uses: number;
  /** Share of the first step's devices that reached this step; null when nobody started. */
  of_first: number | null;
}

export interface FeatureReport {
  /** Devices on a client that counts feature actions. */
  eligible: number;
  features: FeatureRow[];
  /** Catalog features no device used in the range; one used before it is also in `features`, at zero. */
  unused: { key: string; area: string; label: string }[];
  funnels: { id: string; label: string; steps: FunnelStep[] }[];
}

const AREAS = [...new Set(Object.values(USAGE_CATALOG).map((e) => e.area))];
const OTHER: CatalogEntry = { area: "Other", label: "" };

const entryOf = (key: string): CatalogEntry => USAGE_CATALOG[key] ?? { ...OTHER, label: key };
const ratio = (n: number, d: number): number | null => (d > 0 ? n / d : null);

/** Devices whose last version is at or past `since`; every device without one. */
export function eligibleFor(rows: EligibleRow[], since?: string): number {
  return rows.filter((r) => !since || compareVersions(r.version, since) >= 0).reduce((n, r) => n + r.devices, 0);
}

/** The period before the range: its use and eligible devices, or null when it is older than the data kept. */
export interface PreviousPeriod {
  use: UseRow[];
  eligible: EligibleRow[];
}

export function featureReport(cur: UseRow[], eligCur: EligibleRow[], previous: PreviousPeriod | null): FeatureReport {
  const prevOf = new Map((previous?.use ?? []).map((r) => [r.action, r]));
  const byKey = new Map(cur.map((r) => [r.action, r]));
  const areaRank = (area: string) => (AREAS.includes(area) ? AREAS.indexOf(area) : AREAS.length);
  // A feature used before but not now stays listed at zero: that drop is the news.
  const keys = [...new Set([...cur, ...(previous?.use ?? [])].filter((r) => r.devices > 0).map((r) => r.action))];
  const features = keys
    .map((key): FeatureRow => {
      const entry = entryOf(key);
      const eligible = eligibleFor(eligCur, entry.since);
      const devices = byKey.get(key)?.devices ?? 0;
      const uses = byKey.get(key)?.uses ?? 0;
      return {
        key,
        area: entry.area,
        label: entry.label,
        devices,
        uses,
        eligible,
        reach: ratio(devices, eligible),
        prev_devices: prevOf.get(key)?.devices ?? 0,
        prev_reach: previous ? ratio(prevOf.get(key)?.devices ?? 0, eligibleFor(previous.eligible, entry.since)) : null,
        uses_per_device: ratio(uses, devices),
      };
    })
    .sort((a, b) => areaRank(a.area) - areaRank(b.area) || b.devices - a.devices || a.key.localeCompare(b.key));
  const used = new Set(features.filter((f) => f.devices > 0).map((f) => f.key));
  return {
    eligible: eligibleFor(eligCur),
    features,
    unused: Object.entries(USAGE_CATALOG)
      .filter(([key]) => !used.has(key))
      .map(([key, e]) => ({ key, area: e.area, label: e.label })),
    funnels: FUNNELS.map((f) => {
      const first = byKey.get(f.steps[0])?.devices ?? 0;
      return {
        id: f.id,
        label: f.label,
        steps: f.steps.map((key) => {
          const row = byKey.get(key);
          return { key, label: entryOf(key).label, devices: row?.devices ?? 0, uses: row?.uses ?? 0, of_first: ratio(row?.devices ?? 0, first) };
        }),
      };
    }),
  };
}

export interface SplitReport {
  /** The split values with the most eligible devices, most first. */
  groups: { name: string; eligible: number }[];
  /** Per action key, per group: devices that used it. */
  devices: Record<string, Record<string, number>>;
}

export const SPLIT_GROUPS = 8;
const UNKNOWN = "unknown";

export function splitReport(use: UseRow[], eligible: EligibleRow[]): SplitReport {
  const totals = new Map<string, number>();
  for (const r of eligible) totals.set(r.grp || UNKNOWN, (totals.get(r.grp || UNKNOWN) ?? 0) + r.devices);
  const groups = [...totals]
    .map(([name, n]) => ({ name, eligible: n }))
    .sort((a, b) => b.eligible - a.eligible || a.name.localeCompare(b.name))
    .slice(0, SPLIT_GROUPS);
  const shown = new Set(groups.map((g) => g.name));
  const devices: Record<string, Record<string, number>> = {};
  for (const r of use) {
    const grp = r.grp || UNKNOWN;
    if (!shown.has(grp) || r.devices <= 0) continue;
    (devices[r.action] ??= {})[grp] = (devices[r.action]?.[grp] ?? 0) + r.devices;
  }
  return { groups, devices };
}

export interface ScreenRow {
  screen: string;
  awake_sec: number;
  devices: number;
}

export interface TimeReport {
  /** Every second the windows cover; each share below is of this. */
  total_sec: number;
  screens: { screen: string; kind: "panel" | "overlay"; awake_sec: number; devices: number; share: number; per_device_sec: number }[];
  idle_share: number;
  /** Awake time no screen claimed, such as the moments between two screens. */
  unattributed_share: number;
}

/**
 * Shares of all reported time by screen, idle and unattributed, summing to 1. Screen rows
 * carry awake time above zero. When screens and idle claim more than the windows report,
 * they are the whole and nothing is unattributed.
 */
export function timeReport(panels: ScreenRow[], overlays: ScreenRow[], idleSec: number, windowSec: number): TimeReport {
  const rows = [
    ...panels.map((r) => ({ ...r, kind: "panel" as const })),
    ...overlays.map((r) => ({ ...r, kind: "overlay" as const })),
  ];
  const awake = rows.reduce((n, r) => n + r.awake_sec, 0);
  const total = Math.max(windowSec, awake + idleSec);
  const share = (sec: number) => (total > 0 ? sec / total : 0);
  return {
    total_sec: total,
    screens: rows
      .map((r) => ({ screen: r.screen, kind: r.kind, awake_sec: r.awake_sec, devices: r.devices, share: share(r.awake_sec), per_device_sec: r.devices > 0 ? r.awake_sec / r.devices : 0 }))
      .sort((a, b) => b.awake_sec - a.awake_sec || a.screen.localeCompare(b.screen)),
    idle_share: share(idleSec),
    unattributed_share: share(total - awake - idleSec),
  };
}

const opt = (v: unknown): string | undefined => (v === undefined ? undefined : String(v));

export const useRows = (res: unknown): UseRow[] =>
  rowsOf<UseRow>(res).map((r) => ({ action: String(r.action), devices: num(r.devices), uses: num(r.uses), grp: opt(r.grp) }));

/** Eligible devices per version (and split value), counted from the one-row-per-device eligibility query. */
export function eligibleRows(res: unknown): EligibleRow[] {
  const counts = new Map<string, EligibleRow>();
  for (const r of rowsOf<{ version: unknown; grp?: unknown }>(res)) {
    const row = { version: String(r.version), grp: opt(r.grp) };
    const key = JSON.stringify([row.version, row.grp ?? null]);
    const seen = counts.get(key);
    if (seen) seen.devices++;
    else counts.set(key, { ...row, devices: 1 });
  }
  return [...counts.values()];
}

const screenRows = (res: unknown): ScreenRow[] =>
  rowsOf<ScreenRow>(res).map((r) => ({ screen: String(r.screen), awake_sec: num(r.awake_sec), devices: num(r.devices) }));

/** Feature reach over `days`, compared with the period before when that sits inside the data kept. */
export async function fetchFeatureReport(config: QueryConfig, days: number, filters?: FilterParams): Promise<FeatureReport> {
  const [cur, prev, eligCur, eligPrev] = await Promise.all(usageReachQueries(days, filters).map((q) => executeQuery(config, q)));
  const covered = days * 2 <= AE_RETENTION_DAYS;
  return featureReport(useRows(cur), eligibleRows(eligCur), covered ? { use: useRows(prev), eligible: eligibleRows(eligPrev) } : null);
}

export async function fetchTimeReport(config: QueryConfig, days: number, filters?: FilterParams): Promise<TimeReport> {
  const [panels, overlays, idle] = await Promise.all(screenTimeQueries(days, filters).map((q) => executeQuery(config, q)));
  const totals = rowsOf<{ idle_sec: number; window_sec: number }>(idle)[0];
  return timeReport(screenRows(panels), screenRows(overlays), num(totals?.idle_sec), num(totals?.window_sec));
}

/** A feature whose reach moved, for the weekly digest. */
export interface Mover {
  key: string;
  label: string;
  reach: number;
  prev_reach: number;
}

export interface UsageDigest {
  days: number;
  eligible: number;
  idle_share: number;
  top_screens: { screen: string; share: number }[];
  top_features: { key: string; label: string; devices: number; reach: number | null; prev_reach: number | null }[];
  /** Largest reach gains and losses among features with DIGEST_MOVER_MIN_DEVICES devices in either period. */
  movers: { up: Mover[]; down: Mover[] };
  funnels: { label: string; starts: number; completion: number | null }[];
}

export const DIGEST_TOP = 5;
export const DIGEST_MOVER_MIN_DEVICES = 10;

export function usageDigest(features: FeatureReport, time: TimeReport, days: number): UsageDigest {
  const moved = features.features
    .filter((f) => f.reach !== null && f.prev_reach !== null && Math.max(f.devices, f.prev_devices) >= DIGEST_MOVER_MIN_DEVICES)
    .map((f) => ({ key: f.key, label: f.label, reach: f.reach as number, prev_reach: f.prev_reach as number }));
  const change = (m: Mover) => m.reach - m.prev_reach;
  return {
    days,
    eligible: features.eligible,
    idle_share: time.idle_share,
    top_screens: time.screens.slice(0, DIGEST_TOP).map((s) => ({ screen: s.screen, share: s.share })),
    top_features: [...features.features]
      .sort((a, b) => b.devices - a.devices || a.key.localeCompare(b.key))
      .slice(0, DIGEST_TOP)
      .map((f) => ({ key: f.key, label: f.label, devices: f.devices, reach: f.reach, prev_reach: f.prev_reach })),
    movers: {
      up: moved.filter((m) => change(m) > 0).sort((a, b) => change(b) - change(a)).slice(0, DIGEST_TOP),
      down: moved.filter((m) => change(m) < 0).sort((a, b) => change(a) - change(b)).slice(0, DIGEST_TOP),
    },
    funnels: features.funnels.map((f) => ({
      label: f.label,
      starts: f.steps[0]?.devices ?? 0,
      completion: f.steps[f.steps.length - 1]?.of_first ?? null,
    })),
  };
}

/** The weekly email's usage digest: the last `days` days against the same length before, unfiltered. */
export async function fetchUsageDigest(config: QueryConfig, days: number): Promise<UsageDigest> {
  const [features, time] = await Promise.all([fetchFeatureReport(config, days), fetchTimeReport(config, days)]);
  return usageDigest(features, time, days);
}

export interface FirstUseRow {
  key: string;
  area: string;
  label: string;
  /** Devices whose first use of the feature was reported in the range. */
  devices: number;
  /** Days from a device's first telemetry day to its first use of the feature. */
  p25: number;
  median: number;
  p75: number;
}

export interface FirstUseReport {
  features: FirstUseRow[];
}

/** The `q` quantile (0-1) of ascending `sorted`, interpolating between neighbors. */
function quantile(sorted: number[], q: number): number {
  const at = (sorted.length - 1) * q;
  const lo = Math.floor(at);
  const hi = Math.ceil(at);
  return (sorted[lo] ?? 0) + ((sorted[hi] ?? 0) - (sorted[lo] ?? 0)) * (at - lo);
}

/**
 * Days to first use per feature from one row per device and feature. A device that appears
 * more than once for a feature counts once, at its earliest report: Clear All Data restarts
 * its day count. The stored value is days + 1.
 */
export function firstUseReport(res: unknown): FirstUseReport {
  const best = new Map<string, Map<string, { at: number; days: number }>>();
  for (const r of rowsOf<{ device_id: unknown; action: unknown; stored_days: unknown; reported_at: unknown }>(res)) {
    const stored = num(r.stored_days);
    if (stored < 1) continue;
    const perDevice = best.get(String(r.action)) ?? new Map<string, { at: number; days: number }>();
    const id = String(r.device_id);
    const at = Date.parse(String(r.reported_at));
    const seen = perDevice.get(id);
    if (!seen || at < seen.at) perDevice.set(id, { at, days: stored - 1 });
    best.set(String(r.action), perDevice);
  }
  const areaRank = (area: string) => (AREAS.includes(area) ? AREAS.indexOf(area) : AREAS.length);
  const features = [...best]
    .map(([key, perDevice]): FirstUseRow => {
      const days = [...perDevice.values()].map((v) => v.days).sort((a, b) => a - b);
      const entry = entryOf(key);
      return { key, area: entry.area, label: entry.label, devices: days.length, p25: quantile(days, 0.25), median: quantile(days, 0.5), p75: quantile(days, 0.75) };
    })
    .sort((a, b) => areaRank(a.area) - areaRank(b.area) || b.devices - a.devices || a.key.localeCompare(b.key));
  return { features };
}

export async function fetchFirstUseReport(config: QueryConfig, days: number, filters?: FilterParams): Promise<FirstUseReport> {
  return firstUseReport(await executeQuery(config, firstUseQuery(days, filters)));
}
