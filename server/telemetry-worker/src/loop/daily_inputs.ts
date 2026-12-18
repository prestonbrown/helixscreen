// SPDX-License-Identifier: GPL-3.0-or-later
// What the daily run read, kept in R2 for the rest of that UTC day. The Monday weekly run
// reads the same Health payload, update groups, release tags and release comparisons an hour
// later; taking them from here leaves its subrequests for issue sync, the usage digest and the
// email. Each part is stored only when it was read without error, so a part the daily run
// could not read is read again rather than inherited as missing.

import type { HealthPayload } from '../health'
import type { ReleaseComparison } from '../release_sample'
import type { UpdateFailureGroup } from './findings'
import type { ObjectStore } from './types'

export const DAILY_INPUTS_KEY = 'loop/daily_inputs.json'

export interface DailyInputs {
  /** The UTC day the daily run read them; they serve only that day. */
  date: string
  health: HealthPayload
  update_groups: UpdateFailureGroup[]
  /** The tagged versions; absent when GitHub is not configured or the read failed. */
  released?: string[]
  /** Absent when the comparisons could not be read. */
  comparisons?: ReleaseComparison[]
}

/** The inputs the daily run stored for `date`, or null when it stored none for that day. */
export async function loadDailyInputs(store: ObjectStore, date: string): Promise<DailyInputs | null> {
  let raw: string | null
  try {
    raw = await store.get(DAILY_INPUTS_KEY)
  } catch (err) {
    console.warn(`[loop] ${new Date().toISOString()} daily inputs unreadable: ${err instanceof Error ? err.message : String(err)}`)
    return null
  }
  if (raw === null) return null
  try {
    const inputs = JSON.parse(raw) as DailyInputs
    return inputs.date === date && inputs.health ? inputs : null
  } catch {
    console.warn(`[loop] ${new Date().toISOString()} daily inputs are not JSON; reading afresh`)
    return null
  }
}

export async function saveDailyInputs(store: ObjectStore, inputs: DailyInputs): Promise<void> {
  await store.put(DAILY_INPUTS_KEY, JSON.stringify(inputs))
}
