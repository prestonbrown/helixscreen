// SPDX-License-Identifier: GPL-3.0-or-later
// Turns the Health payload and the update-failure groups into findings: what is worth
// an alert, a GitHub issue, or only a line in the weekly report. Pure; the caller
// supplies the ISO week that scopes the findings that repeat weekly.

import type { HealthPayload } from '../health'
import { fingerprint, type FindingKind } from './fingerprint'
import {
  CLUSTER_ALERT_DEVICES,
  CLUSTER_ISSUE_DEVICES,
  ERROR_ISSUE_DEVICES,
  RELEASE_REGRESSION_CRASH_FREE_DROP,
  RELEASE_REGRESSION_MIN_DEVICES,
  UPDATE_FAILURE_ISSUE_DEVICES,
} from './thresholds'

export type Action = 'alert' | 'issue' | 'report'

export interface Finding {
  kind: FindingKind
  fingerprint: string
  /** Every finding carries 'report'. */
  actions: Action[]
  /** Issue title and alert line; carries no device ids. */
  title: string
  /** The counts the email and the issue body show. */
  summary: Record<string, string | number>
  /** Dashboard route with the query that narrows it to this finding. */
  dashboardPath: string
}

export interface UpdateFailureGroup {
  platform: string
  reason: string
  /** The version the device was running. */
  from: string
  /** The version it tried to move to; "" or "unknown" when the failure came before one was chosen. */
  to: string
  failures: number
  devices: number
}

/**
 * The versions with a release tag, or null when they are unknown and every version
 * counts. A build of any other version (a fork's, or a local one) is still reported,
 * but never alerts or files an issue.
 */
export type ReleasedVersions = ReadonlySet<string> | null

const isReleased = (released: ReleasedVersions, version: string): boolean => released === null || released.has(version)

/** A version field that names no version: the client sends "" (or "unknown") when it has none to report. */
const namesNoVersion = (version: string): boolean => version === '' || version === 'unknown'

const NOT_A_RELEASE = ' (not a release)'
const noTag = (version: string): string => `no v${version} tag`

/** A finding plus the device count it is ordered by. */
interface Ranked {
  finding: Finding
  devices: number
}

/** Crash-free rates are fractions; compare at a precision where 0.97 - 0.95 equals 0.02. */
const RATE_SCALE = 1e6

const query = (params: Record<string, string>): string => {
  const q = new URLSearchParams(params).toString()
  return q ? `?${q}` : ''
}

function actionsFor(alert: boolean, issue: boolean): Action[] {
  return [...(alert ? (['alert'] as const) : []), ...(issue ? (['issue'] as const) : []), 'report']
}

type CrashRow = HealthPayload['crash_clusters'][number]

/**
 * One finding per (signal, fault, version). The payload splits a cluster by board, and
 * a device reports one board, so the per-board device counts are disjoint and sum
 * exactly. The aggregate is new only when no board saw it last week.
 */
function crashFindings(health: HealthPayload, released: ReleasedVersions): Ranked[] {
  const groups = new Map<string, CrashRow[]>()
  for (const c of health.crash_clusters) {
    const fp = fingerprint('crash_cluster', [c.signal, c.fault_code, c.version])
    groups.set(fp, [...(groups.get(fp) ?? []), c])
  }
  return [...groups].map(([fp, rows]) => {
    const { signal, fault_code, version } = rows[0]
    const sum = (pick: (c: CrashRow) => number): number => rows.reduce((n, c) => n + pick(c), 0)
    const devices = sum((c) => c.devices)
    const prev = sum((c) => c.prev)
    const boards = [...new Set(rows.map((c) => c.board))].sort()
    const ours = isReleased(released, version)
    return {
      devices,
      finding: {
        kind: 'crash_cluster',
        fingerprint: fp,
        actions: ours ? actionsFor(devices >= CLUSTER_ALERT_DEVICES && prev === 0, devices >= CLUSTER_ISSUE_DEVICES) : ['report'],
        title: `Crash ${signal} ${fault_code} in ${version}${ours ? '' : NOT_A_RELEASE}`,
        summary: {
          signal,
          fault_code,
          version,
          boards: boards.join(', '),
          crashes: sum((c) => c.cur),
          previous_crashes: prev,
          devices,
          ...(ours ? {} : { release: noTag(version) }),
        },
        dashboardPath: `/stability${query({ version, board: boards.join(',') })}`,
      },
    }
  })
}

function errorFindings(health: HealthPayload): Ranked[] {
  return health.errors.map((e) => ({
    devices: e.devices,
    finding: {
      kind: 'error_code',
      fingerprint: fingerprint('error_code', [e.category, e.code]),
      actions: actionsFor(false, e.status !== 'steady' && e.devices >= ERROR_ISSUE_DEVICES),
      title: `Error ${e.category} ${e.code} ${e.status}`,
      summary: {
        category: e.category,
        code: e.code,
        status: e.status,
        count: e.cur,
        previous_count: e.prev,
        devices: e.devices,
        // A hang's count above is the app-blocked share; these are this week's whole.
        ...(e.split
          ? {
              hangs_app_blocked: e.split.app_blocked,
              hangs_host_out_of_memory: e.split.host_memory,
              hangs_app_suspended: e.split.suspended,
              hangs_cause_unknown: e.split.unknown,
            }
          : {}),
      },
      dashboardPath: '/stability',
    },
  }))
}

/**
 * One finding per (platform, reason) over the failures between released versions, and one
 * report-only finding per (platform, reason) over those from or to any other version; a
 * failure with no version on one side is judged by the other. A
 * device counts once per version pair it failed between, so one that failed from two
 * versions in the window counts twice.
 */
function updateFindings(groups: UpdateFailureGroup[], released: ReleasedVersions): Ranked[] {
  interface Sum {
    platform: string
    reason: string
    failures: number
    devices: number
    untagged: Set<string>
  }
  const sums = new Map<string, Sum>()
  for (const g of groups) {
    const untagged = [g.from, g.to].filter((v) => !namesNoVersion(v) && !isReleased(released, v))
    const key = `${g.platform}\u0000${g.reason}\u0000${untagged.length > 0}`
    const sum = sums.get(key) ?? { platform: g.platform, reason: g.reason, failures: 0, devices: 0, untagged: new Set<string>() }
    sum.failures += g.failures
    sum.devices += g.devices
    for (const v of untagged) sum.untagged.add(v)
    sums.set(key, sum)
  }
  return [...sums.values()].map((g) => {
    const ours = g.untagged.size === 0
    return {
      devices: g.devices,
      finding: {
        kind: 'update_failure',
        fingerprint: fingerprint('update_failure', ours ? [g.platform, g.reason] : [g.platform, g.reason, 'unreleased']),
        actions: ours ? actionsFor(false, g.devices >= UPDATE_FAILURE_ISSUE_DEVICES) : ['report'],
        title: `Update failures on ${g.platform}: ${g.reason}${ours ? '' : NOT_A_RELEASE}`,
        summary: {
          platform: g.platform,
          reason: g.reason,
          failures: g.failures,
          devices: g.devices,
          ...(ours ? {} : { release: `untagged: ${[...g.untagged].sort().join(', ')}` }),
        },
        dashboardPath: `/releases${query({ platform: g.platform })}`,
      },
    }
  })
}

function releaseFindings(health: HealthPayload, week: string, released: ReleasedVersions): Ranked[] {
  const out: Ranked[] = []
  for (const r of health.releases) {
    const cur = r.cur.crash_free
    const prev = r.prev.crash_free
    if (r.cur.devices < RELEASE_REGRESSION_MIN_DEVICES || cur === null || prev === null) continue
    const drop = Math.round((prev - cur) * RATE_SCALE)
    if (drop <= Math.round(RELEASE_REGRESSION_CRASH_FREE_DROP * RATE_SCALE)) continue
    const ours = isReleased(released, r.version)
    out.push({
      devices: r.cur.devices,
      finding: {
        kind: 'release_regression',
        fingerprint: fingerprint('release_regression', [r.version, week]),
        actions: ours ? actionsFor(true, false) : ['report'],
        title: `Crash-free rate of ${r.version} dropped${ours ? '' : NOT_A_RELEASE}`,
        summary: {
          version: r.version,
          crash_free: cur,
          previous_crash_free: prev,
          devices: r.cur.devices,
          ...(ours ? {} : { release: noTag(r.version) }),
        },
        dashboardPath: `/releases${query({ version: r.version })}`,
      },
    })
  }
  return out
}

/** The payload carries no date for a kind's latest day, so the week scopes the alert. */
function dataHealthFindings(health: HealthPayload, week: string): Ranked[] {
  return health.data_health
    .filter((d) => d.low)
    .map((d) => ({
      devices: 0,
      finding: {
        kind: 'data_health',
        fingerprint: fingerprint('data_health', [d.kind, week]),
        actions: actionsFor(true, false),
        title: `Ingest of ${d.kind} is low`,
        summary: { kind: d.kind, latest: d.latest, median: d.median },
        dashboardPath: '/',
      },
    }))
}

const rank = (f: Finding): number => (f.actions.includes('alert') ? 0 : f.actions.includes('issue') ? 1 : 2)

/**
 * Alerts first, then issues, then the rest; within each, more devices first. Error codes
 * are not split by version, so builds of unreleased versions count toward them.
 */
export function findingsFromHealth(
  health: HealthPayload,
  updateGroups: UpdateFailureGroup[],
  week: string,
  released: ReleasedVersions = null,
): Finding[] {
  return [
    ...crashFindings(health, released),
    ...errorFindings(health),
    ...updateFindings(updateGroups, released),
    ...releaseFindings(health, week, released),
    ...dataHealthFindings(health, week),
  ]
    .sort((a, b) => rank(a.finding) - rank(b.finding) || b.devices - a.devices)
    .map((r) => r.finding)
}
