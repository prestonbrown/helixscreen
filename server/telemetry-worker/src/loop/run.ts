// SPDX-License-Identifier: GPL-3.0-or-later
// One run of the feedback loop. Daily: email the alert findings not sent recently.
// Weekly: snapshot the week that just closed and email the summary. Sync: file the
// stored weekly report's findings as GitHub issues, in an invocation of its own.
// A dry run reads everything and returns what it would send, but sends, files and
// writes nothing.

import type { EmailMessage } from '../../../shared/email'
import type { HealthPayload } from '../health'
import { releasesToCheck, type ReleaseComparison } from '../release_sample'
import { alertEmail, issuesEmail, weeklyEmail } from './email'
import { findingsFromHealth, versionsNamed, type Finding, type ReleasedVersions, type UpdateFailureGroup } from './findings'
import { syncIssues, type IssueOutcome } from './issues'
import type { IssueTracker, Mailer, ObjectStore } from './types'
import { reportKey, type WeeklyReport } from './report'
import { runRelease, type ReleaseRunResult, type ReleaseSource } from './release_run'
import { alertDue, loadState, saveState, type LoopState } from './state'
import { isoWeek, previousIsoWeek } from './week'
import type { UsageDigest } from '../usage'
import type { FrictionDigest } from '../friction'
import { loadDailyInputs, saveDailyInputs, type DailyInputs } from './daily_inputs'
import { fingerprint } from './fingerprint'
import type { StuckDeletions } from '../deletions'

export interface LoopDeps {
  health(): Promise<HealthPayload>
  updateGroups(): Promise<UpdateFailureGroup[]>
  /**
   * The versions with a release tag; findings on any other version are reported but never
   * alert or file. `seen` names the versions the run's data reports. Null when GitHub is not
   * configured, and then every version counts.
   */
  releasedVersions: ((seen: readonly string[]) => Promise<ReleasedVersions>) | null
  /**
   * The release index and comparisons against it. Absent or null in a setup without one; the
   * daily and weekly runs then have no release findings, and the release run does nothing.
   */
  releases?: ReleaseSource | null
  /** The weekly usage digest. Absent or null in a setup without one; the weekly report then has none. */
  usage?: (() => Promise<UsageDigest>) | null
  /**
   * The weekly friction digest. Absent or null in a setup without one. Read only when the daily
   * run's inputs were there to reuse: a weekly run that reads them itself has no subrequests left.
   */
  friction?: (() => Promise<FrictionDigest>) | null
  /** Deletion requests that have waited too long; only the daily run reads it. */
  stuckDeletions?: (() => Promise<StuckDeletions>) | null
  /** Null when the GitHub App is not configured. */
  tracker: IssueTracker | null
  /** Null when email is not configured. */
  mailer: Mailer | null
  store: ObjectStore
  now: Date
  dashboardUrl: string
}

export interface LoopResult {
  mode: 'daily' | 'weekly' | 'sync'
  week?: string
  findings: Finding[]
  /** Fingerprints whose alert was emailed and recorded by this run. */
  alertsSent: string[]
  issues: IssueOutcome[]
  /** The email this run built. It went out unless the run was dry or reused, or `skipped` names the email step. */
  email?: EmailMessage
  /** True when the week's report (weekly) or its issue sync (sync) was already stored and was returned unchanged. */
  reused?: boolean
  /** Steps that did not happen, with the reason. */
  skipped: string[]
}

const NOT_CONFIGURED = 'email: not configured'
const GITHUB_NOT_CONFIGURED = 'github: not configured'
const GITHUB_REASON = 'GitHub is not configured'
/** What a weekly report says about issues until the issue sync has run. */
export const ISSUES_PENDING = 'the issue sync runs at 14:30 UTC and emails what it filed'

const message = (err: unknown): string => (err instanceof Error ? err.message : String(err))

function warn(what: string, err: unknown): void {
  console.warn(`[loop] ${new Date().toISOString()} ${what}: ${message(err)}`)
}

/** The released versions, or null (every version counts) with the reason in `skipped` when they could not be read. */
async function releasedOf(deps: LoopDeps, skipped: string[], seen: readonly string[]): Promise<{ released: ReleasedVersions; ok: boolean }> {
  if (!deps.releasedVersions) return { released: null, ok: false }
  try {
    return { released: await deps.releasedVersions(seen), ok: true }
  } catch (err) {
    warn('release tags failed', err)
    skipped.push(`releases: ${message(err)}; findings count every version`)
    return { released: null, ok: false }
  }
}

/** The release comparisons, or none with the reason in `skipped` when they could not be read. */
async function comparisonsOf(deps: LoopDeps, skipped: string[]): Promise<{ comparisons: ReleaseComparison[]; ok: boolean }> {
  const source = deps.releases
  if (!source) return { comparisons: [], ok: true }
  try {
    const index = await source.index()
    if (!index) return { comparisons: [], ok: true }
    const out = await Promise.all(releasesToCheck(index).map((r) => source.compare(r)))
    return { comparisons: out.filter((c): c is ReleaseComparison => c !== null), ok: true }
  } catch (err) {
    warn('release comparisons failed', err)
    skipped.push(`release comparisons: ${message(err)}`)
    return { comparisons: [], ok: false }
  }
}

interface Inputs {
  health: HealthPayload
  groups: UpdateFailureGroup[]
  released: ReleasedVersions
  comparisons: ReleaseComparison[]
}

/**
 * What a run judges: the Health payload, update failure groups, release tags and release
 * comparisons. Parts the daily run stored for today come from `cached`; the rest are read.
 * Returns the parts read without error, for the daily run to store.
 */
async function readInputs(deps: LoopDeps, skipped: string[], cached: DailyInputs | null): Promise<{ inputs: Inputs; fresh: DailyInputs }> {
  const today = deps.now.toISOString().slice(0, 10)
  const [health, groups, compared] = await Promise.all([
    cached ? cached.health : deps.health(),
    cached ? cached.update_groups : deps.updateGroups(),
    cached?.comparisons ? { comparisons: cached.comparisons, ok: true } : comparisonsOf(deps, skipped),
  ])
  const tags = cached?.released
    ? { released: new Set(cached.released), ok: true }
    : await releasedOf(deps, skipped, versionsNamed(health, groups, compared.comparisons))
  return {
    inputs: { health, groups, released: tags.released, comparisons: compared.comparisons },
    fresh: {
      date: today,
      health,
      update_groups: groups,
      ...(tags.ok && tags.released ? { released: [...tags.released] } : {}),
      ...(compared.ok ? { comparisons: compared.comparisons } : {}),
    },
  }
}

/** The usage digest, or none with the reason in `skipped` when it could not be read. */
async function usageOf(deps: LoopDeps, skipped: string[]): Promise<UsageDigest | undefined> {
  if (!deps.usage) return undefined
  try {
    return await deps.usage()
  } catch (err) {
    warn('usage digest failed', err)
    skipped.push(`usage: ${message(err)}`)
    return undefined
  }
}

/** True when `cached` holds every input the run reads, so reading them costs no subrequests. */
function allCached(deps: LoopDeps, cached: DailyInputs | null): boolean {
  return cached !== null && (!deps.releasedVersions || !!cached.released) && (!deps.releases || !!cached.comparisons)
}

/** An alert finding when deletion requests are waiting on the job, or none. */
async function stuckFindings(deps: LoopDeps, skipped: string[]): Promise<Finding[]> {
  if (!deps.stuckDeletions) return []
  try {
    const { count, oldestDays } = await deps.stuckDeletions()
    if (count === 0) return []
    return [
      {
        kind: 'deletion_stuck',
        fingerprint: fingerprint('deletion_stuck', []),
        actions: ['alert', 'report'],
        title: 'Telemetry deletion requests are not being completed',
        summary: { waiting: count, oldest_days: oldestDays },
        dashboardPath: '/',
      },
    ]
  } catch (err) {
    warn('deletion requests not read', err)
    skipped.push(`deletions: ${message(err)}`)
    return []
  }
}

/** Why a weekly run that read the daily inputs itself leaves the friction digest out. */
export const FRICTION_SKIPPED = 'left out: the inputs stored earlier today were missing, so this run read them itself and had no subrequests to spare'

/** The friction digest, or none with the reason in `skipped`; read only when `reusedInputs`. */
async function frictionOf(deps: LoopDeps, skipped: string[], reusedInputs: boolean): Promise<{ friction?: FrictionDigest; friction_skipped?: string }> {
  if (!deps.friction) return {}
  if (!reusedInputs) {
    skipped.push(`friction: ${FRICTION_SKIPPED}`)
    return { friction_skipped: FRICTION_SKIPPED }
  }
  try {
    return { friction: await deps.friction() }
  } catch (err) {
    warn('friction digest failed', err)
    skipped.push(`friction: ${message(err)}`)
    return { friction_skipped: `not read: ${message(err)}` }
  }
}

/** Sends the email, or says in `skipped` why it was not sent. True only when it was sent. */
async function deliver(mailer: Mailer | null, email: EmailMessage, skipped: string[]): Promise<boolean> {
  if (!mailer) {
    skipped.push(NOT_CONFIGURED)
    return false
  }
  try {
    await mailer.send(email)
    return true
  } catch (err) {
    warn('email failed', err)
    skipped.push(`email: ${message(err)}`)
    return false
  }
}

/** Saves the state, or logs the failure and lists it in `skipped`. True only when saved. */
async function persist(store: ObjectStore, state: LoopState, skipped: string[]): Promise<boolean> {
  try {
    await saveState(store, state)
    return true
  } catch (err) {
    warn('state save failed', err)
    skipped.push(`state: ${message(err)}`)
    return false
  }
}

async function runDaily(deps: LoopDeps, dryRun: boolean): Promise<LoopResult> {
  const today = deps.now.toISOString().slice(0, 10)
  const state = await loadState(deps.store)
  const skipped: string[] = []
  const { inputs, fresh } = await readInputs(deps, skipped, null)
  const findings = [
    ...(await stuckFindings(deps, skipped)),
    ...findingsFromHealth(inputs.health, inputs.groups, isoWeek(deps.now), inputs.released, inputs.comparisons),
  ]
  const result: LoopResult = { mode: 'daily', findings, alertsSent: [], issues: [], skipped }
  if (!dryRun) {
    try {
      await saveDailyInputs(deps.store, fresh)
    } catch (err) {
      warn('daily inputs save failed', err)
      skipped.push(`daily inputs: ${message(err)}`)
    }
  }

  const due = findings.filter((f) => f.actions.includes('alert') && alertDue(state, f.fingerprint, today))
  if (!due.length) return result
  result.email = alertEmail(due, deps.dashboardUrl, today)
  if (dryRun) return result

  // An alert is recorded only once its email went out, so a failed send retries tomorrow.
  if (!(await deliver(deps.mailer, result.email, result.skipped))) return result
  for (const f of due) state.alerts[f.fingerprint] = today
  if (await persist(deps.store, state, result.skipped)) result.alertsSent = due.map((f) => f.fingerprint)
  return result
}

async function runWeekly(deps: LoopDeps, dryRun: boolean): Promise<LoopResult> {
  const week = previousIsoWeek(deps.now)
  const key = reportKey(week)

  // A stored report is never rewritten; a re-run returns it as stored.
  const stored = await deps.store.get(key)
  if (stored !== null) {
    const report = JSON.parse(stored) as WeeklyReport
    return {
      mode: 'weekly',
      week,
      findings: report.findings,
      alertsSent: [],
      issues: report.issues,
      email: weeklyEmail(report, deps.dashboardUrl),
      reused: true,
      skipped: [],
    }
  }

  const skipped: string[] = []
  const cached = await loadDailyInputs(deps.store, deps.now.toISOString().slice(0, 10))
  const { inputs } = await readInputs(deps, skipped, cached)
  const { health, comparisons: releases } = inputs
  const findings = findingsFromHealth(health, inputs.groups, week, inputs.released, releases)
  const usage = await usageOf(deps, skipped)
  const friction = await frictionOf(deps, skipped, allCached(deps, cached))
  const report: WeeklyReport = {
    week,
    generated_at: deps.now.toISOString(),
    health,
    findings,
    issues: [],
    issues_not_synced: deps.tracker ? ISSUES_PENDING : GITHUB_REASON,
    releases,
    usage,
    ...friction,
  }
  if (!deps.tracker) skipped.push(GITHUB_NOT_CONFIGURED)

  const email = weeklyEmail(report, deps.dashboardUrl)
  const result: LoopResult = { mode: 'weekly', week, findings, alertsSent: [], issues: [], email, skipped }
  if (dryRun) return result

  await deps.store.put(key, JSON.stringify(report))
  await deliver(deps.mailer, email, skipped)
  return result
}

/** Why a sync run filed nothing: the weekly run stored no report for the week. */
export const NO_REPORT = 'no weekly report is stored for the week, so there is nothing to file'

/**
 * Files the stored weekly report's findings and writes the outcomes back into it. It reads
 * the report the weekly run stored and never Health, so its subrequests go to GitHub.
 */
async function runSync(deps: LoopDeps, dryRun: boolean): Promise<LoopResult> {
  const week = previousIsoWeek(deps.now)
  const key = reportKey(week)
  const skipped: string[] = []
  const stored = await deps.store.get(key)
  if (stored === null) {
    console.log(`[loop] ${new Date().toISOString()} sync ${week}: ${NO_REPORT}`)
    skipped.push(`sync: ${NO_REPORT}`)
    return { mode: 'sync', week, findings: [], alertsSent: [], issues: [], skipped }
  }
  const report = JSON.parse(stored) as WeeklyReport
  const result: LoopResult = { mode: 'sync', week, findings: report.findings, alertsSent: [], issues: report.issues, skipped }
  // A synced report is never synced again, so a re-run comments nowhere twice. A report with
  // neither field was synced by a weekly run that filed issues itself.
  if (report.issues_synced_at || report.issues_not_synced === undefined) return { ...result, reused: true }
  if (!deps.tracker) {
    skipped.push(GITHUB_NOT_CONFIGURED)
    return result
  }

  const state = await loadState(deps.store)
  const issues = await syncIssues(report.findings, deps.tracker, state, week, deps.dashboardUrl, dryRun)
  const titles = new Map(report.findings.map((f) => [f.fingerprint, f.title]))
  for (const o of issues) if (o.error) skipped.push(`github: ${titles.get(o.fingerprint)}: ${o.error}`)
  const synced: WeeklyReport = { ...report, issues, issues_synced_at: deps.now.toISOString() }
  delete synced.issues_not_synced
  result.issues = issues
  if (issues.some((o) => o.action !== 'unchanged')) result.email = issuesEmail(synced, deps.dashboardUrl)
  if (dryRun) return result

  try {
    await deps.store.put(key, JSON.stringify(synced))
  } catch (err) {
    // Issues were already filed or commented on; keep that record so a re-run does not comment twice.
    await persist(deps.store, state, skipped)
    throw err
  }
  await persist(deps.store, state, skipped)
  if (result.email) await deliver(deps.mailer, result.email, skipped)
  return result
}

export type LoopMode = 'daily' | 'weekly' | 'sync' | 'release'

export async function runLoop(mode: 'daily' | 'weekly' | 'sync', deps: LoopDeps, dryRun: boolean): Promise<LoopResult>
export async function runLoop(mode: 'release', deps: LoopDeps, dryRun: boolean): Promise<ReleaseRunResult>
export async function runLoop(mode: LoopMode, deps: LoopDeps, dryRun: boolean): Promise<LoopResult | ReleaseRunResult>
export async function runLoop(mode: LoopMode, deps: LoopDeps, dryRun: boolean): Promise<LoopResult | ReleaseRunResult> {
  if (mode === 'release') return runRelease({ ...deps, releases: deps.releases ?? null }, dryRun)
  if (mode === 'sync') return runSync(deps, dryRun)
  return mode === 'daily' ? runDaily(deps, dryRun) : runWeekly(deps, dryRun)
}
