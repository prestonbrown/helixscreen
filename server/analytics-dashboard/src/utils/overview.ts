// SPDX-License-Identifier: GPL-3.0-or-later
// The Overview page's headline figures, each derived from a payload another page already loads.

import type { Finding } from '../../../telemetry-worker/src/loop/findings'
import type { WeeklyReport } from '../../../telemetry-worker/src/loop/report'

type Growth = { date: string; total: number }[]
type Basis = { basis: 'first_ever'; since: string } | { basis: 'window' }

/**
 * Devices new to the fleet over the growth series: its last total less its first. Null when the
 * series counts devices new to the window, where every device is new on the window's first day.
 */
export function newDevices(growth: Growth, basis: Basis | undefined): number | null {
  if (basis?.basis !== 'first_ever' || growth.length === 0) return null
  return growth[growth.length - 1].total - growth[0].total
}

/** The stored week's findings that raised an alert or filed an issue: alerts first, then by devices. */
export function needsAttention(report: WeeklyReport | null): Finding[] {
  if (!report) return []
  const devices = (f: Finding) => Number(f.summary.devices ?? 0)
  const rank = (f: Finding) => (f.actions.includes('alert') ? 0 : 1)
  return report.findings
    .filter((f) => f.actions.includes('alert') || f.actions.includes('issue'))
    .sort((a, b) => rank(a) - rank(b) || devices(b) - devices(a))
}
