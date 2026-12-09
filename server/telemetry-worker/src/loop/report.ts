// SPDX-License-Identifier: GPL-3.0-or-later
// The weekly report snapshot stored in R2 and served to the dashboard. Types only,
// plus the storage key, so the dashboard can import it without Worker runtime types.

import type { HealthPayload } from '../health'
import type { ReleaseComparison } from '../release_sample'
import type { UsageDigest } from '../usage'
import type { FrictionDigest } from '../friction'
import type { Finding } from './findings'
import type { IssueOutcome } from './issues'

export interface WeeklyReport {
  /** The ISO week the report covers, e.g. 2026-W42. */
  week: string
  generated_at: string
  health: HealthPayload
  findings: Finding[]
  issues: IssueOutcome[]
  /** Why issues were not synced this week, or that the issue sync has yet to run; absent once it has. */
  issues_not_synced?: string
  /** When the issue sync filed this report's findings; absent until it has. */
  issues_synced_at?: string
  /** The newest releases against the stable before each, at the same age, as the run read them. */
  releases?: ReleaseComparison[]
  /** Where time went and what was used over the days before the run; absent when it could not be read. */
  usage?: UsageDigest
  /** Where people hit friction over the same days; absent when not read, and then `friction_skipped` says why. */
  friction?: FrictionDigest
  friction_skipped?: string
}

export const REPORT_PREFIX = 'reports/'

export const reportKey = (week: string): string => `${REPORT_PREFIX}${week}.json`

/** A week key as `reportKey` writes it, e.g. 2026-W42. */
export const WEEK_PATTERN = /^\d{4}-W\d{2}$/

/** The weeks held in a listing of REPORT_PREFIX, newest first; keys that are not reports are ignored. */
export function reportWeeks(keys: string[]): string[] {
  return keys
    .filter((k) => k.startsWith(REPORT_PREFIX) && k.endsWith('.json'))
    .map((k) => k.slice(REPORT_PREFIX.length, -'.json'.length))
    .filter((w) => WEEK_PATTERN.test(w))
    .sort()
    .reverse()
}
