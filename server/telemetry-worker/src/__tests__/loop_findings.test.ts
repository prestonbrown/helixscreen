// SPDX-License-Identifier: GPL-3.0-or-later
import { describe, it, expect } from 'vitest'
import * as T from '../loop/thresholds'
import { findingsFromHealth, versionsNamed, type UpdateFailureGroup } from '../loop/findings'
import type { HealthPayload, ReleaseWindow } from '../health'
import type { ReleaseComparison } from '../release_sample'
import { releaseVerdict, type ReleaseSample } from '../release_verdict'
import { updateFailureGroupsQuery, UPDATE_DEFERRED_REASON } from '../queries'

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
  it('alerts and files at the device threshold, new this week', () => {
    const f = run(health({ crash_clusters: [cluster(T.CLUSTER_ALERT_DEVICES)] }))
    expect(f).toHaveLength(1)
    expect(f[0].kind).toBe('crash_cluster')
    expect(f[0].fingerprint).toBe('crash_cluster:sigsegv|segv_maperr|1.0.4')
    expect(f[0].actions).toEqual(expect.arrayContaining(['alert', 'issue', 'report']))
    expect(f[0].dashboardPath).toBe('/stability?version=1.0.4&board=rpi4')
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

  it('does nothing one device below the thresholds, but still reports', () => {
    const f = run(health({ crash_clusters: [cluster(T.CLUSTER_ALERT_DEVICES - 1)] }))
    expect(f).toHaveLength(1)
    expect(f[0].actions).toEqual(['report'])
  })

  it('sums one crash across boards into one finding that crosses the thresholds', () => {
    const half = Math.ceil(T.CLUSTER_ISSUE_DEVICES / 2)
    const f = run(health({ crash_clusters: [cluster(half, 0, '1.0.4', 'rpi4'), cluster(half, 0, '1.0.4', 'rpi5')] }))
    expect(f).toHaveLength(1)
    expect(f[0].actions).toEqual(['alert', 'issue', 'report'])
    expect(f[0].summary).toMatchObject({ boards: 'rpi4, rpi5', devices: half * 2, crashes: half * 4, previous_crashes: 0 })
    expect(f[0].dashboardPath).toBe('/stability?version=1.0.4&board=rpi4%2Crpi5')
  })

  it('makes one finding per fingerprint, whatever the spelling of its parts', () => {
    const rows = [cluster(1, 0, '1.0.4', 'a'), { ...cluster(1, 0, '1.0.4', 'b'), signal: ' sigsegv ' }, cluster(1, 0, '1.0.5', 'a')]
    const f = run(health({ crash_clusters: rows }))
    expect(f.map((x) => x.fingerprint).sort()).toEqual([
      'crash_cluster:sigsegv|segv_maperr|1.0.4',
      'crash_cluster:sigsegv|segv_maperr|1.0.5',
    ])
  })

  it('does not alert an aggregate one of whose boards crashed last week', () => {
    const f = run(health({ crash_clusters: [cluster(T.CLUSTER_ALERT_DEVICES, 0, '1.0.4', 'rpi4'), cluster(1, 2, '1.0.4', 'rpi5')] }))
    expect(f).toHaveLength(1)
    expect(f[0].actions).toEqual(['issue', 'report'])
  })

  describe('split by the first in-binary frame', () => {
    const at = (frame: string, devices: number, version = '1.0.4', board = 'rpi4') => ({ ...cluster(devices, 0, version, board), frame })

    it('makes one finding per frame, named by it, and keeps the frameless fingerprint unchanged', () => {
      const f = run(health({ crash_clusters: [at('0x1a2b0', 4), at('0x88f4', 2), at('', 1)] }))
      expect(f.map((x) => x.fingerprint).sort()).toEqual([
        'crash_cluster:sigsegv|segv_maperr|1.0.4',
        'crash_cluster:sigsegv|segv_maperr|1.0.4|0x1a2b0',
        'crash_cluster:sigsegv|segv_maperr|1.0.4|0x88f4',
      ])
      const big = f.find((x) => x.fingerprint.endsWith('0x1a2b0'))!
      expect(big.title).toBe('Crash SIGSEGV SEGV_MAPERR at 0x1a2b0 in 1.0.4')
      expect(big.summary).toMatchObject({ frame: '0x1a2b0', devices: 4 })
      expect(f.find((x) => x.fingerprint.endsWith('|1.0.4'))!.summary).not.toHaveProperty('frame')
    })

    it('sums one frame across boards', () => {
      const f = run(health({ crash_clusters: [at('0x88f4', 2, '1.0.4', 'rpi4'), at('0x88f4', 3, '1.0.4', 'rpi5')] }))
      expect(f).toHaveLength(1)
      expect(f[0].summary).toMatchObject({ devices: 5, boards: 'rpi4, rpi5' })
    })

    it('matches a crash on another version at a different frame as carried over', () => {
      const f = run(health({ crash_clusters: [at('0x1a2b0', 3, '1.0.5'), at('0x19f00', 3, '1.0.4')] }))
      expect(f.find((x) => x.fingerprint.includes('|1.0.5|'))!.summary.also_on).toBe('1.0.4')
    })
  })

  it('does not alert a cluster that crashed last week, but still files it', () => {
    const f = run(health({ crash_clusters: [cluster(T.CLUSTER_ALERT_DEVICES, 4)] }))
    expect(f[0].actions).toEqual(expect.arrayContaining(['issue', 'report']))
    expect(f[0].actions).not.toContain('alert')
  })
})

describe('error codes', () => {
  const err = (devices: number, status: 'new' | 'rising' | 'steady') => ({
    category: 'Network',
    code: 'E42',
    cur: 10,
    prev: 1,
    devices,
    status,
  })

  it.each(['new', 'rising'] as const)('files a %s error at the device threshold', (status) => {
    const f = run(health({ errors: [err(T.ERROR_ISSUE_DEVICES, status)] }))
    expect(f).toHaveLength(1)
    expect(f[0].kind).toBe('error_code')
    expect(f[0].fingerprint).toBe('error_code:network|e42')
    expect(f[0].actions).toContain('issue')
  })

  it('does not file one device below the threshold', () => {
    const f = run(health({ errors: [err(T.ERROR_ISSUE_DEVICES - 1, 'new')] }))
    expect(f.flatMap((x) => x.actions)).not.toContain('issue')
  })

  it('never files a steady error, however many devices', () => {
    const f = run(health({ errors: [err(T.ERROR_ISSUE_DEVICES * 10, 'steady')] }))
    expect(f.flatMap((x) => x.actions)).not.toContain('issue')
  })

  it('carries every cause of a hang split in the summary, next to the app-blocked count', () => {
    const hang: HealthPayload['errors'][number] = {
      category: 'ui',
      code: 'main_loop_hang',
      cur: 2,
      prev: 0,
      devices: 2,
      status: 'new',
      split: { suspended: 1, host_memory: 3, app_blocked: 2, unknown: 1 },
      total: 7,
    }
    const f = run(health({ errors: [hang] }))
    expect(f[0].summary).toMatchObject({
      count: 2,
      hangs_app_blocked: 2,
      hangs_host_out_of_memory: 3,
      hangs_app_suspended: 1,
      hangs_cause_unknown: 1,
    })
  })
})

describe('update failures', () => {
  const grp = (devices: number): UpdateFailureGroup => ({
    platform: 'Pi',
    reason: 'Download_Failed',
    from: '1.0.3',
    to: '1.0.4',
    failures: devices * 3,
    devices,
  })

  it('files at the device threshold', () => {
    const f = run(health(), [grp(T.UPDATE_FAILURE_ISSUE_DEVICES)])
    expect(f).toHaveLength(1)
    expect(f[0].kind).toBe('update_failure')
    expect(f[0].fingerprint).toBe('update_failure:pi|download_failed')
    expect(f[0].actions).toEqual(expect.arrayContaining(['issue', 'report']))
  })

  it('does not file one device below it', () => {
    const f = run(health(), [grp(T.UPDATE_FAILURE_ISSUE_DEVICES - 1)])
    expect(f.flatMap((x) => x.actions)).not.toContain('issue')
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

  it('reports a crash cluster on an untagged version, with no alert or issue, and says why', () => {
    const f = released(health({ crash_clusters: [cluster(9, 0, '1.2.0-beta.1')] }))
    expect(f).toHaveLength(1)
    expect(f[0].fingerprint).toBe('crash_cluster:sigsegv|segv_maperr|1.2.0-beta.1')
    expect(f[0].actions).toEqual(['report'])
    expect(f[0].title).toBe('Crash SIGSEGV SEGV_MAPERR in 1.2.0-beta.1 (not a release)')
    expect(f[0].summary.release).toBe('no v1.2.0-beta.1 tag')
  })

  it('keeps a crash cluster on a released version as it was', () => {
    const f = released(health({ crash_clusters: [cluster(9, 0, '1.1.1')] }))
    expect(f[0].actions).toEqual(['alert', 'issue', 'report'])
    expect(f[0].title).toBe('Crash SIGSEGV SEGV_MAPERR in 1.1.1')
    expect(f[0].summary.release).toBeUndefined()
  })

  it('counts every version when the released set is unknown', () => {
    const f = findingsFromHealth(health({ crash_clusters: [cluster(9, 0, '1.2.0-beta.1')] }), [], WEEK, null)
    expect(f[0].actions).toEqual(['alert', 'issue', 'report'])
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

describe('update failures without a target version', () => {
  const RELEASED = new Set(['1.1.1'])
  const grp = (from: string, to: string, reason: string): UpdateFailureGroup => ({ platform: 'pi', reason, from, to, failures: 3, devices: 3 })

  it.each(['', 'unknown'])('judges a failure with target %j by the running version alone', (to) => {
    const ours = findingsFromHealth(health(), [grp('1.1.1', to, 'no_cached_update')], WEEK, RELEASED)
    expect(ours).toHaveLength(1)
    expect(ours[0].fingerprint).toBe('update_failure:pi|no_cached_update')
    expect(ours[0].actions).toEqual(['issue', 'report'])
    const fork = findingsFromHealth(health(), [grp('1.2.0-beta.1', to, 'service_dest_unwritable')], WEEK, RELEASED)
    expect(fork[0].actions).toEqual(['report'])
    expect(fork[0].summary.release).toBe('untagged: 1.2.0-beta.1')
  })
})

describe('release regression against the previous stable at the same age', () => {
  const withComparisons = (...c: ReleaseComparison[]) => findingsFromHealth(health(), [], WEEK, null, c)

  it('alerts once per worse crash metric, with a fingerprint free of the week', () => {
    const f = withComparisons(comparison('1.1.2', sample({ crash_devices: 12 })))
    const crashFree = f.find((x) => x.fingerprint === 'release_regression:1.1.2|crash_free')!
    expect(crashFree.actions).toEqual(['alert', 'report'])
    expect(crashFree.summary).toMatchObject({ version: '1.1.2', baseline: '1.1.1', age_days: 3, devices: 200, baseline_devices: 200 })
    expect(crashFree.dashboardPath).toBe('/releases?compare=1.1.2%2C1.1.1&age=3d')
  })

  it('reports, never alerts, a worse update-failure or print-success rate', () => {
    const f = withComparisons(comparison('1.1.2', sample({ update_failures: 15, update_successes: 85 })))
    expect(f).toHaveLength(1)
    expect(f[0].fingerprint).toBe('release_regression:1.1.2|update_failure')
    expect(f[0].actions).toEqual(['report'])
  })

  it('finds nothing for a better metric or one with too little data', () => {
    const better = sample({ crash_devices: 0, update_failures: 1, update_successes: 5 })
    expect(withComparisons(comparison('1.1.2', better, sample({ crash_devices: 12 })))).toEqual([])
  })

  it('finds nothing when the release matches its baseline', () => {
    expect(withComparisons(comparison('1.1.2', sample()))).toEqual([])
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

describe('updateFailureGroupsQuery', () => {
  const sql = updateFailureGroupsQuery([0, 7])

  it('excludes the deferred-for-print reason by the shared constant', () => {
    expect(sql).toContain(`!= '${UPDATE_DEFERRED_REASON}'`)
    expect(UPDATE_DEFERRED_REASON).toBe('print_in_progress')
  })

  it('groups update_failed rows by platform, reason and the versions moved between, over the window', () => {
    expect(sql).toContain("index1 = 'update_failed'")
    expect(sql).toContain('GROUP BY platform, reason, from_ver, to_ver')
    expect(sql).toContain('count(DISTINCT')
    expect(sql).toContain("INTERVAL '7' DAY")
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
