// SPDX-License-Identifier: GPL-3.0-or-later
// Replays the weekly runs of 2026-W42..W49 through the alert rules. The fixture holds each stored
// report's crash clusters and release rows as production computed them, and every kind's
// sample-weighted daily count over the same days; it holds no device ids. Each of those weeks
// emailed an alert that was noise, so the rules must find nothing to alert on in any of them.

import { readFileSync } from 'node:fs'
import { resolve } from 'node:path'
import { describe, expect, it } from 'vitest'
import { buildHealth, type HealthPayload, type HealthRowKey, type ReleaseWindow } from '../health'
import { findingsFromHealth } from '../loop/findings'
import type { ReleaseComparison } from '../release_sample'
import { releaseVerdict, type ReleaseSample } from '../release_verdict'

interface Fixture {
  kind_days: { day: string; event: string; count: number }[]
  weeks: Record<string, { alerted: string[]; health: Omit<HealthPayload, 'data_health'> }>
}

const fixture: Fixture = JSON.parse(readFileSync(resolve(__dirname, 'fixtures/weekly_health_w42_w49.json'), 'utf8'))

/** The Monday after an ISO week, when its weekly run went out. */
function mondayAfter(week: string): string {
  const [year, w] = week.split('-W').map(Number)
  const jan4 = new Date(Date.UTC(year, 0, 4))
  const monday1 = Date.UTC(year, 0, 4 - ((jan4.getUTCDay() || 7) - 1))
  return new Date(monday1 + (w * 7) * 86_400_000).toISOString().slice(0, 10)
}

/** The data-health block as the rules compute it from that Monday's daily counts. */
function dataHealthOn(today: string): HealthPayload['data_health'] {
  const rows = Object.fromEntries(
    (['kind_days'] as HealthRowKey[]).map((k) => [k, fixture.kind_days.filter((r) => r.day < today)]),
  ) as Record<string, unknown[]>
  return buildHealth(rows as never, today).data_health
}

/** A stored release row's two weeks as samples: the evidence the crash-free alert of the time read. */
function sampleOf(w: ReleaseWindow): ReleaseSample {
  const crashing = w.crash_free === null ? 0 : Math.round(w.devices * (1 - w.crash_free))
  return {
    session_devices: w.devices, crash_devices: crashing, sessions: 0, crashes: 0,
    update_failures: w.update_failures, update_successes: w.update_successes, print_successes: 0, print_total: 0,
  }
}

function comparisonsOf(health: Omit<HealthPayload, 'data_health'>): ReleaseComparison[] {
  return health.releases.map((r) => {
    const a = sampleOf(r.cur)
    const b = sampleOf(r.prev)
    return { version: r.version, baseline: `${r.version} the week before`, age_days: 7, windows: [], a, b, verdict: releaseVerdict(a, b) }
  })
}

function replay(week: string, extra: ReleaseComparison[] = []) {
  const stored = fixture.weeks[week]
  const health: HealthPayload = { ...stored.health, data_health: dataHealthOn(mondayAfter(week)) }
  return findingsFromHealth(health, [], week, null, [...comparisonsOf(stored.health), ...extra])
}

describe('backtest over the stored weekly reports', () => {
  const weeks = Object.keys(fixture.weeks).sort()

  it('holds the eight weeks and the alerts each sent', () => {
    expect(weeks).toEqual(['2026-W42', '2026-W43', '2026-W44', '2026-W45', '2026-W46', '2026-W47', '2026-W48', '2026-W49'])
    expect(weeks.flatMap((w) => fixture.weeks[w].alerted)).toHaveLength(8)
  })

  it.each(['2026-W42', '2026-W43', '2026-W44', '2026-W45', '2026-W46', '2026-W47', '2026-W48', '2026-W49'])(
    'finds nothing to alert on in %s',
    (week) => {
      const alerts = replay(week).filter((f) => f.actions.includes('alert'))
      expect(alerts.map((f) => f.title)).toEqual([])
    },
  )

  it('still reports the clusters it no longer alerts on', () => {
    const w49 = replay('2026-W49').find((f) => f.title === 'Crash SIGSEGV SEGV_MAPERR in 1.1.2')!
    expect(w49.actions).toEqual(['report'])
    expect(w49.summary.also_on).toContain('1.1.1')
  })

  it('alerts on a real regression dropped into the same week', () => {
    const a: ReleaseSample = { session_devices: 200, crash_devices: 12, sessions: 2000, crashes: 30, update_failures: 0, update_successes: 50, print_successes: 700, print_total: 1000 }
    const b: ReleaseSample = { ...a, crash_devices: 3, crashes: 4 }
    const injected: ReleaseComparison = { version: '1.1.2', baseline: '1.1.1', age_days: 3, windows: [], a, b, verdict: releaseVerdict(a, b) }
    const alerts = replay('2026-W49', [injected]).filter((f) => f.actions.includes('alert'))
    expect(alerts.map((f) => f.fingerprint).sort()).toEqual(['release_regression:1.1.2|crash_free', 'release_regression:1.1.2|crash_rate'])
  })

  // error_encountered fell from about 150 a day to about 60 on 2026-11-01 and stayed there: a real
  // change in what reached the dashboards. It is quiet on the Monday (one low day) and flagged the next.
  it('flags the real error_encountered drop once it has lasted two days', () => {
    expect(dataHealthOn('2026-11-02').find((d) => d.kind === 'error_encountered')!.low).toBe(false)
    expect(dataHealthOn('2026-11-03').find((d) => d.kind === 'error_encountered')!.low).toBe(true)
  })

  it('reads the data-health block from real daily counts', () => {
    const dh = dataHealthOn(mondayAfter('2026-W48'))
    expect(dh.find((d) => d.kind === 'update_success')).toMatchObject({ low: false })
    expect(dh.find((d) => d.kind === 'session')!.median).toBeGreaterThan(100)
  })
})
