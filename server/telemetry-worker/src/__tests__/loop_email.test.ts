// SPDX-License-Identifier: GPL-3.0-or-later
import { describe, it, expect } from 'vitest'
import { alertEmail, weeklyEmail } from '../loop/email'
import type { Finding } from '../loop/findings'
import type { WeeklyReport } from '../loop/report'
import type { HealthPayload } from '../health'
import { releaseVerdict, type ReleaseSample } from '../release_verdict'

const URL = 'https://dash.test/'
const WEEK = '2026-W42'
const HEX64 = /[0-9a-f]{64}/i
const EVIL = '<script>alert(1)</script>'

function finding(title: string, over: Partial<Finding> = {}): Finding {
  return {
    kind: 'crash_cluster',
    fingerprint: `crash_cluster:${'ab'.repeat(32)}|${title}`,
    actions: ['alert', 'issue', 'report'],
    title,
    summary: { signal: 'SIGSEGV', devices: 4, crashes: 9 },
    dashboardPath: '/stability?version=1.0.4',
    ...over,
  }
}

function health(): HealthPayload {
  return {
    fleet: { actives_cur: 220, actives_prev: 200, cdn_sources: 950, cdn_date: '2026-10-11' },
    releases: [
      {
        version: '1.0.4',
        cur: { devices: 120, update_failures: 3, update_successes: 97, crash_free: 0.95, crash_rate: 0.012, update_failure_rate: 0.03, print_success: 0.9 },
        prev: { devices: 100, update_failures: 1, update_successes: 99, crash_free: 0.97, crash_rate: 0.01, update_failure_rate: 0.01, print_success: 0.92 },
      },
    ],
    errors: [
      { category: 'moonraker', code: EVIL, cur: 30, prev: 0, devices: 7, status: 'new' },
      { category: 'klippy', code: 'steady_code', cur: 5, prev: 5, devices: 2, status: 'steady' },
    ],
    crash_clusters: [{ signal: 'SIGSEGV', fault_code: 'SEGV_MAPERR', version: '1.0.4', board: 'rpi4', cur: 9, prev: 0, devices: 4 }],
    data_health: [{ kind: 'session', latest: 10, previous: 10, median: 100, low: true }],
    not_applicable: { crashes: null, errors: null, prints: null, updates: null },
  }
}

function report(): WeeklyReport {
  const created = finding(`Crash ${EVIL}`)
  const commented = finding('Crash commented', { fingerprint: 'crash_cluster:b' })
  const capped = finding('Crash held by cap', { fingerprint: 'crash_cluster:c' })
  const failed = finding('Crash held by error', { fingerprint: 'crash_cluster:d' })
  return {
    week: WEEK,
    generated_at: '2026-10-19T13:00:00.000Z',
    health: health(),
    findings: [created, commented, capped, failed],
    issues: [
      { fingerprint: created.fingerprint, action: 'created', issue: { number: 11, url: 'https://github.test/issues/11' } },
      { fingerprint: commented.fingerprint, action: 'commented', issue: { number: 12, url: 'https://github.test/issues/12' } },
      { fingerprint: capped.fingerprint, action: 'held' },
      { fingerprint: failed.fingerprint, action: 'held', error: 'GitHub POST 502' },
    ],
  }
}

describe('weeklyEmail', () => {
  const mail = weeklyEmail(report(), URL)

  it('has the week in the subject and links the stored report', () => {
    expect(mail.subject).toBe(`HelixScreen telemetry, week ${WEEK}`)
    expect(mail.html).toContain(`https://dash.test/reports/${WEEK}`)
    expect(mail.text).toContain(`https://dash.test/reports/${WEEK}`)
  })

  it('escapes interpolated values in the HTML', () => {
    expect(mail.html).not.toContain('<script>')
    expect(mail.html).toContain('&lt;script&gt;')
  })

  it('carries the same facts in the text body', () => {
    for (const body of [mail.text, mail.html]) {
      expect(body).toContain('220')
      expect(body).toContain('950')
      expect(body).toContain('1.0.4')
      expect(body).toContain('95.0%')
      expect(body).toContain('-2.0 pt')
      expect(body).toContain('3 of 100')
      expect(body).toContain('SEGV_MAPERR')
      expect(body).toContain('session')
      expect(body).toContain('https://github.test/issues/11')
      expect(body).toContain('https://github.test/issues/12')
      expect(body).toContain('Crash held by cap')
      expect(body).toContain('Crash held by error')
    }
    expect(mail.text).toContain(`Crash ${EVIL}`)
  })

  it('lists only new and rising error codes', () => {
    expect(mail.text).not.toContain('steady_code')
    expect(mail.html).not.toContain('steady_code')
  })

  it('carries no 64-hex string', () => {
    expect(mail.html).not.toMatch(HEX64)
    expect(mail.text).not.toMatch(HEX64)
  })
})

describe('weeklyEmail release and crash context', () => {
  const sample = (crashing: number): ReleaseSample => ({
    session_devices: 200, crash_devices: crashing, sessions: 2000, crashes: 4,
    update_failures: 0, update_successes: 50, print_successes: 700, print_total: 1000,
  })
  const base = report()
  const small = { version: '1.0.3', cur: { ...base.health.releases[0].cur, devices: 7 }, prev: base.health.releases[0].prev }
  const tiny = { version: '0.99.1', cur: { ...base.health.releases[0].cur, devices: 2 }, prev: base.health.releases[0].prev }
  const carried = { ...base.health.crash_clusters[0], version: '1.0.3', devices: 2 }
  const framed = { ...base.health.crash_clusters[0], version: '1.0.5', frame: '0x88f4', devices: 1 }
  const mail = weeklyEmail(
    {
      ...base,
      health: { ...base.health, releases: [...base.health.releases, small, tiny], crash_clusters: [...base.health.crash_clusters, carried, framed] },
      releases: [{ version: '1.0.4', baseline: '1.0.3', age_days: 7, windows: [], a: sample(12), b: sample(3), verdict: releaseVerdict(sample(12), sample(3)) }],
    },
    URL,
  )

  it('opens on the newest release against the one before it, with its verdict and the metrics behind it', () => {
    const line = mail.text.indexOf('Newest release: 1.0.4 at day 7 against 1.0.3: REGRESSED: crash-free devices')
    expect(line).toBeGreaterThan(-1)
    expect(line).toBeLessThan(mail.text.indexOf('Releases, week over week'))
    expect(mail.text).toContain('Findings that alerted: 4')
    expect(mail.html).toContain('200 vs 200')
  })

  it('folds versions under the device floor into one row', () => {
    expect(mail.text).toContain('2 other versions, Devices 9')
    expect(mail.text).not.toContain('- 1.0.3, Devices')
  })

  it('names the other versions a crash also shows on', () => {
    expect(mail.text).toContain('SIGSEGV SEGV_MAPERR, Version 1.0.4, Board rpi4, Crashes 9 (previous 0), Devices 4, Also on 1.0.3, 1.0.5')
  })

  it('names a crash by its frame when the client reported one', () => {
    expect(mail.text).toContain('SIGSEGV SEGV_MAPERR at 0x88f4, Version 1.0.5')
  })

  it('says there is no comparison in a report stored before comparisons existed', () => {
    expect(weeklyEmail(base, URL).text).toContain('Newest release: no comparison')
  })
})

describe('weeklyEmail usage digest', () => {
  const usage = {
    days: 7,
    eligible: 212,
    idle_share: 0.62,
    top_screens: [{ screen: 'print_status', share: 0.167 }, { screen: 'home', share: 0.107 }],
    top_features: [{ key: 'pa_tower_started', label: 'Pressure advance tower', devices: 40, reach: 0.2, prev_reach: 0.15 }],
    movers: {
      up: [{ key: 'pa_tower_started', label: 'Pressure advance tower', reach: 0.2, prev_reach: 0.15 }],
      down: [{ key: 'timelapse_played', label: 'Timelapse played', reach: 0, prev_reach: 0.08 }],
    },
    funnels: [{ label: 'First-Layer Coach', starts: 48, completion: 0.354 }, { label: 'Job queue', starts: 0, completion: null }],
  }
  const mail = weeklyEmail({ ...report(), usage }, URL)
  const section = (title: string) => mail.text.slice(mail.text.indexOf(title), mail.text.indexOf('\n\n', mail.text.indexOf(title)))

  it('puts the usage sections after the headline and before the releases', () => {
    const at = (s: string) => mail.text.indexOf(s)
    expect(at('This week')).toBeLessThan(at('Where time went, last 7 days'))
    expect(at('Funnels, last 7 days')).toBeLessThan(at('Releases, week over week'))
  })

  it('reads as the maintainer gets it', () => {
    expect(section('Where time went')).toMatchInlineSnapshot(`
      "Where time went, last 7 days
      ----------------------------
      - Devices counting features: 212
      - Idle: 62.0% of reported time
      - print_status: 16.7%
      - home: 10.7%"
    `)
    expect(section('Features most used')).toMatchInlineSnapshot(`
      "Features most used, last 7 days
      -------------------------------
      - Pressure advance tower, Devices 40, Reach 20.0% (+5.0 pt)"
    `)
    expect(section('Reach moved up')).toMatchInlineSnapshot(`
      "Reach moved up, against the 7 days before
      -----------------------------------------
      - Pressure advance tower, Reach 20.0% (+5.0 pt)"
    `)
    expect(section('Reach moved down')).toMatchInlineSnapshot(`
      "Reach moved down, against the 7 days before
      -------------------------------------------
      - Timelapse played, Reach 0.0% (-8.0 pt)"
    `)
    expect(section('Funnels')).toMatchInlineSnapshot(`
      "Funnels, last 7 days
      --------------------
      - First-Layer Coach, Started 48, Finished 35.4%
      - Job queue, Started 0, Finished n/a"
    `)
  })

  it('leaves the usage sections out of a report stored without a digest', () => {
    expect(weeklyEmail(report(), URL).text).not.toContain('Where time went')
  })
})

describe('weeklyEmail friction digest', () => {
  const friction = {
    days: 7,
    disabled_taps: [{ key: 'controls:btn_home_all', taps: 30.4, devices: 4 }, { key: 'other:other', taps: 2, devices: 1 }],
    touch_misses: { misses: 50, rate: 0.05 },
    bounces: [{ name: 'camera_fullscreen', kind: 'overlay' as const, opens: 40, rate: 0.25 }],
    wizard: { runs: 20, completion: 0.65, top_abandoned: { step: 'connection', runs: 5 } },
    first_layer: { prints: 200, rate: 0.1, recent_rate: 0.04, other_rate: 0.12 },
    alerts: [{ alert_id: 'door_open_before_print', shown: 10, acted_share: 0.2 }],
    camera: { starts: 40, failure_rate: 0.2, worst: { service: 'webrtcgo2rtc', starts: 20, failure_rate: 0.5 } },
  }
  const mail = weeklyEmail({ ...report(), friction }, URL)
  const section = (title: string) => mail.text.slice(mail.text.indexOf(title), mail.text.indexOf('\n\n', mail.text.indexOf(title)))

  it('reads as the maintainer gets it', () => {
    expect(section('Friction, last 7 days')).toMatchInlineSnapshot(`
      "Friction, last 7 days
      ---------------------
      - Taps on nothing: 50 (5.0% of taps)
      - Setup wizard: 20 runs, 65.0% finished; most left at connection (5)
      - First-layer cancels: 10.0% of 200 prints; 4.0% after a calibration run in the last 7 days, 12.0% otherwise
      - Camera: 40 stream starts, 20.0% showed no picture; worst webrtcgo2rtc at 50.0% of 20"
    `)
    expect(section('Greyed-out controls tapped')).toMatchInlineSnapshot(`
      "Greyed-out controls tapped, last 7 days
      ---------------------------------------
      - controls:btn_home_all, Taps 30, Devices 4
      - other:other, Taps 2, Devices 1"
    `)
    expect(section('Closed within 3 seconds')).toMatchInlineSnapshot(`
      "Closed within 3 seconds of opening, last 7 days
      -----------------------------------------------
      - camera_fullscreen, Kind overlay, Opens 40, Closed at once 25.0%"
    `)
    expect(section('System alerts')).toMatchInlineSnapshot(`
      "System alerts, last 7 days
      --------------------------
      - door_open_before_print, Shown 10, Acted on 20.0%"
    `)
  })

  it('puts friction after usage and before the releases', () => {
    const both = weeklyEmail({ ...report(), friction, usage: { days: 7, eligible: 1, idle_share: 0, top_screens: [], top_features: [], movers: { up: [], down: [] }, funnels: [] } }, URL).text
    expect(both.indexOf('Funnels, last 7 days')).toBeLessThan(both.indexOf('Friction, last 7 days'))
    expect(both.indexOf('System alerts')).toBeLessThan(both.indexOf('Releases, week over week'))
  })

  it('says why a report has no friction, and shows nothing for a setup without it', () => {
    expect(weeklyEmail({ ...report(), friction_skipped: 'left out: why' }, URL).text).toContain('Friction left out: why.')
    expect(weeklyEmail(report(), URL).text).not.toContain('Friction')
  })
})

describe('weeklyEmail without issue sync', () => {
  const mail = weeklyEmail({ ...report(), issues: [], issues_not_synced: 'GitHub is not configured' }, URL)

  it('says issues were not synced and why, and promises no retry', () => {
    for (const body of [mail.text, mail.html]) {
      expect(body).toContain('Issues were not synced: GitHub is not configured.')
      expect(body).not.toContain('retried next week')
      expect(body).not.toContain('Issues opened or commented on')
    }
  })
})

describe('alertEmail', () => {
  const findings = [finding(`Crash ${EVIL}`), finding('Ingest of session is low', { kind: 'data_health', dashboardPath: '/' })]
  const mail = alertEmail(findings, URL, '2026-10-19')

  it('counts the findings in the subject', () => {
    expect(mail.subject).toBe('HelixScreen telemetry alert: 2 new')
  })

  it('lists each finding with its counts and dashboard link in both bodies', () => {
    for (const body of [mail.text, mail.html]) {
      expect(body).toContain('Ingest of session is low')
      expect(body).toContain('https://dash.test/stability?version=1.0.4')
      expect(body).toContain('SIGSEGV')
      expect(body).toContain('2026-10-19')
    }
    expect(mail.text).toContain(`Crash ${EVIL}`)
  })

  it('escapes interpolated values in the HTML', () => {
    expect(mail.html).not.toContain('<script>')
    expect(mail.html).toContain('Crash &lt;script&gt;alert(1)&lt;/script&gt;')
  })

  it('carries no 64-hex string', () => {
    expect(mail.html).not.toMatch(HEX64)
    expect(mail.text).not.toMatch(HEX64)
  })
})
