// SPDX-License-Identifier: GPL-3.0-or-later
// The Usage page's reading of the usage endpoints: features grouped by area, and reach cells
// that grey out when too few devices could have used the feature to say anything.

import type { FeatureRow, SplitReport } from '../../../telemetry-worker/src/usage'
import { formatRate } from './format'

/** Under this many eligible devices a reach is shown greyed, as noise. */
export const MIN_ELIGIBLE = 10

/** Features in their area groups, keeping the order the worker sent. */
export function groupByArea(features: FeatureRow[]): { area: string; rows: FeatureRow[] }[] {
  const groups: { area: string; rows: FeatureRow[] }[] = []
  for (const f of features) {
    const last = groups[groups.length - 1]
    if (last?.area === f.area) last.rows.push(f)
    else groups.push({ area: f.area, rows: [f] })
  }
  return groups
}

export interface ReachCell {
  text: string
  /** Too few eligible devices to read anything into it. */
  muted: boolean
  /** 0-1 for the cell's shading; 0 when muted. */
  strength: number
}

/** One feature's reach in one split group. */
export function reachCell(split: SplitReport, key: string, group: string): ReachCell {
  const eligible = split.groups.find((g) => g.name === group)?.eligible ?? 0
  const devices = split.devices[key]?.[group] ?? 0
  if (eligible === 0) return { text: '-', muted: true, strength: 0 }
  const reach = devices / eligible
  const muted = eligible < MIN_ELIGIBLE
  return { text: formatRate(reach, 0), muted, strength: muted ? 0 : reach }
}
