// SPDX-License-Identifier: GPL-3.0-or-later
import { describe, expect, it } from 'vitest'
import { groupVersionRates, groupVersions } from '../../../analytics-dashboard/src/utils/versions'
import { formatRateOf, ppChange } from '../../../analytics-dashboard/src/utils/format'
import { canonicalModelKey, canonicalModels, isFilterable } from '../../../analytics-dashboard/src/utils/models'
import { groupMaterialSets } from '../../../analytics-dashboard/src/utils/materials'
import { filterValues } from '../queries'
import { byDaysSinceRelease, parseCompareQuery } from '../../../analytics-dashboard/src/utils/releaseCompare'
import { needsAttention, newDevices } from '../../../analytics-dashboard/src/utils/overview'
import { trimPartialDays } from '../../../analytics-dashboard/src/utils/series'

const rows = (names: string[]) => names.map((name, i) => ({ name, count: i + 1 }))
const LIVE = ['1.1.0-beta.9', '1.1.0-beta.8', '1.0.5', '1.0.4', '1.0.0', '0.99.118', '0.99.30']


describe('groupVersions', () => {
  it('collapses betas of an absent release and old lines', () => {
    const out = groupVersions(rows(LIVE), new Set())
    expect(out.map((g) => g.label)).toEqual([
      '1.1.0 betas (2)',
      '1.0.5',
      '1.0.4',
      '1.0.0',
      '0.99.x (2 versions)'
    ])
    expect(out[0].key).toBe('betas:1.1.0')
    expect(out[0].members).toEqual(['1.1.0-beta.9', '1.1.0-beta.8'])
    expect(out[0].expandable).toBe(true)
    expect(out[4]).toMatchObject({ key: 'line:0.99', expandable: true, count: 6 + 7, members: ['0.99.118', '0.99.30'] })
  })

  it('expands the other-builds row to a header and its members', () => {
    const known = new Set(['1.1.2'])
    const out = groupVersions(rows(['1.3.28343', '1.1.2']), new Set(['other']), known)
    expect(out.map((g) => g.label)).toEqual(['1.1.2', 'other builds ▾', '1.3.28343'])
  })

  it('expands a collapsed line to a header and its members, newest first', () => {
    const out = groupVersions(rows(LIVE), new Set(['line:0.99']))
    expect(out.slice(-3).map((g) => [g.label, g.expandable, g.expanded ?? false])).toEqual([
      ['0.99.x ▾', true, true],
      ['0.99.118', false, false],
      ['0.99.30', false, false]
    ])
    expect(out[out.length - 3]).toMatchObject({ key: 'line:0.99', count: 6 + 7, members: ['0.99.118', '0.99.30'] })
  })
})

describe('canonicalModels', () => {
  it('folds case, separators and a trailing parenthetical', () => {
    const keys = ['creality_ender_3_v3_ke', 'Creality Ender 3 V3 KE', 'Creality Ender-3 V3 KE'].map(canonicalModelKey)
    expect(new Set(keys).size).toBe(1)
    expect(canonicalModelKey('FlashForge Adventurer 5M Pro (ForgeX)')).toBe(
      canonicalModelKey('FlashForge Adventurer 5M Pro')
    )
    expect(canonicalModelKey('K1')).toBe(canonicalModelKey('Creality K1'))
  })

  it('labels with the biggest spelling and keeps every member', () => {
    const out = canonicalModels([
      { name: 'K1', count: 3 },
      { name: 'Creality K1', count: 10 },
      { name: 'Unknown', count: 50 },
      { name: '', count: 1 }
    ])
    expect(out.map((g) => g.label)).toEqual(['Unknown', 'Creality K1', ''])
    expect(out[1]).toMatchObject({ key: 'model:creality k1', count: 13, members: ['K1', 'Creality K1'] })
  })
})

describe('isFilterable', () => {
  it('rejects values the worker would alter or split', () => {
    expect(isFilterable("CdO - Cubo dell'Odio")).toBe(false)
    expect(isFilterable('Voron 2.4')).toBe(true)
    expect(isFilterable('a,b')).toBe(false)
    expect(isFilterable(' Voron 2.4')).toBe(false)
    expect(isFilterable('Voron 2.4 ')).toBe(false)
    expect(isFilterable('')).toBe(false)
  })

  // Filterable exactly when the worker's parse of the value gives back the value itself.
  const workerKeeps = (raw: string) => {
    const parsed = filterValues(raw)
    return parsed.length === 1 && parsed[0] === raw
  }
  const printable = Array.from({ length: 95 }, (_, i) => String.fromCharCode(32 + i))
  const cases = [
    ...printable.map((c) => `a${c}b`),
    ...printable,
    'Voron 2.4', ' Voron', 'Voron ', '\tVoron', '', ',', 'a,b', "CdO - Cubo dell'Odio", 'Prusa MK4\u00e9', 'K1 (Max)/SE+',
  ]
  it.each(cases.map((c) => [JSON.stringify(c), c]))('agrees with the worker on %s', (_label, raw) => {
    expect(isFilterable(raw)).toBe(workerKeeps(raw))
  })
})

describe('groupMaterialSets', () => {
  it('merges spellings with a count-weighted rate', () => {
    const out = groupMaterialSets([
      { type: 'PLA;PLA', count: 72, success_rate: 0.9 },
      { type: 'PLA', count: 28, success_rate: 0.5 }
    ])
    expect(out).toHaveLength(1)
    expect(out[0]).toMatchObject({ key: 'set:PLA', label: 'PLA', count: 100, members: ['PLA;PLA', 'PLA'] })
    expect(out[0].success_rate).toBeCloseTo(0.788, 3)
  })
  it('gives a null rate, not 0, to a set with no prints', () => {
    expect(groupMaterialSets([{ type: 'PLA', count: 0, success_rate: 0 }])[0].success_rate).toBeNull()
  })
})

describe('trimPartialDays', () => {
  const day = (date: string) => ({ date })
  it('drops the first day and today', () => {
    const s = ['2026-10-10', '2026-10-11', '2026-10-12', '2026-10-13'].map(day)
    expect(trimPartialDays(s, '2026-10-13').map((p) => p.date)).toEqual(['2026-10-11', '2026-10-12'])
  })
})

describe('ppChange', () => {
  it('signs the change in percentage points and judges it by the good direction', () => {
    expect(ppChange(0.92, 0.9, true)).toEqual({ text: '↑ +2.0pp', tone: 'good' })
    expect(ppChange(0.92, 0.9, false)).toEqual({ text: '↑ +2.0pp', tone: 'bad' })
    expect(ppChange(0.05, 0.08, false)).toEqual({ text: '↓ -3.0pp', tone: 'good' })
  })
})

describe('groupVersionRates', () => {
  const r = (version: string, numerator: number, denominator: number, rate: number | null = numerator / denominator) => ({
    version,
    numerator,
    denominator,
    rate
  })
  it('recombines a group from member counts, not by averaging rates', () => {
    const out = groupVersionRates(
      [r('1.1.0', 0, 5), r('1.0.5', 1, 10), r('1.0.4', 1, 10), r('0.99.2', 9, 10), r('0.99.1', 1, 990)],
      new Set()
    )
    const line = out.find((g) => g.key === 'line:0.99')!
    expect(line).toMatchObject({ numerator: 10, denominator: 1000, members: ['0.99.2', '0.99.1'] })
    expect(line.rate).toBeCloseTo(0.01)
    expect(out.find((g) => g.key === '1.0.5')!.rate).toBeCloseTo(0.1)
  })
  it('keeps null when the filters make every member inapplicable or nothing was counted', () => {
    const out = groupVersionRates([r('1.0.5', 0, 4, null), r('1.0.4', 0, 0, null)], new Set())
    expect(out.map((g) => g.rate)).toEqual([null, null])
    expect(groupVersionRates([r('1.0.5', 0, 0, 0)], new Set())[0].rate).toBeNull()
  })
})

describe('formatRateOf', () => {
  it('shows the counts a rate rests on beside it', () => {
    expect(formatRateOf(1, 1, 1)).toBe('100.0% (1/1)')
    expect(formatRateOf(0.25, 1, 4)).toBe('25.0% (1/4)')
    expect(formatRateOf(0.5, 1200, 2400)).toBe('50.0% (1,200/2,400)')
  })
})

describe('release compare URL state', () => {
  it('reads the link the release email sends', () => {
    expect(parseCompareQuery({ compare: '1.1.2,1.1.1', age: '3d' })).toEqual({ a: '1.1.2', b: '1.1.1', age: 3 })
  })
})

describe('byDaysSinceRelease', () => {
  const index = {
    generated_at: '',
    releases: [
      { version: '1.1.1', published_at: '2026-11-28T18:00:00Z', prerelease: false },
      { version: '1.1.2', published_at: '2026-12-04T09:00:00Z', prerelease: false },
    ],
  }
  const row = (date: string, version: string, devices: number) => ({ date, version, devices })

  it('lines each version up on its own release day', () => {
    const rows = [row('2026-11-28', '1.1.1', 5), row('2026-11-29', '1.1.1', 30), row('2026-12-04', '1.1.2', 8), row('2026-12-05', '1.1.2', 40)]
    const { days, series } = byDaysSinceRelease(rows, index, ['1.1.2', '1.1.1'], 3)
    expect(days).toEqual([0, 1, 2, 3])
    expect(series).toEqual([
      { version: '1.1.2', devices: [8, 40, null, null] },
      { version: '1.1.1', devices: [5, 30, 0, 0] },
    ])
  })

  it('leaves days before the rows begin as null, and versions without a release out', () => {
    const rows = [row('2026-12-01', '1.1.1', 50), row('2026-12-01', '1.1.0-fork', 3)]
    const { series } = byDaysSinceRelease(rows, index, ['1.1.1', '1.1.0-fork'], 4)
    expect(series).toEqual([{ version: '1.1.1', devices: [null, null, null, 50, null] }])
  })
})

describe('overview headline', () => {
  const growth = [
    { date: '2026-12-01', total: 400 },
    { date: '2026-12-07', total: 438 },
  ]

  it('counts devices new to the fleet only from the first-seen register', () => {
    expect(newDevices(growth, { basis: 'first_ever', since: '2026-09-09' })).toBe(38)
    expect(newDevices(growth, { basis: 'window' })).toBeNull()
    expect(newDevices([], { basis: 'first_ever', since: '2026-09-09' })).toBeNull()
  })

  it('lists what alerted or filed, alerts first, then by devices', () => {
    const f = (title: string, actions: string[], devices: number) =>
      ({ kind: 'crash_cluster', fingerprint: title, actions, title, summary: { devices }, dashboardPath: '/' }) as never
    const report = {
      week: '2026-W49', generated_at: '', health: {} as never, issues: [],
      findings: [f('quiet', ['report'], 99), f('issue small', ['issue', 'report'], 4), f('alert small', ['alert', 'report'], 3), f('issue big', ['issue', 'report'], 9)],
    }
    expect(needsAttention(report).map((x) => x.title)).toEqual(['alert small', 'issue big', 'issue small'])
    expect(needsAttention(null)).toEqual([])
  })
})
