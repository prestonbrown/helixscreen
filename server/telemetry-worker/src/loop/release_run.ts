// SPDX-License-Identifier: GPL-3.0-or-later
// The release run, daily at 14:00 UTC. For the newest stable and the newest prerelease after it,
// it freezes each comparison with the previous stable as the release reaches 1, 3, 7 and 14 days
// (release_snapshot.ts), and emails how a stable release looks at 24 h and every release at 72 h.
// A dry run reads stored snapshots and computes missing ones, but writes and sends nothing.

import type { EmailMessage } from '../../../shared/email'
import type { IndexedRelease, ReleaseIndex } from '../release_index'
import type { ReleaseComparison } from '../release_sample'
import { releasesToCheck } from '../release_sample'
import { SNAPSHOT_AGES, snapshotKey, type ReleaseSnapshot } from '../release_snapshot'
import { releaseEmail } from './email'
import { loadState, saveState } from './state'
import { RELEASE_COMPARE_MIN_DEVICES, RELEASE_MAIL_GRACE_DAYS, RELEASE_RUN_MAX_COMPARISONS } from './thresholds'
import type { Mailer, ObjectStore } from './types'

const DAY_MS = 86_400_000

/** Where the release run reads releases and computes comparisons. */
export interface ReleaseSource {
  index(): Promise<ReleaseIndex | null>
  /** `release` against the stable before it at `ageDays` (default: as old as it is); null when there is nothing to compare. */
  compare(release: IndexedRelease, ageDays?: number): Promise<ReleaseComparison | null>
}

export interface ReleaseRunDeps {
  releases: ReleaseSource | null
  mailer: Mailer | null
  store: ObjectStore
  now: Date
  dashboardUrl: string
}

export interface ReleaseRunResult {
  mode: 'release'
  /** Snapshot keys written by this run. */
  snapshots: string[]
  /** The release emails this run built; each went out unless the run was dry or `skipped` names it. */
  emails: EmailMessage[]
  /** Release emails settled without sending, with the reason. */
  notSent: string[]
  /** Steps that did not happen, with the reason. */
  skipped: string[]
}

/** The ages a release is emailed at: a stable at 1 and 3 days, a prerelease only at 3. */
export function mailAges(release: IndexedRelease): number[] {
  return release.prerelease ? [3] : [1, 3]
}

export const mailKey = (age: number): string => `${age}d`

/** Why the email for `snap` at `age` is not sent, or null to send it. */
export function mailWithheld(release: IndexedRelease, age: number, snap: ReleaseSnapshot): string | null {
  if (release.prerelease && snap.a.session_devices < RELEASE_COMPARE_MIN_DEVICES) {
    return `fewer than ${RELEASE_COMPARE_MIN_DEVICES} devices run it`
  }
  // At 72 h a release that is still too early to call is emailed anyway, so silence never reads as fine.
  if (age < 3 && snap.verdict.verdict === 'too_early') return 'too early to call; the 72 h email follows'
  return null
}

const message = (err: unknown): string => (err instanceof Error ? err.message : String(err))
const log = (what: string): void => console.warn(`[release] ${new Date().toISOString()} ${what}`)

export async function runRelease(deps: ReleaseRunDeps, dryRun: boolean): Promise<ReleaseRunResult> {
  const result: ReleaseRunResult = { mode: 'release', snapshots: [], emails: [], notSent: [], skipped: [] }
  const index = deps.releases ? await deps.releases.index() : null
  if (!deps.releases || !index) {
    result.skipped.push('releases: no release index')
    return result
  }
  const source = deps.releases
  const today = deps.now.toISOString().slice(0, 10)
  const state = await loadState(deps.store)
  let comparisonsLeft = RELEASE_RUN_MAX_COMPARISONS
  let settled = false

  const snapshotOf = async (release: IndexedRelease, age: number): Promise<ReleaseSnapshot | null> => {
    const key = snapshotKey(release.version, age)
    const stored = await deps.store.get(key)
    if (stored !== null) return JSON.parse(stored) as ReleaseSnapshot
    if (comparisonsLeft === 0) {
      result.skipped.push(`snapshot ${key}: this run's comparisons are spent; the next run takes it`)
      return null
    }
    comparisonsLeft--
    const c = await source.compare(release, age)
    if (!c || c.age_days !== age) return null
    const snap: ReleaseSnapshot = { ...c, generated_at: deps.now.toISOString() }
    if (!dryRun) {
      await deps.store.put(key, JSON.stringify(snap))
      result.snapshots.push(key)
    }
    return snap
  }

  // Youngest first: when comparisons run short, the release that is about to be emailed goes first.
  const releases = releasesToCheck(index).sort((x, y) => Date.parse(y.published_at) - Date.parse(x.published_at))
  for (const release of releases) {
    const had = Math.floor((deps.now.getTime() - Date.parse(release.published_at)) / DAY_MS)
    for (const age of SNAPSHOT_AGES) {
      if (had < age) break
      let snap: ReleaseSnapshot | null
      try {
        snap = await snapshotOf(release, age)
      } catch (err) {
        log(`snapshot ${release.version} at ${age} d failed: ${message(err)}`)
        result.skipped.push(`snapshot ${snapshotKey(release.version, age)}: ${message(err)}`)
        continue
      }
      const key = mailKey(age)
      if (!snap || !mailAges(release).includes(age) || state.releaseMails[release.version]?.[key]) continue
      if (had > age + RELEASE_MAIL_GRACE_DAYS) continue
      const settle = (): void => {
        state.releaseMails[release.version] = { ...state.releaseMails[release.version], [key]: today }
        settled = true
      }
      const withheld = mailWithheld(release, age, snap)
      if (withheld) {
        result.notSent.push(`${release.version} at ${age * 24} h: ${withheld}`)
        if (!dryRun) settle()
        continue
      }
      const email = releaseEmail(snap, deps.dashboardUrl)
      result.emails.push(email)
      if (dryRun) continue
      if (!deps.mailer) {
        result.skipped.push('email: not configured')
        continue
      }
      try {
        await deps.mailer.send(email)
        settle()
      } catch (err) {
        // Not settled, so the next run sends it while the grace days last.
        log(`email ${release.version} at ${age * 24} h failed: ${message(err)}`)
        result.skipped.push(`email ${release.version} at ${age * 24} h: ${message(err)}`)
      }
    }
  }

  if (settled) {
    try {
      await saveState(deps.store, state)
    } catch (err) {
      log(`state save failed: ${message(err)}`)
      result.skipped.push(`state: ${message(err)}`)
    }
  }
  return result
}
