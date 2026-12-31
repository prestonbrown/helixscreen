// SPDX-License-Identifier: GPL-3.0-or-later
import { describe, expect, it } from 'vitest'
import { groupVersionRates } from '../../../analytics-dashboard/src/utils/versions'
import { canonicalModelKey, isFilterable } from '../../../analytics-dashboard/src/utils/models'
import { groupMaterialSets } from '../../../analytics-dashboard/src/utils/materials'
import { filterValues } from '../queries'
import { byDaysSinceRelease } from '../../../analytics-dashboard/src/utils/releaseCompare'

describe('canonicalModels', () => {
  it('folds case, separators and a trailing parenthetical', () => {
    const keys = ['creality_ender_3_v3_ke', 'Creality Ender 3 V3 KE', 'Creality Ender-3 V3 KE'].map(canonicalModelKey)
    expect(new Set(keys).size).toBe(1)
    expect(canonicalModelKey('FlashForge Adventurer 5M Pro (ForgeX)')).toBe(
      canonicalModelKey('FlashForge Adventurer 5M Pro')
    )
    expect(canonicalModelKey('K1')).toBe(canonicalModelKey('Creality K1'))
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
