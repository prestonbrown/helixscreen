// SPDX-License-Identifier: GPL-3.0-or-later
import { describe, it, expect, vi } from 'vitest'
import { FRICTION_SKIPPED, ISSUES_PENDING, NO_REPORT, runLoop, type LoopDeps } from '../loop/run'
import type { FrictionDigest } from '../friction'
import { loopDeps } from '../loop/wiring'
import { indexedReleasedVersions } from '../release_index'
import { reportKey, type WeeklyReport } from '../loop/report'
import { loadState } from '../loop/state'
import { previousIsoWeek } from '../loop/week'
import type { HealthPayload } from '../health'
import type { UpdateFailureGroup } from '../loop/findings'
import { CLUSTER_ALERT_DEVICES } from '../loop/thresholds'
import { releaseVerdict } from '../release_verdict'
import { FakeMailer, FakeStore, FakeTracker } from './loop_fakes'

const MONDAY = new Date('2026-10-19T13:00:00Z')
const WEEK = previousIsoWeek(MONDAY)
const URL = 'https://dash.test'
const STATE_KEY = 'loop/state.json'

const cluster = (faultCode: string, devices = CLUSTER_ALERT_DEVICES) => ({
  signal: 'SIGSEGV',
  fault_code: faultCode,
  version: '1.0.4',
  board: 'rpi4',
  cur: devices * 2,
  prev: 0,
  devices,
})

/** Two crash clusters, each an alert and an issue. */
function health(): HealthPayload {
  return {
    fleet: { actives_cur: 220, actives_prev: 200, cdn_sources: null, cdn_date: null },
    releases: [],
    errors: [],
    crash_clusters: [cluster('SEGV_MAPERR'), cluster('SEGV_ACCERR')],
    data_health: [],
    not_applicable: { crashes: null, errors: null, prints: null, updates: null },
  }
}

interface Rig {
  deps: LoopDeps
  tracker: FakeTracker
  mailer: FakeMailer
  store: FakeStore
}

function rig(over: Partial<LoopDeps> = {}): Rig {
  const tracker = new FakeTracker()
  const mailer = new FakeMailer()
  const store = new FakeStore()
  const deps: LoopDeps = {
    health: async () => health(),
    updateGroups: async (): Promise<UpdateFailureGroup[]> => [],
    releasedVersions: null,
    tracker,
    mailer,
    store,
    now: MONDAY,
    dashboardUrl: URL,
    ...over,
  }
  return { deps, tracker, mailer, store }
}

const storedReport = (store: FakeStore): WeeklyReport => JSON.parse(store.data.get(reportKey(WEEK))!)

describe('runLoop released versions', () => {
  const clusterVersions = (): string[] => [...new Set(health().crash_clusters.map((c) => c.version))]

  it('alerts at 13:00 on a version tagged after the 02:10 index refresh', async () => {
    const index = { generated_at: '2026-10-19T02:10:00Z', releases: [{ version: '1.0.3', published_at: '2026-10-01T00:00:00Z', prerelease: false }] }
    let tagReads = 0
    const released = indexedReleasedVersions(async () => index, async () => (tagReads++, new Set(['1.0.3', ...clusterVersions()])), MONDAY)
    const r = rig({ releasedVersions: released })
    await runLoop('daily', r.deps, false)
    expect(tagReads).toBe(1)
    expect(r.mailer.sent).toHaveLength(1)
  })

  it('counts every version and says so when the release tags cannot be read', async () => {
    const r = rig({
      releasedVersions: async () => {
        throw new Error('GitHub did not list the release tags')
      },
    })
    vi.spyOn(console, 'warn').mockImplementation(() => {})
    const out = await runLoop('daily', r.deps, false)
    expect(out.alertsSent).toHaveLength(2)
    expect(out.skipped).toEqual(['releases: GitHub did not list the release tags; findings count every version'])
  })
})

describe('runLoop daily', () => {
  it('sends one email for two due alerts, retries after a failed send, and does not repeat', async () => {
    const r = rig()
    r.mailer.failWith = new Error('Resend API 500')
    const failed = await runLoop('daily', r.deps, false)
    expect(failed.mode).toBe('daily')
    expect(r.mailer.attempts).toHaveLength(1)
    expect(failed.alertsSent).toEqual([])
    expect(failed.skipped.join('\n')).toContain('Resend API 500')
    expect((await loadState(r.store)).alerts).toEqual({})

    r.mailer.failWith = null
    const nextDay = { ...r.deps, now: new Date('2026-10-20T13:00:00Z') }
    const out = await runLoop('daily', nextDay, false)
    expect(r.mailer.sent.map((m) => m.subject)).toEqual(['HelixScreen telemetry alert: 2 new'])
    expect(out.alertsSent).toHaveLength(2)
    const state = await loadState(r.store)
    expect(Object.keys(state.alerts).sort()).toEqual([...out.alertsSent].sort())
    expect(Object.values(state.alerts)).toEqual(['2026-10-20', '2026-10-20'])
    expect(r.tracker.calls).toEqual([])

    const again = await runLoop('daily', nextDay, false)
    expect(again.alertsSent).toEqual([])
    expect(again.email).toBeUndefined()
    expect(r.mailer.attempts).toHaveLength(2)
  })

  it('keeps the result and lists the failure when saving the state fails after the send', async () => {
    const r = rig()
    r.store.failPut = (key) => key === STATE_KEY
    const out = await runLoop('daily', r.deps, false)
    expect(r.mailer.sent).toHaveLength(1)
    expect(out.alertsSent).toEqual([])
    expect(out.skipped.join('\n')).toContain(`state: injected put failure: ${STATE_KEY}`)
  })

  it('sends nothing when reading the state fails', async () => {
    const r = rig()
    r.store.failGet = (key) => key === STATE_KEY
    await expect(runLoop('daily', r.deps, false)).rejects.toThrow('injected get failure')
    expect(r.mailer.attempts).toEqual([])
  })
})

describe('runLoop weekly', () => {
  it('stores the previous week before emailing it, files nothing, and reuses it on a re-run', async () => {
    const r = rig()
    let storedAtSend = false
    const send = r.mailer.send.bind(r.mailer)
    r.mailer.send = async (m) => {
      storedAtSend = r.store.data.has(reportKey(WEEK))
      await send(m)
    }
    const out = await runLoop('weekly', r.deps, false)
    expect(storedAtSend).toBe(true)
    expect(out.week).toBe(WEEK)
    expect(out.reused).toBeUndefined()
    expect(r.tracker.calls).toEqual([])
    expect(out.issues).toEqual([])
    expect(out.alertsSent).toEqual([])
    expect(storedReport(r.store)).toMatchObject({
      week: WEEK,
      generated_at: MONDAY.toISOString(),
      findings: out.findings,
      issues: [],
      issues_not_synced: ISSUES_PENDING,
    })
    expect(r.mailer.sent.map((m) => m.subject)).toEqual([`HelixScreen telemetry, week ${WEEK}`])
    expect(r.mailer.sent[0].text).toContain(ISSUES_PENDING)

    const stored = r.store.data.get(reportKey(WEEK))
    const putsBefore = r.store.puts().length
    let healthCalls = 0
    const again = await runLoop('weekly', { ...r.deps, health: async () => (healthCalls++, health()) }, false)
    expect(again).toMatchObject({ reused: true, week: WEEK, findings: out.findings })
    expect(healthCalls).toBe(0)
    expect(r.store.puts().length).toBe(putsBefore)
    expect(r.store.data.get(reportKey(WEEK))).toBe(stored)
    expect(r.mailer.attempts).toHaveLength(1)
  })

  it('keeps the report when the send fails, and sends nothing when the report cannot be stored', async () => {
    const failed = rig()
    failed.mailer.failWith = new Error('Resend API 500')
    const out = await runLoop('weekly', failed.deps, false)
    expect(out.skipped.join('\n')).toContain('Resend API 500')
    expect(failed.store.data.has(reportKey(WEEK))).toBe(true)

    const unstored = rig()
    unstored.store.failPut = (key) => key === reportKey(WEEK)
    await expect(runLoop('weekly', unstored.deps, false)).rejects.toThrow('injected put failure')
    expect(unstored.mailer.attempts).toEqual([])
  })

  it('says that issues are not synced without GitHub, in both runs and the email', async () => {
    const r = rig({ tracker: null })
    const weekly = await runLoop('weekly', r.deps, false)
    expect(weekly.skipped).toEqual(['github: not configured'])
    expect(storedReport(r.store).issues_not_synced).toBe('GitHub is not configured')
    expect(r.mailer.sent[0].text).toContain('Issues were not synced: GitHub is not configured.')

    const sync = await runLoop('sync', r.deps, false)
    expect(sync.skipped).toEqual(['github: not configured'])
    expect(r.mailer.attempts).toHaveLength(1)
    expect(storedReport(r.store).issues_synced_at).toBeUndefined()
  })
})

describe('runLoop sync', () => {
  const SYNC_TIME = new Date('2026-10-19T14:30:00Z')
  /** A rig whose weekly run has stored the report, with the mail it sent cleared. */
  async function afterWeekly(over: Partial<LoopDeps> = {}): Promise<Rig> {
    const r = rig(over)
    await runLoop('weekly', r.deps, false)
    r.mailer.sent.length = 0
    r.mailer.attempts.length = 0
    r.deps.now = SYNC_TIME
    return r
  }
  const issuesSubject = `HelixScreen telemetry issues, week ${WEEK}`

  it("files the stored report's findings, writes the outcomes into it and emails them", async () => {
    let healthCalls = 0
    const r = await afterWeekly()
    const out = await runLoop('sync', { ...r.deps, health: async () => (healthCalls++, health()) }, false)
    expect(healthCalls).toBe(0)
    expect(out.mode).toBe('sync')
    expect(out.week).toBe(WEEK)
    expect(r.tracker.callsOf('create')).toHaveLength(2)
    expect(out.issues.map((i) => i.action)).toEqual(['created', 'created'])

    const report = storedReport(r.store)
    expect(report.issues).toEqual(out.issues)
    expect(report.issues_synced_at).toBe(SYNC_TIME.toISOString())
    expect(report.issues_not_synced).toBeUndefined()
    expect(report.generated_at).toBe(MONDAY.toISOString())

    expect(Object.keys((await loadState(r.store)).issueComments)).toHaveLength(2)
    expect(r.mailer.sent.map((m) => m.subject)).toEqual([issuesSubject])
    expect(r.mailer.sent[0].text).toContain('SEGV_MAPERR')
  })

  it('does nothing and says why when no weekly report is stored', async () => {
    const r = rig()
    r.deps.now = SYNC_TIME
    let healthCalls = 0
    const log = vi.spyOn(console, 'log').mockImplementation(() => {})
    const out = await runLoop('sync', { ...r.deps, health: async () => (healthCalls++, health()) }, false)
    const logged = log.mock.calls.map((c) => String(c[0]))
    log.mockRestore()
    expect(out.skipped).toEqual([`sync: ${NO_REPORT}`])
    expect(logged.some((l) => l.includes(NO_REPORT))).toBe(true)
    expect(healthCalls).toBe(0)
    expect(r.tracker.calls).toEqual([])
    expect(r.store.puts()).toEqual([])
    expect(r.mailer.attempts).toEqual([])
  })

  it('files, sends and writes nothing on a re-run', async () => {
    const r = await afterWeekly()
    const first = await runLoop('sync', r.deps, false)
    const callsBefore = r.tracker.calls.length
    const putsBefore = r.store.puts().length
    const again = await runLoop('sync', r.deps, false)
    expect(again.reused).toBe(true)
    expect(again.issues).toEqual(first.issues)
    expect(r.tracker.calls.length).toBe(callsBefore)
    expect(r.store.puts().length).toBe(putsBefore)
    expect(r.mailer.attempts).toHaveLength(1)
  })

  it('keeps what it can when one step of the sync fails', async () => {
    const down = new Error('Resend API 500')
    // [failing step, how to break it, rejects, mails sent, issues in state, report written, named in skipped]
    const table: [string, (r: Rig) => void, boolean, number, number, boolean, string?][] = [
      ['one create', (r) => (r.tracker.failWhen = (c) => (c.op === 'create' && c.title.includes('SEGV_ACCERR') ? new Error('GitHub POST 502') : null)), false, 1, 1, true, 'GitHub POST 502'],
      ['the mailer', (r) => (r.mailer.failWith = down), false, 0, 2, true, 'Resend API 500'],
      ['storing the report', (r) => (r.store.failPut = (key) => key === reportKey(WEEK)), true, 0, 2, false],
      ['saving the state', (r) => (r.store.failPut = (key) => key === STATE_KEY), false, 1, 0, true, `state: injected put failure: ${STATE_KEY}`],
    ]
    for (const [name, arm, rejects, mails, inState, written, skipped] of table) {
      const r = await afterWeekly()
      arm(r)
      const run = runLoop('sync', r.deps, false)
      if (rejects) await expect(run, name).rejects.toThrow('injected put failure')
      else {
        const out = await run
        expect(out.skipped.join('\n'), name).toContain(skipped)
        expect(storedReport(r.store).issues, name).toEqual(out.issues)
      }
      expect(r.mailer.sent.length, name).toBe(mails)
      expect(Object.keys((await loadState(r.store)).issueComments), name).toHaveLength(inState)
      expect(storedReport(r.store).issues_synced_at, name).toBe(written ? SYNC_TIME.toISOString() : undefined)
      if (mails) expect(r.mailer.sent[0].text, name).toContain('SEGV_ACCERR')
    }
  })

  it('in a dry run of each mode returns the email, and sends, files and writes nothing', async () => {
    const weekly = `HelixScreen telemetry, week ${WEEK}`
    // [mode, rig, subject, skipped]
    const table: ['daily' | 'weekly' | 'sync', Rig, string, string[]][] = [
      ['daily', rig(), 'HelixScreen telemetry alert: 2 new', []],
      ['weekly', rig(), weekly, []],
      ['weekly', rig({ tracker: null }), weekly, ['github: not configured']],
      ['sync', await afterWeekly(), issuesSubject, []],
    ]
    for (const [mode, r, subject, skipped] of table) {
      const putsBefore = r.store.puts().length
      const out = await runLoop(mode, r.deps, true)
      expect(out.email?.subject, mode).toBe(subject)
      expect(out.skipped, mode).toEqual(skipped)
      expect(out.alertsSent, mode).toEqual([])
      expect(r.mailer.attempts, mode).toEqual([])
      expect(r.tracker.calls.filter((c) => c.op !== 'find'), mode).toEqual([])
      expect(r.store.puts().length, mode).toBe(putsBefore)
      if (mode === 'sync') expect(out.issues.map((i) => i.action)).toEqual(['created', 'created'])
      if (skipped.length) expect(out.email?.text).toContain('Issues were not synced')
    }
  })
})

describe('the weekly run reuses what the daily run read that day', () => {
  const counting = (over: Partial<LoopDeps> = {}) => {
    const calls = { health: 0, groups: 0, tags: 0, compare: 0 }
    const r = rig({
      health: async () => (calls.health++, health()),
      updateGroups: async () => (calls.groups++, []),
      releasedVersions: async () => (calls.tags++, new Set(['1.0.4'])),
      releases: {
        index: async () => ({ generated_at: '2026-10-19T02:10:00Z', releases: [{ version: '1.0.4', published_at: '2026-10-10T00:00:00Z', prerelease: false }] }),
        compare: async () => (calls.compare++, null),
      },
      ...over,
    })
    return { r, calls }
  }
  const HOUR_LATER = new Date(MONDAY.getTime() + 3_600_000)

  it('reads nothing the daily run stored for today', async () => {
    const { r, calls } = counting()
    await runLoop('daily', r.deps, false)
    const after = { ...calls }
    const weekly = await runLoop('weekly', { ...r.deps, now: HOUR_LATER }, false)
    expect(calls).toEqual(after)
    expect(weekly.findings.length).toBeGreaterThan(0)
    expect(storedReport(r.store).health).toEqual(health())
  })

  it('reads everything afresh when the stored reads are from another day', async () => {
    const { r, calls } = counting()
    await runLoop('daily', { ...r.deps, now: new Date('2026-10-18T13:00:00Z') }, false)
    const after = { ...calls }
    await runLoop('weekly', r.deps, false)
    expect(calls).toEqual({ health: after.health + 1, groups: after.groups + 1, tags: after.tags + 1, compare: after.compare + 1 })
  })

  const FRICTION: FrictionDigest = {
    days: 7,
    disabled_taps: [{ key: 'controls:btn_home_all', taps: 30, devices: 4 }],
    touch_misses: { misses: 12, rate: 0.04 },
    bounces: [],
    wizard: { runs: 10, completion: 0.8, top_abandoned: { step: 'wifi', runs: 2 } },
    first_layer: { prints: 100, rate: 0.05, recent_rate: 0.02, other_rate: 0.08 },
    alerts: [],
    camera: { starts: 0, failure_rate: null, worst: null },
  }
  const withFriction = (reads: { n: number }, digest: () => Promise<FrictionDigest> = async () => FRICTION) => ({
    friction: async () => (reads.n++, digest()),
  })

  it('reads the friction digest, and emails it, when every input came from the daily run', async () => {
    const reads = { n: 0 }
    const { r } = counting(withFriction(reads))
    await runLoop('daily', r.deps, false)
    const out = await runLoop('weekly', { ...r.deps, now: HOUR_LATER }, false)
    expect(reads.n).toBe(1)
    expect(storedReport(r.store).friction).toEqual(FRICTION)
    expect(out.email!.text).toContain('controls:btn_home_all')
  })

  it('leaves friction out, and says so in the report and the email, when the weekly run read the inputs itself', async () => {
    const reads = { n: 0 }
    const { r } = counting(withFriction(reads))
    const out = await runLoop('weekly', r.deps, false)
    expect(reads.n).toBe(0)
    expect(storedReport(r.store)).not.toHaveProperty('friction')
    expect(storedReport(r.store).friction_skipped).toBe(FRICTION_SKIPPED)
    expect(out.email!.text).toContain(`Friction ${FRICTION_SKIPPED}.`)
  })

  it('sends the report without friction, and says why, when the digest fails', async () => {
    const reads = { n: 0 }
    const { r } = counting(withFriction(reads, async () => Promise.reject(new Error('AE 502'))))
    vi.spyOn(console, 'warn').mockImplementation(() => {})
    await runLoop('daily', r.deps, false)
    const out = await runLoop('weekly', { ...r.deps, now: HOUR_LATER }, false)
    expect(out.skipped).toContain('friction: AE 502')
    expect(storedReport(r.store).friction_skipped).toBe('not read: AE 502')
    expect(r.mailer.sent[r.mailer.sent.length - 1].text).toContain('Friction not read: AE 502.')
  })
})

describe('loopDeps', () => {
  const config = { accountId: 'a', apiToken: 't' }
  const base = { TELEMETRY_BUCKET: {} as R2Bucket, CLOUDFLARE_ACCOUNT_ID: 'a' }
  const github = { GITHUB_REPO: 'acme/widgets', GITHUB_APP_ID: '1', GITHUB_APP_PRIVATE_KEY: 'pem' }

  it('has a tracker and release tags only with every GitHub App setting', () => {
    for (const missing of Object.keys(github)) {
      const env = { ...base, ...github, [missing]: '' }
      expect(loopDeps(env, config, MONDAY).tracker, missing).toBeNull()
      expect(loopDeps(env, config, MONDAY).releasedVersions, missing).toBeNull()
    }
    const all = loopDeps({ ...base, ...github }, config, MONDAY)
    expect(all.tracker?.repo).toBe('acme/widgets')
    expect(all.releasedVersions).not.toBeNull()
  })
})

describe('runLoop release comparisons', () => {
  const INDEX = {
    generated_at: '2026-10-19T02:10:00Z',
    releases: [
      { version: '1.1.1', published_at: '2026-09-20T00:00:00Z', prerelease: false },
      { version: '1.1.2', published_at: '2026-10-16T00:00:00Z', prerelease: false },
    ],
  }
  const sample = (crashDevices: number) => ({
    session_devices: 200, crash_devices: crashDevices, sessions: 2000, crashes: 4,
    update_failures: 0, update_successes: 50, print_successes: 700, print_total: 1000,
  })
  const regressed = {
    index: async () => INDEX,
    async compare() {
      const a = sample(12)
      const b = sample(3)
      return { version: '1.1.2', baseline: '1.1.1', age_days: 3, windows: [], a, b, verdict: releaseVerdict(a, b) }
    },
  }
  const quietHealth = async (): Promise<HealthPayload> => ({ ...health(), crash_clusters: [] })

  it('emails a regression against the previous stable once, then not again the next day', async () => {
    const r = rig({ health: quietHealth, releases: regressed })
    const first = await runLoop('daily', r.deps, false)
    expect(first.alertsSent).toEqual(['release_regression:1.1.2|crash_free'])
    expect(r.mailer.sent).toHaveLength(1)
    expect(r.mailer.sent[0].text).toContain('crash-free devices of 1.1.2 is worse than 1.1.1')
    const next = await runLoop('daily', { ...r.deps, now: new Date('2026-10-20T13:00:00Z') }, false)
    expect(next.alertsSent).toEqual([])
    expect(r.mailer.sent).toHaveLength(1)
  })

  it('stores and sends the report without usage, and says so, when the digest fails', async () => {
    const r = rig({ usage: async () => Promise.reject(new Error('AE 502')) })
    const out = await runLoop('weekly', r.deps, false)
    expect(storedReport(r.store)).not.toHaveProperty('usage')
    expect(out.skipped).toContain('usage: AE 502')
    expect(r.mailer.sent).toHaveLength(1)
    expect(r.mailer.sent[0].text).not.toContain('Where time went')
  })

  it('runs without the comparisons, and says so, when they fail', async () => {
    const r = rig({ releases: { index: async () => INDEX, compare: async () => { throw new Error('ae down') } } })
    vi.spyOn(console, 'warn').mockImplementation(() => {})
    const result = await runLoop('daily', r.deps, false)
    expect(result.skipped).toContain('release comparisons: ae down')
    expect(result.alertsSent.length).toBeGreaterThan(0)
  })
})
