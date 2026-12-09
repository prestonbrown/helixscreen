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
const TODAY = '2026-10-19'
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

  it('alerts and files nothing for a crash on a version without a release tag, and still reports it', async () => {
    const r = rig({ releasedVersions: async () => new Set(['0.0.1']) })
    const daily = await runLoop('daily', r.deps, false)
    expect(r.mailer.sent).toHaveLength(0)
    expect(daily.findings.length).toBeGreaterThan(0)
    expect(daily.findings.every((f) => f.actions.join() === 'report' && f.title.endsWith('(not a release)'))).toBe(true)
    const weekly = await runLoop('weekly', r.deps, false)
    expect(weekly.issues).toEqual([])
    expect(r.tracker.calls).toEqual([])
  })

  it('alerts on a crash on a tagged version as before', async () => {
    const r = rig({ releasedVersions: async () => new Set(clusterVersions()) })
    expect((await runLoop('daily', r.deps, false)).alertsSent).toHaveLength(2)
  })

  it('alerts at 13:00 on a version tagged after the 02:10 index refresh', async () => {
    const index = { generated_at: '2026-10-19T02:10:00Z', releases: [{ version: '1.0.3', published_at: '2026-10-01T00:00:00Z', prerelease: false }] }
    let tagReads = 0
    const released = indexedReleasedVersions(async () => index, async () => (tagReads++, new Set(['1.0.3', ...clusterVersions()])), MONDAY)
    const r = rig({ releasedVersions: released })
    await runLoop('daily', r.deps, false)
    expect(tagReads).toBe(1)
    expect(r.mailer.sent).toHaveLength(1)
  })

  it('asks for no tags while a fresh index lists every version the data names', async () => {
    const index = { generated_at: '2026-10-19T02:10:00Z', releases: clusterVersions().map((version) => ({ version, published_at: '2026-10-01T00:00:00Z', prerelease: false })) }
    let tagReads = 0
    const r = rig({ releasedVersions: indexedReleasedVersions(async () => index, async () => (tagReads++, new Set<string>()), MONDAY) })
    await runLoop('daily', r.deps, false)
    expect(tagReads).toBe(0)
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
  it('sends one email for two due alerts and records both', async () => {
    const r = rig()
    const out = await runLoop('daily', r.deps, false)
    expect(out.mode).toBe('daily')
    expect(r.mailer.sent).toHaveLength(1)
    expect(r.mailer.sent[0].subject).toBe('HelixScreen telemetry alert: 2 new')
    expect(out.alertsSent).toHaveLength(2)
    const state = await loadState(r.store)
    expect(Object.keys(state.alerts).sort()).toEqual([...out.alertsSent].sort())
    expect(Object.values(state.alerts)).toEqual([TODAY, TODAY])
    expect(r.tracker.calls).toEqual([])
  })

  it('sends nothing on a second run the same day', async () => {
    const r = rig()
    await runLoop('daily', r.deps, false)
    const again = await runLoop('daily', r.deps, false)
    expect(again.alertsSent).toEqual([])
    expect(again.email).toBeUndefined()
    expect(r.mailer.attempts).toHaveLength(1)
  })

  it('leaves both alerts unrecorded when the mailer throws, so the next day retries', async () => {
    const r = rig()
    r.mailer.failWith = new Error('Resend API 500')
    const out = await runLoop('daily', r.deps, false)
    expect(r.mailer.attempts).toHaveLength(1)
    expect(out.alertsSent).toEqual([])
    expect(out.skipped.join('\n')).toContain('Resend API 500')
    expect((await loadState(r.store)).alerts).toEqual({})

    r.mailer.failWith = null
    const retry = await runLoop('daily', { ...r.deps, now: new Date('2026-10-20T13:00:00Z') }, false)
    expect(retry.alertsSent).toHaveLength(2)
    expect(r.mailer.sent).toHaveLength(1)
  })

  it('records nothing and says so when no mailer is configured', async () => {
    const r = rig({ mailer: null })
    const out = await runLoop('daily', r.deps, false)
    expect(out.skipped).toContain('email: not configured')
    expect(out.alertsSent).toEqual([])
    expect(r.store.data.has(STATE_KEY)).toBe(false)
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

  it('in a dry run returns the email and writes nothing', async () => {
    const r = rig()
    const out = await runLoop('daily', r.deps, true)
    expect(out.email?.subject).toBe('HelixScreen telemetry alert: 2 new')
    expect(out.alertsSent).toEqual([])
    expect(r.mailer.attempts).toEqual([])
    expect(r.store.puts()).toEqual([])
  })
})

describe('runLoop weekly', () => {
  it('stores the report for the previous week and emails the summary, and files nothing', async () => {
    const r = rig()
    const out = await runLoop('weekly', r.deps, false)
    expect(out.week).toBe(WEEK)
    expect(out.reused).toBeUndefined()
    expect(r.tracker.calls).toEqual([])
    expect(out.issues).toEqual([])

    const report = storedReport(r.store)
    expect(report.week).toBe(WEEK)
    expect(report.generated_at).toBe(MONDAY.toISOString())
    expect(report.findings).toEqual(out.findings)
    expect(report.issues).toEqual([])
    expect(report.issues_not_synced).toBe(ISSUES_PENDING)

    expect(r.mailer.sent.map((m) => m.subject)).toEqual([`HelixScreen telemetry, week ${WEEK}`])
    expect(r.mailer.sent[0].text).toContain(ISSUES_PENDING)
    expect(out.alertsSent).toEqual([])
  })

  it('stores the report before emailing', async () => {
    const r = rig()
    let storedAtSend = false
    r.deps.mailer = { send: async () => void (storedAtSend = r.store.data.has(reportKey(WEEK))) }
    await runLoop('weekly', r.deps, false)
    expect(storedAtSend).toBe(true)
  })

  it('returns the stored report on a re-run and reads, sends and writes nothing', async () => {
    const r = rig()
    const first = await runLoop('weekly', r.deps, false)
    const stored = r.store.data.get(reportKey(WEEK))
    const putsBefore = r.store.puts().length

    let healthCalls = 0
    const again = await runLoop('weekly', { ...r.deps, health: async () => (healthCalls++, health()) }, false)
    expect(again.reused).toBe(true)
    expect(again.week).toBe(WEEK)
    expect(again.findings).toEqual(first.findings)
    expect(healthCalls).toBe(0)
    expect(r.store.puts().length).toBe(putsBefore)
    expect(r.store.data.get(reportKey(WEEK))).toBe(stored)
    expect(r.mailer.attempts).toHaveLength(1)
  })

  it('keeps the stored report when the mailer throws', async () => {
    const r = rig()
    r.mailer.failWith = new Error('Resend API 500')
    const out = await runLoop('weekly', r.deps, false)
    expect(out.skipped.join('\n')).toContain('Resend API 500')
    expect(r.store.data.has(reportKey(WEEK))).toBe(true)
  })

  it('emails nothing when the report cannot be stored', async () => {
    const r = rig()
    r.store.failPut = (key) => key === reportKey(WEEK)
    await expect(runLoop('weekly', r.deps, false)).rejects.toThrow('injected put failure')
    expect(r.mailer.attempts).toEqual([])
  })

  it('says with one line that issues are not synced when GitHub is not configured, and the email says so', async () => {
    const r = rig({ tracker: null })
    const out = await runLoop('weekly', r.deps, false)
    expect(out.skipped).toEqual(['github: not configured'])
    expect(storedReport(r.store).issues_not_synced).toBe('GitHub is not configured')
    expect(r.mailer.sent[0].text).toContain('Issues were not synced: GitHub is not configured.')
  })

  it('says the same in a dry run without GitHub', async () => {
    const out = await runLoop('weekly', rig({ tracker: null }).deps, true)
    expect(out.skipped).toEqual(['github: not configured'])
    expect(out.email?.text).toContain('Issues were not synced')
  })

  it('says so when no mailer is configured', async () => {
    const r = rig({ mailer: null })
    const out = await runLoop('weekly', r.deps, false)
    expect(out.skipped).toContain('email: not configured')
    expect(r.store.data.has(reportKey(WEEK))).toBe(true)
  })

  it('in a dry run returns the email, and sends and writes nothing', async () => {
    const r = rig()
    const out = await runLoop('weekly', r.deps, true)
    expect(out.email?.subject).toBe(`HelixScreen telemetry, week ${WEEK}`)
    expect(r.mailer.attempts).toEqual([])
    expect(r.store.puts()).toEqual([])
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

  it('leaves alone a report whose weekly run filed its issues itself', async () => {
    const r = await afterWeekly()
    const synced = { ...storedReport(r.store), issues: [{ fingerprint: 'fp', action: 'created' as const, issue: { number: 7, url: 'u7' } }] }
    delete synced.issues_not_synced
    r.store.data.set(reportKey(WEEK), JSON.stringify(synced))
    const out = await runLoop('sync', r.deps, false)
    expect(out.reused).toBe(true)
    expect(r.tracker.calls).toEqual([])
    expect(storedReport(r.store)).toEqual(synced)
    expect(r.mailer.attempts).toEqual([])
  })

  it('holds a finding whose create fails and still files and emails the rest', async () => {
    const r = await afterWeekly()
    r.tracker.failWhen = (call) => (call.op === 'create' && call.title.includes('SEGV_ACCERR') ? new Error('GitHub POST 502') : null)
    const out = await runLoop('sync', r.deps, false)
    const held = out.issues.filter((i) => i.action === 'held')
    expect(held).toHaveLength(1)
    expect(held[0].error).toContain('GitHub POST 502')
    expect(out.issues.filter((i) => i.action === 'created')).toHaveLength(1)
    expect(out.skipped.some((s) => s.includes('GitHub POST 502'))).toBe(true)
    expect(r.mailer.sent[0].text).toContain('SEGV_ACCERR')
    expect(storedReport(r.store).issues).toEqual(out.issues)
  })

  it('lists a created issue that lacks the telemetry label in skipped', async () => {
    const r = await afterWeekly()
    const orig = r.tracker.create.bind(r.tracker)
    r.tracker.create = async (title, body) => ({ ...(await orig(title, body, [])), labels: [] })
    const out = await runLoop('sync', r.deps, false)
    expect(out.issues.map((i) => i.action)).toEqual(['created', 'created'])
    expect(out.skipped.filter((s) => s.includes('telemetry label'))).toHaveLength(2)
  })

  it('keeps the report and state when the mailer throws', async () => {
    const r = await afterWeekly()
    r.mailer.failWith = new Error('Resend API 500')
    const out = await runLoop('sync', r.deps, false)
    expect(out.skipped.join('\n')).toContain('Resend API 500')
    expect(storedReport(r.store).issues_synced_at).toBe(SYNC_TIME.toISOString())
    expect(Object.keys((await loadState(r.store)).issueComments)).toHaveLength(2)
  })

  it('emails nothing when the report cannot be stored, and keeps the issue state', async () => {
    const r = await afterWeekly()
    r.store.failPut = (key) => key === reportKey(WEEK)
    await expect(runLoop('sync', r.deps, false)).rejects.toThrow('injected put failure')
    expect(r.mailer.attempts).toEqual([])
    expect(Object.keys((await loadState(r.store)).issueComments)).toHaveLength(2)
  })

  it('keeps the report, the email and the result when saving the state fails', async () => {
    const r = await afterWeekly()
    r.store.failPut = (key) => key === STATE_KEY
    const out = await runLoop('sync', r.deps, false)
    expect(storedReport(r.store).issues).toEqual(out.issues)
    expect(r.mailer.sent).toHaveLength(1)
    expect(out.issues.map((i) => i.action)).toEqual(['created', 'created'])
    expect(out.skipped.join('\n')).toContain(`state: injected put failure: ${STATE_KEY}`)
  })

  it('emails nothing when every finding was already commented on this week', async () => {
    const r = await afterWeekly()
    await runLoop('sync', r.deps, false)
    // A fresh report for the same week, as an admin re-run of the weekly run would store.
    r.store.data.delete(reportKey(WEEK))
    await runLoop('weekly', { ...r.deps, now: MONDAY }, false)
    r.mailer.sent.length = 0
    r.mailer.attempts.length = 0
    const out = await runLoop('sync', r.deps, false)
    expect(out.issues.map((i) => i.action)).toEqual(['unchanged', 'unchanged'])
    expect(r.mailer.attempts).toEqual([])
  })

  it('files nothing and says so when GitHub is not configured', async () => {
    const r = await afterWeekly({ tracker: null })
    const out = await runLoop('sync', r.deps, false)
    expect(out.skipped).toEqual(['github: not configured'])
    expect(r.mailer.attempts).toEqual([])
    expect(storedReport(r.store).issues_synced_at).toBeUndefined()
  })

  it('in a dry run returns the would-be issues and email, and files, sends and writes nothing', async () => {
    const r = await afterWeekly()
    const putsBefore = r.store.puts().length
    const out = await runLoop('sync', r.deps, true)
    expect(out.issues.map((i) => i.action)).toEqual(['created', 'created'])
    expect(out.email?.subject).toBe(issuesSubject)
    expect(r.tracker.calls.every((c) => c.op === 'find')).toBe(true)
    expect(r.mailer.attempts).toEqual([])
    expect(r.store.puts().length).toBe(putsBefore)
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

  it('reads again a part the daily run could not read', async () => {
    const { r, calls } = counting({ releasedVersions: async () => Promise.reject(new Error('GitHub 502')) })
    vi.spyOn(console, 'warn').mockImplementation(() => {})
    await runLoop('daily', r.deps, false)
    let tagReads = 0
    await runLoop('weekly', { ...r.deps, now: HOUR_LATER, releasedVersions: async () => (tagReads++, new Set(['1.0.4'])) }, false)
    expect(tagReads).toBe(1)
    expect(calls.health).toBe(1)
  })

  it('reads the comparisons again when the daily run could not', async () => {
    const { r, calls } = counting()
    vi.spyOn(console, 'warn').mockImplementation(() => {})
    const index = r.deps.releases!.index
    await runLoop('daily', { ...r.deps, releases: { index, compare: async () => { throw new Error('ae down') } } }, false)
    await runLoop('weekly', { ...r.deps, now: HOUR_LATER }, false)
    expect(calls.compare).toBe(1)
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

  it('leaves friction out when the weekly run had to read the release tags or the comparisons again', async () => {
    vi.spyOn(console, 'warn').mockImplementation(() => {})
    const reads = { n: 0 }
    const tags = counting({ ...withFriction(reads), releasedVersions: async () => Promise.reject(new Error('GitHub 502')) }).r
    await runLoop('daily', tags.deps, false)
    await runLoop('weekly', { ...tags.deps, now: HOUR_LATER }, false)
    const compared = counting(withFriction(reads)).r
    const index = compared.deps.releases!.index
    await runLoop('daily', { ...compared.deps, releases: { index, compare: async () => { throw new Error('ae down') } } }, false)
    await runLoop('weekly', { ...compared.deps, now: HOUR_LATER }, false)
    expect(reads.n).toBe(0)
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

  it('stores nothing from a dry daily run', async () => {
    const { r } = counting()
    await runLoop('daily', r.deps, true)
    expect(r.store.puts()).toEqual([])
  })
})

describe('loopDeps', () => {
  const config = { accountId: 'a', apiToken: 't' }
  const base = { TELEMETRY_BUCKET: {} as R2Bucket, CLOUDFLARE_ACCOUNT_ID: 'a' }
  const github = { GITHUB_REPO: 'acme/widgets', GITHUB_APP_ID: '1', GITHUB_APP_PRIVATE_KEY: 'pem' }

  it('has no tracker and no release tags when any GitHub App setting is missing', () => {
    for (const missing of Object.keys(github)) {
      const env = { ...base, ...github, [missing]: '' }
      expect(loopDeps(env, config, MONDAY).tracker).toBeNull()
      expect(loopDeps(env, config, MONDAY).releasedVersions).toBeNull()
    }
    expect(loopDeps({ ...base, ...github }, config, MONDAY).releasedVersions).not.toBeNull()
  })

  it('has a tracker for the configured repo when all are set', () => {
    expect(loopDeps({ ...base, ...github }, config, MONDAY).tracker?.repo).toBe('acme/widgets')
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

  it('stores the usage digest in the weekly report and leads the email with it', async () => {
    const digest = { days: 7, eligible: 42, idle_share: 0.5, top_screens: [{ screen: 'home', share: 0.3 }], top_features: [], movers: { up: [], down: [] }, funnels: [] }
    const r = rig({ usage: async () => digest })
    const out = await runLoop('weekly', r.deps, false)
    expect(storedReport(r.store).usage).toEqual(digest)
    expect(out.email!.text.indexOf('Devices counting features: 42')).toBeGreaterThan(-1)
    expect(out.email!.text.indexOf('Where time went')).toBeLessThan(out.email!.text.indexOf('Crash clusters'))
  })

  it('stores and sends the report without usage, and says so, when the digest fails', async () => {
    const r = rig({ usage: async () => Promise.reject(new Error('AE 502')) })
    const out = await runLoop('weekly', r.deps, false)
    expect(storedReport(r.store)).not.toHaveProperty('usage')
    expect(out.skipped).toContain('usage: AE 502')
    expect(r.mailer.sent).toHaveLength(1)
    expect(r.mailer.sent[0].text).not.toContain('Where time went')
  })

  it('stores the comparisons in the weekly report, so the report and its email keep them', async () => {
    const r = rig({ releases: regressed })
    await runLoop('weekly', r.deps, false)
    expect(storedReport(r.store).releases?.map((c) => `${c.version}:${c.verdict.verdict}`)).toEqual(['1.1.2:regressed'])
  })

  it('runs without the comparisons, and says so, when they fail', async () => {
    const r = rig({ releases: { index: async () => INDEX, compare: async () => { throw new Error('ae down') } } })
    vi.spyOn(console, 'warn').mockImplementation(() => {})
    const result = await runLoop('daily', r.deps, false)
    expect(result.skipped).toContain('release comparisons: ae down')
    expect(result.alertsSent.length).toBeGreaterThan(0)
  })
})
