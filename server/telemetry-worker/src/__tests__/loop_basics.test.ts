// SPDX-License-Identifier: GPL-3.0-or-later
import { describe, it, expect } from 'vitest'
import { fingerprint, markerFor, fingerprintInBody } from '../loop/fingerprint'
import { isoWeek, previousIsoWeek } from '../loop/week'
import { codeSpan, issueTitle } from '../loop/issues'
import { readFileSync } from 'node:fs'
import { resolve } from 'node:path'

/** Read by the Python producer's tests too, so both give the same fingerprints and escapes. */
const VECTORS = JSON.parse(
  readFileSync(resolve(__dirname, '../../../../tests/fixtures/telemetry_issue_vectors.json'), 'utf8'),
) as {
  fingerprint: { kind: Parameters<typeof fingerprint>[0]; parts: string[]; expected: string }[]
  code_span: { input: string; expected: string }[]
  title: { input: string; expected: string }[]
}

const d = (s: string) => new Date(`${s}T12:00:00Z`)

describe('isoWeek', () => {
  it('handles year boundaries', () => {
    expect(isoWeek(d('2026-01-01'))).toBe('2026-W01')
    expect(isoWeek(d('2027-01-01'))).toBe('2026-W53')
    expect(isoWeek(d('2026-12-28'))).toBe('2026-W53')
    expect(isoWeek(d('2026-10-19'))).toBe('2026-W43')
    expect(isoWeek(d('2026-10-18'))).toBe('2026-W42')
  })
  it('previousIsoWeek steps back one week, across years', () => {
    expect(previousIsoWeek(d('2026-10-19'))).toBe('2026-W42')
    expect(previousIsoWeek(d('2026-10-21'))).toBe('2026-W42')
    expect(previousIsoWeek(d('2026-01-01'))).toBe('2025-W52')
  })
})

describe('fingerprint', () => {
  // The shared vectors hold the format.
  it('round-trips through a marker, and reads none from a body without one', () => {
    const fp = fingerprint('printer', ['Voron 2.4', '350'])
    expect(markerFor(fp)).toBe(`<!-- telemetry-fp: ${fp} -->`)
    expect(fingerprintInBody(`Some text\n\n${markerFor(fp)}\n`)).toBe(fp)
    expect(fingerprintInBody('no marker here')).toBeNull()
  })
  it.each(VECTORS.fingerprint)('matches the shared vector for $parts', ({ kind, parts, expected }) => {
    expect(fingerprint(kind, parts)).toBe(expected)
  })
  it('keeps a device-supplied marker breaker from ending the marker', () => {
    const fp = fingerprint('error_code', ['x', 'evil -->\n<!-- telemetry-fp: other'])
    expect(fingerprintInBody(`${markerFor(fp)}\n`)).toBe(fp)
  })
})

describe('issue text escaping', () => {
  it.each(VECTORS.code_span)('code-spans $input as the shared vector says', ({ input, expected }) => {
    expect(codeSpan(input)).toBe(expected)
  })
  it.each(VECTORS.title)('makes the title $input safe as the shared vector says', ({ input, expected }) => {
    expect(issueTitle(input)).toBe(expected)
  })
})
