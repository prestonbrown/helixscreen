// SPDX-License-Identifier: GPL-3.0-or-later
// The Usage page's numbers from its query rows: feature reach among eligible devices, funnels,
// reach split by platform or model, and where awake time goes.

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
  /** Catalog features no device used in the range. */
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
  const areaRank = (area: string) => (AREAS.includes(area) ? AREAS.indexOf(area) : AREAS.length);
  const features = cur
    .filter((r) => r.devices > 0)
    .map((r): FeatureRow => {
      const entry = entryOf(r.action);
      const eligible = eligibleFor(eligCur, entry.since);
      return {
        key: r.action,
        area: entry.area,
        label: entry.label,
        devices: r.devices,
        uses: r.uses,
        eligible,
        reach: ratio(r.devices, eligible),
        prev_reach: previous ? ratio(prevOf.get(r.action)?.devices ?? 0, eligibleFor(previous.eligible, entry.since)) : null,
        uses_per_device: ratio(r.uses, r.devices),
      };
    })
    .sort((a, b) => areaRank(a.area) - areaRank(b.area) || b.devices - a.devices || a.key.localeCompare(b.key));
  const used = new Set(features.map((f) => f.key));
  const byKey = new Map(cur.map((r) => [r.action, r]));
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
