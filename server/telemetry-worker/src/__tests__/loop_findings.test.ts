// SPDX-License-Identifier: GPL-3.0-or-later
import { describe, it, expect } from 'vitest'
import * as T from '../loop/thresholds'
import { findingsFromHealth, versionsNamed, type UpdateFailureGroup } from '../loop/findings'
import type { HealthPayload, ReleaseWindow } from '../health'
import type { ReleaseComparison } from '../release_sample'
import { releaseVerdict, type ReleaseSample } from '../release_verdict'

const WEEK = '2026-W42'

const win = (devices: number, crashFree: number | null): ReleaseWindow => ({
  devices,
  update_failures: 0,
  update_successes: 0,
  crash_free: crashFree,
  crash_rate: null,
  update_failure_rate: null,
  print_success: null,
})

function health(over: Partial<HealthPayload> = {}): HealthPayload {
  return {
    fleet: { actives_cur: 0, actives_prev: 0, cdn_sources: null, cdn_date: null },
    releases: [],
    errors: [],
    crash_clusters: [],
    data_health: [],
    not_applicable: { crashes: null, errors: null, prints: null, updates: null },
    ...over,
  }
}

const cluster = (devices: number, prev = 0, version = '1.0.4', board = 'rpi4') => ({
  signal: 'SIGSEGV',
  fault_code: 'SEGV_MAPERR',
  version,
  board,
  cur: devices * 2,
  prev,
  devices,
})

const run = (h: HealthPayload, groups: UpdateFailureGroup[] = []) => findingsFromHealth(h, groups, WEEK)

const sample = (over: Partial<ReleaseSample> = {}): ReleaseSample => ({
  session_devices: 200,
  crash_devices: 3,
  sessions: 2000,
  crashes: 4,
  update_failures: 1,
  update_successes: 99,
  print_successes: 700,
  print_total: 1000,
  ...over,
})

const comparison = (version: string, a: ReleaseSample, b: ReleaseSample = sample(), baseline = '1.1.1'): ReleaseComparison => ({
  version,
  baseline,
  age_days: 3,
  windows: [],
  a,
  b,
  verdict: releaseVerdict(a, b),
})

describe('crash clusters', () => {
  it('alerts, files or only reports by device count and by what is new this week', () => {
    const err = (devices: number, status: 'new' | 'rising' | 'steady') =>
      health({ errors: [{ category: 'Network', code: 'E42', cur: 10, prev: 1, devices, status }] })
    const crash = (...crash_clusters: ReturnType<typeof cluster>[]) => health({ crash_clusters })
    const update = (devices: number): UpdateFailureGroup[] => [
      { platform: 'Pi', reason: 'Download_Failed', from: '1.0.3', to: '1.0.4', failures: devices * 3, devices },
    ]
    const C = 'crash_cluster:sigsegv|segv_maperr|1.0.4'
    const E = 'error_code:network|e42'
    const U = 'update_failure:pi|download_failed'
    // [case, health, update groups, fingerprint, actions]
    const table: [string, HealthPayload, UpdateFailureGroup[], string, string[]][] = [
      ['new cluster at the threshold', crash(cluster(T.CLUSTER_ALERT_DEVICES)), [], C, ['alert', 'issue', 'report']],
      ['cluster one device short', crash(cluster(T.CLUSTER_ALERT_DEVICES - 1)), [], C, ['report']],
      ['cluster crashed last week', crash(cluster(T.CLUSTER_ALERT_DEVICES, 4)), [], C, ['issue', 'report']],
      ['one board crashed last week', crash(cluster(T.CLUSTER_ALERT_DEVICES), cluster(1, 2, '1.0.4', 'rpi5')), [], C, ['issue', 'report']],
      ['new error', err(T.ERROR_ISSUE_DEVICES, 'new'), [], E, ['issue', 'report']],
      ['rising error', err(T.ERROR_ISSUE_DEVICES, 'rising'), [], E, ['issue', 'report']],
      ['error one device short', err(T.ERROR_ISSUE_DEVICES - 1, 'new'), [], E, ['report']],
      ['steady error on many devices', err(T.ERROR_ISSUE_DEVICES * 10, 'steady'), [], E, ['report']],
      ['update failure at the threshold', health(), update(T.UPDATE_FAILURE_ISSUE_DEVICES), U, ['issue', 'report']],
      ['update failure one device short', health(), update(T.UPDATE_FAILURE_ISSUE_DEVICES - 1), U, ['report']],
    ]
    for (const [name, h, groups, fingerprint, actions] of table) {
      expect(run(h, groups).map((f) => [f.fingerprint, f.actions]), name).toEqual([[fingerprint, actions]])
    }
    expect(run(crash(cluster(T.CLUSTER_ALERT_DEVICES)))[0].dashboardPath).toBe('/stability?version=1.0.4&board=rpi4')
  })

  describe('carried over from another version', () => {
    const rel = (version: string, devices: number) => ({ version, cur: win(devices, null), prev: win(devices, null) })

    it('neither alerts nor files a crash the older release shows at a similar share', () => {
      const f = run(health({
        crash_clusters: [cluster(3, 0, '1.1.2'), cluster(3, 2, '1.1.1')],
        releases: [rel('1.1.2', 173), rel('1.1.1', 198)],
      }))
      const mine = f.find((x) => x.fingerprint.endsWith('|1.1.2'))!
      expect(mine.actions).toEqual(['report'])
      expect(mine.summary.also_on).toBe('1.1.1')
    })

    it('alerts and files when the new release has it on a far larger share of devices', () => {
      const f = run(health({
        crash_clusters: [cluster(12, 0, '1.1.2'), cluster(3, 2, '1.1.1')],
        releases: [rel('1.1.2', 200), rel('1.1.1', 200)],
      }))
      expect(f.find((x) => x.fingerprint.endsWith('|1.1.2'))!.actions).toEqual(['alert', 'issue', 'report'])
    })

    it('stays quiet when no other version has a device count to compare with', () => {
      const f = run(health({ crash_clusters: [cluster(12, 0, '1.1.2'), cluster(3, 2, '1.0.0')], releases: [rel('1.1.2', 200)] }))
      expect(f.find((x) => x.fingerprint.endsWith('|1.1.2'))!.actions).toEqual(['report'])
    })
  })

  const at = (frame: string, devices: number, version = '1.0.4', board = 'rpi4') => ({ ...cluster(devices, 0, version, board), frame })

  it('sums one crash across boards and spellings, and splits it by the first in-binary frame', () => {
    const half = Math.ceil(T.CLUSTER_ISSUE_DEVICES / 2)
    const f = run(health({
      crash_clusters: [
        cluster(half, 0, '1.0.4', 'rpi4'),
        { ...cluster(half, 0, '1.0.4', 'rpi5'), signal: ' sigsegv ' },
        at('0x88f4', 2, '1.0.4', 'rpi4'),
        at('0x88f4', 3, '1.0.4', 'rpi5'),
      ],
    }))
    expect(f.map((x) => x.fingerprint).sort()).toEqual([
      'crash_cluster:sigsegv|segv_maperr|1.0.4',
      'crash_cluster:sigsegv|segv_maperr|1.0.4|0x88f4',
    ])
    const whole = f.find((x) => x.fingerprint.endsWith('|1.0.4'))!
    expect(whole.actions).toEqual(['alert', 'issue', 'report'])
    expect(whole.summary).toMatchObject({ boards: 'rpi4, rpi5', devices: half * 2, crashes: half * 4, previous_crashes: 0 })
    expect(whole.summary).not.toHaveProperty('frame')
    expect(whole.dashboardPath).toBe('/stability?version=1.0.4&board=rpi4%2Crpi5')
    const framed = f.find((x) => x.fingerprint.endsWith('0x88f4'))!
    expect(framed.title).toBe('Crash SIGSEGV SEGV_MAPERR at 0x88f4 in 1.0.4')
    expect(framed.summary).toMatchObject({ frame: '0x88f4', devices: 5, boards: 'rpi4, rpi5' })
  })

  it('counts a crash on another version at a different frame as carried over', () => {
    const f = run(health({ crash_clusters: [at('0x1a2b0', 3, '1.0.5'), at('0x19f00', 3, '1.0.4')] }))
    expect(f.find((x) => x.fingerprint.includes('|1.0.5|'))!.summary.also_on).toBe('1.0.4')
  })
})

describe('builds of versions that were never released', () => {
  const RELEASED = new Set(['1.0.3', '1.0.4', '1.1.1'])
  const released = (h: HealthPayload, groups: UpdateFailureGroup[] = []) => findingsFromHealth(h, groups, WEEK, RELEASED)
  const upd = (from: string, to: string, devices: number, reason = 'unsigned_manifest'): UpdateFailureGroup => ({
    platform: 'pi',
    reason,
    from,
    to,
    failures: devices * 2,
    devices,
  })

  it('alerts and files only for released versions, or for all when the released set is unknown', () => {
    const crash = (version: string) => health({ crash_clusters: [cluster(9, 0, version)] })
    const to = (from: string, target: string, reason: string): UpdateFailureGroup[] => [
      { platform: 'pi', reason, from, to: target, failures: 3, devices: 3 },
    ]
    const beta = '1.2.0-beta.1'
    const T_CRASH = 'Crash SIGSEGV SEGV_MAPERR in '
    const C = 'crash_cluster:sigsegv|segv_maperr|'
    const acts = ['alert', 'issue', 'report']
    // [case, released set, health, update groups, fingerprint, actions, release note, title]
    const table: [string, Set<string> | null, HealthPayload, UpdateFailureGroup[], string, string[], string?, string?][] = [
      ['untagged crash', RELEASED, crash(beta), [], C + beta, ['report'], `no v${beta} tag`, `${T_CRASH}${beta} (not a release)`],
      ['released crash', RELEASED, crash('1.1.1'), [], `${C}1.1.1`, acts, undefined, `${T_CRASH}1.1.1`],
      ['released set unknown', null, crash(beta), [], C + beta, acts],
    ]
    for (const target of ['', 'unknown']) {
      table.push(
        [`target "${target}", released build`, RELEASED, health(), to('1.1.1', target, 'no_cached_update'), 'update_failure:pi|no_cached_update', ['issue', 'report']],
        [`target "${target}", untagged build`, RELEASED, health(), to(beta, target, 'unwritable'), 'update_failure:pi|unwritable|unreleased', ['report'], `untagged: ${beta}`],
      )
    }
    for (const [name, set, h, groups, fingerprint, actions, release, title] of table) {
      const f = findingsFromHealth(h, groups, WEEK, set)
      expect(f.map((x) => [x.fingerprint, x.actions, x.summary.release]), name).toEqual([[fingerprint, actions, release]])
      if (title) expect(f[0].title, name).toBe(title)
    }
  })

  it('reports a release regression of an untagged version without alerting', () => {
    const f = findingsFromHealth(health(), [], WEEK, RELEASED, [comparison('9.9.9-fork', sample({ crash_devices: 30 }))])
    expect(f.length).toBeGreaterThan(0)
    for (const x of f) expect(x.actions).toEqual(['report'])
    expect(f[0].summary.release).toBe('no v9.9.9-fork tag')
  })

  it('files update failures between releases and reports those touching an untagged version apart', () => {
    const f = released(health(), [
      upd('1.0.3', '1.0.4', 2, 'download_failed'),
      upd('1.1.1', '1.0.4', 1, 'download_failed'),
      upd('1.2.0-beta.1', '1.3.28343', 7),
      upd('1.1.1', '1.3.28343', 1),
      upd('1.2.0-beta.1', '1.0.4', 1, 'download_failed'),
    ])
    const ours = f.find((x) => x.fingerprint === 'update_failure:pi|download_failed')!
    expect(ours.actions).toEqual(['issue', 'report'])
    expect(ours.summary).toMatchObject({ failures: 6, devices: 3 })
    const fork = f.filter((x) => x.summary.release !== undefined)
    expect(fork.map((x) => x.fingerprint).sort()).toEqual([
      'update_failure:pi|download_failed|unreleased',
      'update_failure:pi|unsigned_manifest|unreleased',
    ])
    const unsigned = fork.find((x) => x.fingerprint === 'update_failure:pi|unsigned_manifest|unreleased')!
    expect(unsigned.actions).toEqual(['report'])
    expect(unsigned.summary).toMatchObject({ failures: 16, devices: 8, release: 'untagged: 1.2.0-beta.1, 1.3.28343' })
    expect(unsigned.title).toBe('Update failures on pi: unsigned_manifest (not a release)')
    expect(f.some((x) => x.fingerprint === 'update_failure:pi|unsigned_manifest')).toBe(false)
  })
})

describe('release regression against the previous stable at the same age', () => {
  const withComparisons = (...c: ReleaseComparison[]) => findingsFromHealth(health(), [], WEEK, null, c)

  it('alerts on a worse crash metric, only reports the other worse ones, and says nothing otherwise', () => {
    // [case, the release, its baseline, [fingerprint, actions] per finding]
    const table: [string, ReleaseSample, ReleaseSample, [string, string[]][]][] = [
      ['worse crash-free devices', sample({ crash_devices: 12 }), sample(), [['release_regression:1.1.2|crash_free', ['alert', 'report']]]],
      ['worse update failures', sample({ update_failures: 15, update_successes: 85 }), sample(), [['release_regression:1.1.2|update_failure', ['report']]]],
      ['better, or too little data', sample({ crash_devices: 0, update_failures: 1, update_successes: 5 }), sample({ crash_devices: 12 }), []],
      ['same as the baseline', sample(), sample(), []],
    ]
    for (const [name, a, b, found] of table) {
      expect(withComparisons(comparison('1.1.2', a, b)).map((f) => [f.fingerprint, f.actions]), name).toEqual(found)
    }
    const [worse] = withComparisons(comparison('1.1.2', sample({ crash_devices: 12 })))
    expect(worse.summary).toMatchObject({ version: '1.1.2', baseline: '1.1.1', age_days: 3, devices: 200, baseline_devices: 200 })
    expect(worse.dashboardPath).toBe('/releases?compare=1.1.2%2C1.1.1&age=3d')
  })
})

describe('data health', () => {
  it('alerts for every low kind and none for a healthy one', () => {
    const f = run(
      health({
        data_health: [
          { kind: 'session', latest: 1, previous: 1, median: 10, low: true },
          { kind: 'crash', latest: 9, previous: 9, median: 10, low: false },
        ],
      }),
    )
    expect(f).toHaveLength(1)
    expect(f[0].kind).toBe('data_health')
    expect(f[0].fingerprint).toBe(`data_health:session|${WEEK.toLowerCase()}`)
    expect(f[0].actions).toEqual(expect.arrayContaining(['alert', 'report']))
  })
})

describe('ordering and safety', () => {
  it('puts alerts first, then issues, then more devices first', () => {
    const f = run(
      health({
        crash_clusters: [cluster(9, 5, '1.0.1'), cluster(4, 0, '1.0.2'), cluster(7, 5, '1.0.3'), cluster(2, 0, '1.0.5')].map((c, i) => ({ ...c, fault_code: `F${i}` })),
      }),
    )
    expect(f.map((x) => x.fingerprint.split('|')[2])).toEqual(['1.0.2', '1.0.1', '1.0.3', '1.0.5'])
  })

  it('every finding carries report and none contains a 64-hex string', () => {
    const f = run(
      health({
        crash_clusters: [cluster(5)],
        errors: [{ category: 'c', code: 'x', cur: 9, prev: 0, devices: 9, status: 'new' }],
        data_health: [{ kind: 'k', latest: 0, previous: 0, median: 9, low: true }],
      }),
      [{ platform: 'p', reason: 'r', from: '1.0.3', to: '1.0.4', failures: 9, devices: 9 }],
    )
    expect(f.length).toBeGreaterThan(3)
    for (const x of f) {
      expect(x.actions).toContain('report')
      expect(JSON.stringify(x)).not.toMatch(/[0-9a-f]{64}/i)
    }
  })
})

describe('versionsNamed', () => {
  it('names every crash, update and comparison version once, and no placeholder', () => {
    const h = health({ crash_clusters: [cluster(5, 0, '1.0.4'), cluster(5, 0, '1.0.4', 'pi5')] })
    const groups: UpdateFailureGroup[] = [
      { platform: 'pi', reason: 'download', from: '1.0.3', to: '1.0.5', failures: 3, devices: 2 },
      { platform: 'pi', reason: 'download', from: '1.0.2', to: 'unknown', failures: 1, devices: 1 },
      { platform: 'pi', reason: 'download', from: '1.0.4', to: '', failures: 1, devices: 1 },
    ]
    expect(versionsNamed(h, groups, [{ version: '1.1.0' }]).sort()).toEqual(['1.0.2', '1.0.3', '1.0.4', '1.0.5', '1.1.0'])
  })
})
