// SPDX-License-Identifier: GPL-3.0-or-later
import { describe, it, expect } from 'vitest'
import { USAGE_ACTIONS } from '../schema'
import { FUNNELS, USAGE_CATALOG } from '../usage_catalog'
import { eligibleFor, featureReport, firstUseReport, splitReport, timeReport, usageDigest, SPLIT_GROUPS, DIGEST_MOVER_MIN_DEVICES, DIGEST_TOP } from '../usage'

describe('usage catalog', () => {
  it('has a row for every counted action key and none for a key the client never sends', () => {
    expect(Object.keys(USAGE_CATALOG).sort()).toEqual([...USAGE_ACTIONS].sort())
  })

  it('builds every funnel from catalog keys', () => {
    for (const f of FUNNELS) for (const step of f.steps) expect(USAGE_CATALOG[step], `${f.id}: ${step}`).toBeDefined()
  })
})

describe('eligibleFor', () => {
  const rows = [
    { version: '1.1.4', devices: 30 },
    { version: '1.2.0-alpha.8', devices: 5 },
    { version: '1.2.0', devices: 7 },
  ]

  it('counts every eligible device when the key has no since', () => {
    expect(eligibleFor(rows)).toBe(42)
  })

  it('leaves out devices whose last version is below since, prereleases ordered before their release', () => {
    expect(eligibleFor(rows, '1.2.0-alpha.8')).toBe(12)
    expect(eligibleFor(rows, '1.2.0')).toBe(7)
  })
})

describe('featureReport', () => {
  const eligCur = [{ version: '1.2.0', devices: 100 }]
  const eligPrev = [{ version: '1.2.0', devices: 80 }]
  const report = featureReport(
    [
      { action: 'web_setup_layout_applied', devices: 9, uses: 12 },
      { action: 'coach_run_started', devices: 20, uses: 50 },
      { action: 'coach_result_shown', devices: 15, uses: 30 },
      { action: 'coach_result_saved', devices: 6, uses: 6 },
      { action: 'pa_tower_started', devices: 40, uses: 41 },
      { action: 'theme_saved', devices: 0, uses: 0 },
    ],
    eligCur,
    { use: [{ action: 'coach_run_started', devices: 8, uses: 9 }], eligible: eligPrev },
  )
  const row = (key: string) => report.features.find((f) => f.key === key)

  it('gives reach among eligible devices now and in the period before', () => {
    expect(report.eligible).toBe(100)
    expect(row('coach_run_started')).toMatchObject({ devices: 20, eligible: 100, reach: 0.2, prev_reach: 0.1, uses_per_device: 2.5 })
    expect(row('pa_tower_started')?.prev_reach).toBe(0)
  })

  it('groups features by area in catalog order, most devices first within an area', () => {
    expect(report.features.map((f) => f.key)).toEqual([
      'pa_tower_started',
      'coach_run_started',
      'coach_result_shown',
      'coach_result_saved',
      'web_setup_layout_applied',
    ])
  })

  it('lists catalog features nobody used, a zero-device row included', () => {
    const unused = report.unused.map((u) => u.key)
    expect(unused).toContain('theme_saved')
    expect(unused).not.toContain('coach_run_started')
    expect(unused).toHaveLength(Object.keys(USAGE_CATALOG).length - 5)
  })

  it('gives each funnel step its devices and share of the first step', () => {
    const coach = report.funnels.find((f) => f.id === 'coach')!
    expect(coach.steps.map((s) => [s.key, s.devices, s.of_first])).toEqual([
      ['coach_run_started', 20, 1],
      ['coach_result_shown', 15, 0.75],
      ['coach_result_saved', 6, 0.3],
    ])
    const queue = report.funnels.find((f) => f.id === 'job_queue')!
    expect(queue.steps.map((s) => s.of_first)).toEqual([null, null])
  })

  it('keeps a feature used before but not now, at zero, and still lists it as unused now', () => {
    const r = featureReport([], eligCur, { use: [{ action: 'timelapse_played', devices: 12, uses: 20 }], eligible: eligPrev })
    expect(r.features).toEqual([expect.objectContaining({ key: 'timelapse_played', devices: 0, reach: 0, prev_devices: 12, prev_reach: 0.15, uses_per_device: null })])
    expect(r.unused.map((u) => u.key)).toContain('timelapse_played')
  })

  it('has no previous reach when the period before is past the data kept', () => {
    const r = featureReport([{ action: 'pa_tower_started', devices: 2, uses: 2 }], eligCur, null)
    expect(r.features[0]).toMatchObject({ reach: 0.02, prev_reach: null })
  })

  it('has no reach with nobody eligible', () => {
    const empty = featureReport([{ action: 'pa_tower_started', devices: 2, uses: 2 }], [], { use: [], eligible: [] })
    expect(empty.features[0]).toMatchObject({ reach: null, prev_reach: null })
  })
})

describe('splitReport', () => {
  it('keeps the groups with the most eligible devices and counts each feature per group', () => {
    const eligible = [
      ...Array.from({ length: SPLIT_GROUPS + 2 }, (_, i) => ({ version: '1.2.0', devices: 100 - i, grp: `g${i}` })),
      { version: '1.1.4', devices: 50, grp: 'g9' },
      { version: '1.2.0', devices: 3, grp: '' },
    ]
    const out = splitReport(
      [
        { action: 'pa_tower_started', devices: 4, uses: 4, grp: 'g0' },
        { action: 'pa_tower_started', devices: 2, uses: 2, grp: 'g8' },
        { action: 'pa_tower_started', devices: 1, uses: 1, grp: 'g9' },
      ],
      eligible,
    )
    expect(out.groups.map((g) => g.name)).toEqual(['g9', 'g0', 'g1', 'g2', 'g3', 'g4', 'g5', 'g6'])
    expect(out.groups[0].eligible).toBe(141)
    expect(out.devices).toEqual({ pa_tower_started: { g0: 4, g9: 1 } })
  })

  it('names an empty split value unknown', () => {
    const out = splitReport([{ action: 'pa_tower_started', devices: 1, uses: 1, grp: '' }], [{ version: '1.2.0', devices: 3, grp: '' }])
    expect(out.groups).toEqual([{ name: 'unknown', eligible: 3 }])
    expect(out.devices).toEqual({ pa_tower_started: { unknown: 1 } })
  })
})

describe('timeReport', () => {
  const sum = (r: ReturnType<typeof timeReport>) => r.screens.reduce((n, s) => n + s.share, 0) + r.idle_share + r.unattributed_share

  it('shares the reported time among screens, idle and unattributed, summing to 1', () => {
    const r = timeReport(
      [{ screen: 'home', awake_sec: 500, devices: 10 }],
      [{ screen: 'print_status', awake_sec: 200, devices: 4 }],
      200,
      1000,
    )
    expect(r.total_sec).toBe(1000)
    expect(r.screens.map((s) => [s.screen, s.kind, s.share, s.per_device_sec])).toEqual([
      ['home', 'panel', 0.5, 50],
      ['print_status', 'overlay', 0.2, 50],
    ])
    expect(r.idle_share).toBe(0.2)
    expect(r.unattributed_share).toBeCloseTo(0.1)
    expect(sum(r)).toBeCloseTo(1)
  })

  it('takes screens and idle as the whole when they claim more than the windows', () => {
    const r = timeReport([{ screen: 'home', awake_sec: 900, devices: 1 }], [], 300, 1000)
    expect(r.total_sec).toBe(1200)
    expect(r.unattributed_share).toBe(0)
    expect(sum(r)).toBeCloseTo(1)
  })

  it('gives zero shares with no reported time', () => {
    const r = timeReport([], [], 0, 0)
    expect([r.idle_share, r.unattributed_share, r.screens.length]).toEqual([0, 0, 0])
  })
})

describe('usageDigest', () => {
  const elig = [{ version: '1.2.0', devices: 100 }]
  const use = (action: string, devices: number) => ({ action, devices, uses: devices })
  const features = featureReport(
    [use('pa_tower_started', 30), use('coach_run_started', 20), use('coach_result_saved', 5), use('theme_saved', DIGEST_MOVER_MIN_DEVICES - 2), use('filament_purge', 12), use('spool_tag_paired', 40)],
    elig,
    { use: [use('pa_tower_started', 10), use('coach_run_started', 25), use('theme_saved', 1), use('timelapse_played', 15), use('filament_purge', 12), use('spool_tag_paired', 10)], eligible: elig },
  )
  const time = timeReport(
    Array.from({ length: DIGEST_TOP + 2 }, (_, i) => ({ screen: `s${i}`, awake_sec: 100 - i, devices: 1 })),
    [],
    500,
    1000,
  )
  const d = usageDigest(features, time, 7)

  it('ranks reach gains and losses among features with enough devices in either week', () => {
    expect(d.movers.up.map((m) => m.key)).toEqual(['spool_tag_paired', 'pa_tower_started'])
    expect(d.movers.down.map((m) => m.key)).toEqual(['timelapse_played', 'coach_run_started'])
  })

  it('caps the top screens and features, most first', () => {
    expect(d.top_screens.map((s) => s.screen)).toEqual(['s0', 's1', 's2', 's3', 's4'])
    expect(d.top_features.map((f) => f.key)).toEqual(['spool_tag_paired', 'pa_tower_started', 'coach_run_started', 'filament_purge', 'theme_saved'])
    expect(d.idle_share).toBeCloseTo(500 / time.total_sec)
    expect(d.eligible).toBe(100)
  })

  it('gives each funnel its starts and the share that reached the last step', () => {
    expect(d.funnels).toEqual([
      { label: 'First-Layer Coach', starts: 20, completion: 0.25 },
      { label: 'Job queue', starts: 0, completion: null },
      { label: 'Power-loss recovery', starts: 0, completion: null },
    ])
  })

  it('names no movers without a period before', () => {
    const none = usageDigest(featureReport([use('pa_tower_started', 30)], elig, null), time, 90)
    expect(none.movers).toEqual({ up: [], down: [] })
  })
})

describe('firstUseReport', () => {
  const row = (device_id: string, stored_days: number, action = 'coach_run_started', reported_at = '2026-12-01 00:00:00') => ({ device_id, action, stored_days, reported_at });

  it('counts a device once, at its earliest report', () => {
    // Stored values are days + 1: 21 is day 20. The later report of day 0 follows a Clear All Data.
    const later = row('a', 1, 'coach_run_started', '2026-12-05 00:00:00');
    const earlier = row('a', 21, 'coach_run_started', '2026-12-02 00:00:00');
    for (const data of [[later, earlier], [earlier, later]]) {
      const [f] = firstUseReport({ data }).features;
      expect(f).toMatchObject({ key: 'coach_run_started', devices: 1, median: 20, p25: 20, p75: 20 });
    }
  });

  it('takes the median and quartiles over devices, interpolating between neighbors', () => {
    const days = [0, 1, 2, 3, 10];
    const [f] = firstUseReport({ data: days.map((d, i) => row(`d${i}`, d + 1)) }).features;
    expect(f).toMatchObject({ devices: 5, p25: 1, median: 2, p75: 3 });
    const [g] = firstUseReport({ data: [row('a', 1), row('b', 5)] }).features;
    expect(g).toMatchObject({ devices: 2, median: 2 });
  });

  it('keeps features apart and ignores rows with no first use', () => {
    const { features } = firstUseReport({ data: [row('a', 3), row('a', 9, 'pa_tower_started'), row('b', 0)] });
    expect(features.map((f) => [f.key, f.devices])).toEqual([['coach_run_started', 1], ['pa_tower_started', 1]]);
  });

  it('is empty without rows', () => {
    expect(firstUseReport({ data: [] }).features).toEqual([]);
  });
});
