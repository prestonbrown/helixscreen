// SPDX-License-Identifier: GPL-3.0-or-later
// The Friction page's reading of /v1/dashboard/friction: shares for stacked bars, and
// quick-close rows ranked only where enough opens stand behind the rate.

import { FRICTION_MIN_VOLUME, type Bounce, type FrictionReport } from '../../../telemetry-worker/src/friction'

export interface Segment {
  key: string
  label: string
  value: number
  share: number
}

/** The parts with a value, each with its share of the total; none when no part has one. */
export function segments(parts: { key: string; label: string; value: number }[]): Segment[] {
  const total = parts.reduce((n, p) => n + p.value, 0)
  return parts.filter((p) => p.value > 0).map((p) => ({ ...p, share: p.value / total }))
}

export interface BounceRow extends Bounce {
  kind: 'Overlay' | 'Dialog'
  /** False when too few opens stand behind the rate; such rows follow the ranked ones, greyed. */
  ranked: boolean
}

/** Overlays and dialogs together: rates from FRICTION_MIN_VOLUME opens up first, highest first, then the rest by opens. */
export function bounceRows(bounces: FrictionReport['bounces']): BounceRow[] {
  const rows: BounceRow[] = [
    ...bounces.overlays.map((b) => ({ ...b, kind: 'Overlay' as const, ranked: b.opens >= FRICTION_MIN_VOLUME })),
    ...bounces.dialogs.map((b) => ({ ...b, kind: 'Dialog' as const, ranked: b.opens >= FRICTION_MIN_VOLUME })),
  ]
  return rows.sort((a, b) => {
    if (a.ranked !== b.ranked) return a.ranked ? -1 : 1
    return a.ranked ? (b.rate ?? 0) - (a.rate ?? 0) || a.name.localeCompare(b.name) : b.opens - a.opens || a.name.localeCompare(b.name)
  })
}
