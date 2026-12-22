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

const sample = (crashing: number): ReleaseSample => ({
  session_devices: 200, crash_devices: crashing, sessions: 2000, crashes: 4,
  update_failures: 0, update_successes: 50, print_successes: 700, print_total: 1000,
})

/** A report carrying every section the weekly mail can show. */
function fullReport(): WeeklyReport {
  const base = report()
  const [release] = base.health.releases
  const [crash] = base.health.crash_clusters
  const small = { version: '1.0.3', cur: { ...release.cur, devices: 7 }, prev: release.prev }
  const tiny = { version: '0.99.1', cur: { ...release.cur, devices: 2 }, prev: release.prev }
  const carried = { ...crash, version: '1.0.3', devices: 2 }
  const framed = { ...crash, version: '1.0.5', frame: '0x88f4', devices: 1 }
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
  return {
    ...base,
    health: { ...base.health, releases: [release, small, tiny], crash_clusters: [crash, carried, framed] },
    releases: [{ version: '1.0.4', baseline: '1.0.3', age_days: 7, windows: [], a: sample(12), b: sample(3), verdict: releaseVerdict(sample(12), sample(3)) }],
    usage,
    friction,
  }
}

describe('weeklyEmail', () => {
  const mail = weeklyEmail(fullReport(), URL)

  it('reads as the maintainer gets it', () => {
    expect(mail.subject).toBe(`HelixScreen telemetry, week ${WEEK}`)
    expect(mail.text).toMatchInlineSnapshot(`
      "HelixScreen telemetry, week 2026-W42

      Telemetry for 2026-W42, generated 2026-10-19T13:00:00.000Z.

      This week
      ---------
      - Opt-in actives: 220 (+10% week over week)
      - CDN sources: 950 (2026-10-11)
      - Newest release: 1.0.4 at day 7 against 1.0.3: REGRESSED: crash-free devices
      - Findings that alerted: 4

      Where time went, last 7 days
      ----------------------------
      - Devices counting features: 212
      - Idle: 62.0% of reported time
      - print_status: 16.7%
      - home: 10.7%

      Features most used, last 7 days
      -------------------------------
      - Pressure advance tower, Devices 40, Reach 20.0% (+5.0 pt)

      Reach moved up, against the 7 days before
      -----------------------------------------
      - Pressure advance tower, Reach 20.0% (+5.0 pt)

      Reach moved down, against the 7 days before
      -------------------------------------------
      - Timelapse played, Reach 0.0% (-8.0 pt)

      Funnels, last 7 days
      --------------------
      - First-Layer Coach, Started 48, Finished 35.4%
      - Job queue, Started 0, Finished n/a

      Friction, last 7 days
      ---------------------
      - Taps on nothing: 50 (5.0% of taps)
      - Setup wizard: 20 runs, 65.0% finished; most left at connection (5)
      - First-layer cancels: 10.0% of 200 prints; 4.0% after a calibration run in the last 7 days, 12.0% otherwise
      - Camera: 40 stream starts, 20.0% showed no picture; worst webrtcgo2rtc at 50.0% of 20

      Greyed-out controls tapped, last 7 days
      ---------------------------------------
      - controls:btn_home_all, Taps 30, Devices 4
      - other:other, Taps 2, Devices 1

      Closed within 3 seconds of opening, last 7 days
      -----------------------------------------------
      - camera_fullscreen, Kind overlay, Opens 40, Closed at once 25.0%

      System alerts, last 7 days
      --------------------------
      - door_open_before_print, Shown 10, Acted on 20.0%

      Releases against the stable before each, at the same age
      --------------------------------------------------------
      - 1.0.4, Against 1.0.3, Age 7 d, Devices 200 vs 200, Verdict REGRESSED: crash-free devices

      Releases, week over week
      ------------------------
      - 1.0.4, Devices 120 (+20% week over week), Crash-free 95.0% (-2.0 pt), Crash rate 0.012 per session (+0.002), Update failure 3.0%, 3 of 100 (+2.0 pt), Print success 90.0% (-2.0 pt)
      - 2 other versions, Devices 9, Crash-free , Crash rate , Update failure , Print success 

      New and rising error codes
      --------------------------
      - moonraker <script>alert(1)</script>, Status new, Count 30 (previous 0), Devices 7

      Crash clusters
      --------------
      - SIGSEGV SEGV_MAPERR, Version 1.0.4, Board rpi4, Crashes 9 (previous 0), Devices 4, Also on 1.0.3, 1.0.5
      - SIGSEGV SEGV_MAPERR, Version 1.0.3, Board rpi4, Crashes 9 (previous 0), Devices 2, Also on 1.0.4, 1.0.5
      - SIGSEGV SEGV_MAPERR at 0x88f4, Version 1.0.5, Board rpi4, Crashes 9 (previous 0), Devices 1, Also on 1.0.3, 1.0.4

      Data health
      -----------
      - session, Latest day 10, Median 100, Status LOW

      Issues opened or commented on
      -----------------------------
      - Opened, Crash <script>alert(1)</script> https://github.test/issues/11
      - Commented, Crash commented https://github.test/issues/12

      Held back
      ---------
      - Crash held by cap, issue cap, filed next week
      - Crash held by error, GitHub error, retried next week

      Full report: https://dash.test/reports/2026-W42"
    `)
  })

  it('carries the same facts in the HTML body', () => {
    for (const fact of [
      `https://dash.test/reports/${WEEK}`, '220', '950', '1.0.4', '95.0%', '-2.0 pt', '3 of 100', '200 vs 200', 'SEGV_MAPERR', 'session',
      'https://github.test/issues/11', 'https://github.test/issues/12', 'Crash held by cap', 'Crash held by error',
    ])
      expect(mail.html, fact).toContain(fact)
    expect(mail.html).not.toContain('steady_code')
  })

  it('says what a report is missing, and shows no section it has no data for', () => {
    const skipped = weeklyEmail({ ...report(), issues: [], issues_not_synced: 'GitHub is not configured', friction_skipped: 'left out: why' }, URL)
    for (const body of [skipped.text, skipped.html]) {
      expect(body).toContain('Issues were not synced: GitHub is not configured.')
      expect(body).not.toContain('retried next week')
      expect(body).not.toContain('Issues opened or commented on')
    }
    expect(skipped.text).toContain('Friction left out: why.')
    expect(skipped.text).toContain('Newest release: no comparison')
    expect(skipped.text).not.toContain('Where time went')
    expect(weeklyEmail(report(), URL).text).not.toContain('Friction')
  })

  it('escapes interpolated values in the HTML', () => {
    expect(mail.html).not.toContain('<script>')
    expect(mail.html).toContain('&lt;script&gt;')
    expect(mail.text).toContain(`Crash ${EVIL}`)
  })

  it('carries no 64-hex string', () => {
    expect(mail.html).not.toMatch(HEX64)
    expect(mail.text).not.toMatch(HEX64)
  })
})

describe('alertEmail', () => {
  const findings = [finding(`Crash ${EVIL}`), finding('Ingest of session is low', { kind: 'data_health', dashboardPath: '/' })]
  const mail = alertEmail(findings, URL, '2026-10-19')

  it('counts the findings in the subject and lists each with its counts and link in both bodies', () => {
    expect(mail.subject).toBe('HelixScreen telemetry alert: 2 new')
    for (const body of [mail.text, mail.html]) {
      for (const fact of ['Ingest of session is low', 'https://dash.test/stability?version=1.0.4', 'SIGSEGV', '2026-10-19'])
        expect(body, fact).toContain(fact)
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
