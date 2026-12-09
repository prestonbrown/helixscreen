// SPDX-License-Identifier: GPL-3.0-or-later
// One run of the feedback loop. Daily: email the alert findings not sent recently.
// Weekly: snapshot the week that just closed, sync its issues and email the summary.
// A dry run reads everything and returns what it would send, but sends, files and
// writes nothing.

import type { EmailMessage } from '../../../shared/email'
import type { HealthPayload } from '../health'
import { releasesToCheck, type ReleaseComparison } from '../release_sample'
import { alertEmail, weeklyEmail } from './email'
import { findingsFromHealth, type Finding, type ReleasedVersions, type UpdateFailureGroup } from './findings'
import { syncIssues, type IssueOutcome } from './issues'
import type { IssueTracker, Mailer, ObjectStore } from './types'
import { reportKey, type WeeklyReport } from './report'
import { runRelease, type ReleaseRunResult, type ReleaseSource } from './release_run'
import { alertDue, loadState, saveState, type LoopState } from './state'
import { isoWeek, previousIsoWeek } from './week'
import type { UsageDigest } from '../usage'
import type { FrictionDigest } from '../friction'
import { loadDailyInputs, saveDailyInputs, type DailyInputs } from './daily_inputs'

export interface LoopDeps {
  health(): Promise<HealthPayload>
  updateGroups(): Promise<UpdateFailureGroup[]>
  /**
   * The versions with a release tag; findings on any other version are reported but never
   * alert or file. Null when GitHub is not configured, and then every version counts.
   */
  releasedVersions: (() => Promise<ReleasedVersions>) | null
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
  /** Null when the GitHub App is not configured. */
  tracker: IssueTracker | null
  /** Null when email is not configured. */
  mailer: Mailer | null
  store: ObjectStore
  now: Date
  dashboardUrl: string
}

export interface LoopResult {
  mode: 'daily' | 'weekly'
  week?: string
  findings: Finding[]
  /** Fingerprints whose alert was emailed and recorded by this run. */
  alertsSent: string[]
  issues: IssueOutcome[]
  /** The email this run built. It went out unless the run was dry or reused, or `skipped` names the email step. */
  email?: EmailMessage
  /** True when the week's report was already stored and was returned unchanged. */
  reused?: boolean
  /** Steps that did not happen, with the reason. */
  skipped: string[]
}

const NOT_CONFIGURED = 'email: not configured'
const GITHUB_NOT_CONFIGURED = 'github: not configured'
const GITHUB_REASON = 'GitHub is not configured'

const message = (err: unknown): string => (err instanceof Error ? err.message : String(err))

function warn(what: string, err: unknown): void {
  console.warn(`[loop] ${new Date().toISOString()} ${what}: ${message(err)}`)
}

/** The released versions, or null (every version counts) with the reason in `skipped` when they could not be read. */
async function releasedOf(deps: LoopDeps, skipped: string[]): Promise<{ released: ReleasedVersions; ok: boolean }> {
  if (!deps.releasedVersions) return { released: null, ok: false }
  try {
    return { released: await deps.releasedVersions(), ok: true }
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
  const [health, groups, tags, compared] = await Promise.all([
    cached ? cached.health : deps.health(),
    cached ? cached.update_groups : deps.updateGroups(),
    cached?.released ? { released: new Set(cached.released), ok: true } : releasedOf(deps, skipped),
    cached?.comparisons ? { comparisons: cached.comparisons, ok: true } : comparisonsOf(deps, skipped),
  ])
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
  const findings = findingsFromHealth(inputs.health, inputs.groups, isoWeek(deps.now), inputs.released, inputs.comparisons)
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

  const state = await loadState(deps.store)
  const skipped: string[] = []
  const cached = await loadDailyInputs(deps.store, deps.now.toISOString().slice(0, 10))
  const { inputs } = await readInputs(deps, skipped, cached)
  const { health, comparisons: releases } = inputs
  const findings = findingsFromHealth(health, inputs.groups, week, inputs.released, releases)
  const usage = await usageOf(deps, skipped)
  const friction = await frictionOf(deps, skipped, allCached(deps, cached))
  const report: WeeklyReport = { week, generated_at: deps.now.toISOString(), health, findings, issues: [], releases, usage, ...friction }
  if (deps.tracker) {
    report.issues = await syncIssues(findings, deps.tracker, state, week, deps.dashboardUrl, dryRun)
    const titles = new Map(findings.map((f) => [f.fingerprint, f.title]))
    for (const o of report.issues) if (o.error) skipped.push(`github: ${titles.get(o.fingerprint)}: ${o.error}`)
  } else {
    report.issues_not_synced = GITHUB_REASON
    skipped.push(GITHUB_NOT_CONFIGURED)
  }
  const { issues } = report

  const email = weeklyEmail(report, deps.dashboardUrl)
  const result: LoopResult = { mode: 'weekly', week, findings, alertsSent: [], issues, email, skipped }
  if (dryRun) return result

  try {
    await deps.store.put(key, JSON.stringify(report))
  } catch (err) {
    // Issues were already filed or commented on; keep that record so a re-run does not comment twice.
    await persist(deps.store, state, skipped)
    throw err
  }
  await deliver(deps.mailer, email, skipped)
  await persist(deps.store, state, skipped)
  return result
}

export type LoopMode = 'daily' | 'weekly' | 'release'

export async function runLoop(mode: 'daily' | 'weekly', deps: LoopDeps, dryRun: boolean): Promise<LoopResult>
export async function runLoop(mode: 'release', deps: LoopDeps, dryRun: boolean): Promise<ReleaseRunResult>
export async function runLoop(mode: LoopMode, deps: LoopDeps, dryRun: boolean): Promise<LoopResult | ReleaseRunResult>
export async function runLoop(mode: LoopMode, deps: LoopDeps, dryRun: boolean): Promise<LoopResult | ReleaseRunResult> {
  if (mode === 'release') return runRelease({ ...deps, releases: deps.releases ?? null }, dryRun)
  return mode === 'daily' ? runDaily(deps, dryRun) : runWeekly(deps, dryRun)
}
