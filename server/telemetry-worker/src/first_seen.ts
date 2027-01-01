// SPDX-License-Identifier: GPL-3.0-or-later
// The first-seen register: for each device, the first and the latest UTC day it reported, kept in
// R2 so fleet growth counts devices new to the fleet, not new to the dashboard's date window.
// Analytics Engine keeps 90 days, so only this register knows which devices came before that.
// Each device appears under a one-way hash of its telemetry id, never the id itself, and an entry
// whose device has not reported for FIRST_SEEN_KEEP_DAYS is dropped (PRIVACY_POLICY.md sec. 8).

import type { ObjectStore } from "./loop/types";
import { executeQuery, type QueryConfig } from "./queries";
import { col, rowsOf, str } from "./schema";

export const FIRST_SEEN_KEY = "fleet/first_seen.json";
/** Markers of deleted devices, named by registerKey (deletions.ts). */
export const DONE_PREFIX = "deletions/done/";
/** Days a device may stay silent before its entry is dropped; matches the raw-event retention. */
export const FIRST_SEEN_KEEP_DAYS = 365;
/** Days the first run reads back: all Analytics Engine holds. */
const SEED_DAYS = 90;
/** Days each later run reads back, so a run or two missed by the cron still lands. */
const UPDATE_DAYS = 3;

export interface FirstSeen {
  /** The first day the register covers; a device first seen on it may be older. */
  since: string;
  updated: string;
  /** Hashed device id -> [first day, latest day], both YYYY-MM-DD. */
  devices: Record<string, [string, string]>;
}

const DAY_MS = 86_400_000;
const shiftDay = (day: string, n: number): string => new Date(Date.parse(day) + n * DAY_MS).toISOString().slice(0, 10);

/** A device id as the register stores it: 16 hex characters of its SHA-256. */
export async function registerKey(deviceId: string): Promise<string> {
  const digest = await crypto.subtle.digest("SHA-256", new TextEncoder().encode(`first-seen:${deviceId}`));
  return [...new Uint8Array(digest).slice(0, 8)].map((b) => b.toString(16).padStart(2, "0")).join("");
}

/** Each device's first and latest session day over the last `days` days. */
export function deviceDaysQuery(days: number): string {
  const id = col("session", "device_id");
  return `SELECT ${id} as device, toDate(min(timestamp)) as first_day, toDate(max(timestamp)) as last_day FROM helixscreen_telemetry WHERE timestamp >= NOW() - INTERVAL '${days}' DAY AND index1 = 'session' AND ${id} != '' GROUP BY device`;
}

export interface DeviceDays {
  key: string;
  first: string;
  last: string;
}

/**
 * Folds `seen` into `stored`: a device keeps its earliest first day and its latest last day, and
 * an entry last seen more than FIRST_SEEN_KEEP_DAYS before `today` is dropped. `today` is the
 * run's own UTC day.
 */
export function mergeFirstSeen(stored: FirstSeen | null, seen: DeviceDays[], today: string): FirstSeen {
  const devices: Record<string, [string, string]> = { ...(stored?.devices ?? {}) };
  for (const s of seen) {
    const had = devices[s.key];
    devices[s.key] = had ? [had[0] < s.first ? had[0] : s.first, had[1] > s.last ? had[1] : s.last] : [s.first, s.last];
  }
  const cutoff = shiftDay(today, -FIRST_SEEN_KEEP_DAYS);
  for (const [k, [, last]] of Object.entries(devices)) if (last < cutoff) delete devices[k];
  const earliest = seen.reduce((m, s) => (s.first < m ? s.first : m), today);
  return { since: stored?.since ?? earliest, updated: today, devices };
}

/**
 * Devices in the register by first day, accumulated, for each day from `from` to `to`. The first
 * point counts every device first seen on or before `from`.
 */
export function cumulativeGrowth(fs: FirstSeen, from: string, to: string): { date: string; total: number }[] {
  const newPerDay = new Map<string, number>();
  let before = 0;
  for (const [first] of Object.values(fs.devices)) {
    if (first <= from) before++;
    else newPerDay.set(first, (newPerDay.get(first) ?? 0) + 1);
  }
  const out: { date: string; total: number }[] = [];
  let total = before;
  for (let d = from; d <= to; d = shiftDay(d, 1)) {
    total += newPerDay.get(d) ?? 0;
    out.push({ date: d, total });
  }
  return out;
}

export async function loadFirstSeen(store: ObjectStore): Promise<FirstSeen | null> {
  const raw = await store.get(FIRST_SEEN_KEY);
  if (raw === null) return null;
  try {
    const parsed = JSON.parse(raw) as FirstSeen;
    return parsed && typeof parsed.devices === "object" ? parsed : null;
  } catch {
    return null;
  }
}

/** Reads the last days' devices from Analytics Engine and folds them into the register. */
export async function updateFirstSeen(store: ObjectStore, config: QueryConfig, now: Date): Promise<FirstSeen> {
  const stored = await loadFirstSeen(store);
  const rows = rowsOf(await executeQuery(config, deviceDaysQuery(stored ? UPDATE_DAYS : SEED_DAYS)));
  const seen = await Promise.all(
    rows.map(async (r) => ({ key: await registerKey(str(r.device)), first: str(r.first_day).slice(0, 10), last: str(r.last_day).slice(0, 10) })),
  );
  const next = mergeFirstSeen(stored, seen, now.toISOString().slice(0, 10));
  // Analytics Engine still holds a deleted device, so the rebuild must not bring its entry back.
  for (const marker of await store.list(DONE_PREFIX)) delete next.devices[marker.slice(DONE_PREFIX.length, -".json".length)];
  await store.put(FIRST_SEEN_KEY, JSON.stringify(next));
  return next;
}
