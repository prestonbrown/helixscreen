// SPDX-License-Identifier: GPL-3.0-or-later
// The Releases page's compare view and its adoption-since-release chart: URL state, how each
// metric call reads, and re-basing daily adoption onto days since each release went out.

import type { ReleaseIndex } from '../../../telemetry-worker/src/release_index'
import type { MetricCall, MetricId } from '../../../telemetry-worker/src/release_verdict'
import { formatMB, formatRate } from './format'

/** The ages the worker compares and freezes, in days. */
export const COMPARE_AGES = [1, 3, 7, 14] as const

export interface CompareQuery {
  a: string | null
  b: string | null
  age: number | null
}

type RawValue = string | null | undefined | (string | null)[]

const first = (v: RawValue): string => {
  const s = Array.isArray(v) ? v[0] : v
  return typeof s === 'string' ? s : ''
}

/** `?compare=1.1.2,1.1.1&age=3d` as the release email links it; anything unreadable is null. */
export function parseCompareQuery(q: Record<string, RawValue>): CompareQuery {
  const [a, b] = first(q.compare)
    .split(',')
    .map((s) => s.trim())
  const age = Number(/^(\d+)d$/.exec(first(q.age))?.[1])
  return {
    a: a || null,
    b: b || null,
    age: (COMPARE_AGES as readonly number[]).includes(age) ? age : null
  }
}

/** The query that reopens the view on `q`; empty parts are left out. */
export function compareQuery(q: CompareQuery): Record<string, string> {
  const out: Record<string, string> = {}
  if (q.a) out.compare = q.b ? `${q.a},${q.b}` : q.a
  if (q.age) out.age = `${q.age}d`
  return out
}

const METRIC_FORMAT: Record<MetricId, (v: number) => string> = {
  crash_free: (v) => formatRate(v),
  crash_rate: (v) => `${v.toFixed(3)} / session`,
  hang_rate: (v) => `${v.toFixed(3)} / device-hour`,
  update_failure: (v) => formatRate(v),
  print_success: (v) => formatRate(v),
  p95_frame: (v) => `${v.toFixed(1)} ms`,
  p95_rss: (v) => formatMB(v)
}

export function metricValue(metric: MetricId, v: number | null): string {
  return v === null ? 'n/a' : METRIC_FORMAT[metric](v)
}

export type CallTone = 'good' | 'bad' | 'watch' | 'neutral'

/** How a call reads: its word, and the tone it is drawn in. A worse metric that only warrants watching is not drawn as a regression. */
export function callBadge(m: MetricCall): { text: string; tone: CallTone } {
  switch (m.call) {
    case 'better':
      return { text: 'better', tone: 'good' }
    case 'worse':
      return { text: 'worse', tone: m.severity === 'regression' ? 'bad' : 'watch' }
    case 'too_few':
      return { text: 'too few', tone: 'neutral' }
    default:
      return { text: 'same', tone: 'neutral' }
  }
}

export interface DailyDevices {
  date: string
  version: string
  devices: number
}

/**
 * Daily devices per version re-based onto whole days since that version's release (day 0 is the
 * release's own UTC day), from 0 to `maxDays`. A version the index does not hold is left out.
 * A day the rows' dates cover but hold no row for is 0; a day outside them is null, not zero.
 */
export function byDaysSinceRelease(
  rows: DailyDevices[],
  index: ReleaseIndex | null,
  versions: string[],
  maxDays: number
): { days: number[]; series: { version: string; devices: (number | null)[] }[] } {
  const DAY = 86_400_000
  const days = Array.from({ length: maxDays + 1 }, (_, i) => i)
  const published = new Map(index?.releases.map((r) => [r.version, Date.parse(r.published_at.slice(0, 10))]) ?? [])
  const dates = rows.map((r) => Date.parse(r.date))
  const firstSeen = Math.min(...dates)
  const lastSeen = Math.max(...dates)
  const series = versions.flatMap((version) => {
    const start = published.get(version)
    if (start === undefined) return []
    const byDay = new Map<number, number>()
    for (const r of rows) {
      if (r.version !== version) continue
      const d = Math.round((Date.parse(r.date) - start) / DAY)
      byDay.set(d, (byDay.get(d) ?? 0) + r.devices)
    }
    const covered = (d: number) => start + d * DAY >= firstSeen && start + d * DAY <= lastSeen
    return [{ version, devices: days.map((d) => byDay.get(d) ?? (covered(d) ? 0 : null)) }]
  })
  return { days, series }
}
