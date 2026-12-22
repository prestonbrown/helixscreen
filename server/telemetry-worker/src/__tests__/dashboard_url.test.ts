// SPDX-License-Identifier: GPL-3.0-or-later
import { describe, expect, it } from 'vitest'
import {
  applyDrill,
  applyDrills,
  buildDashQuery,
  parseDashQuery,
  type DashQuery,
} from '../../../analytics-dashboard/src/utils/urlState'

const FULL = {
  range: '90d',
  platform: 'pi,ad5m',
  version: '1.0.5,1.0.4',
  model: 'Voron 2.4,Prusa MK4',
  board: 'btt-octopus',
  expand: 'line:0.99,betas:1.1.0'
}

describe('parseDashQuery / buildDashQuery', () => {
  it('round-trips a query carrying every key', () => {
    const parsed = parseDashQuery(FULL)
    expect(parsed).toEqual({
      range: '90d',
      filters: {
        platform: ['pi', 'ad5m'],
        version: ['1.0.5', '1.0.4'],
        model: ['Voron 2.4', 'Prusa MK4'],
        board: ['btt-octopus']
      },
      expand: ['line:0.99', 'betas:1.1.0']
    })
    expect(buildDashQuery(parsed)).toEqual(FULL)
  })

  it('falls back to 30d for a malformed range', () => {
    for (const bad of ['abc', '30', 'd30', '30d;', '-7d', '']) {
      expect(parseDashQuery({ range: bad }).range, bad).toBe('30d')
    }
    expect(parseDashQuery({ range: '7d' }).range).toBe('7d')
  })
})

describe('applyDrill', () => {
  const base = (): DashQuery => parseDashQuery({ range: '7d', model: 'Old', platform: 'pi' })

  it('keeps every member of a group and dedupes', () => {
    const members = ['0.99.118', '0.99.30', '0.99.118', '0.99.7']
    const out = applyDrill(base(), 'version', members)
    expect(out.filters.version).toEqual(['0.99.118', '0.99.30', '0.99.7'])
    expect(buildDashQuery(out).version).toBe('0.99.118,0.99.30,0.99.7')
  })
})

describe('applyDrills', () => {
  it('sets version and board in one step and keeps the rest', () => {
    const before = parseDashQuery({ range: '7d', platform: 'pi', version: '0.99.1', expand: 'line:0.99' })
    const after = applyDrills(before, { version: ['1.0.5', '1.0.5'], board: ['k1'] })
    expect(buildDashQuery(after)).toEqual({
      range: '7d',
      platform: 'pi',
      version: '1.0.5',
      board: 'k1',
      expand: 'line:0.99'
    })
    expect(before.filters.version).toEqual(['0.99.1'])
  })
})
