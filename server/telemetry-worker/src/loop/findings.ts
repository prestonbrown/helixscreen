// SPDX-License-Identifier: GPL-3.0-or-later
// Turns the Health payload and the update-failure groups into findings: what is worth
// an alert, a GitHub issue, or only a line in the weekly report. Pure; the caller
// supplies the ISO week that scopes the findings that repeat weekly.

import type { HealthPayload } from '../health'
import type { ReleaseComparison } from '../release_sample'
import { METRIC_NAMES } from '../release_verdict'
import { fisherGreater } from '../stats'
import { fingerprint, type FindingKind } from './fingerprint'
import {
  CLUSTER_ALERT_DEVICES,
  CLUSTER_ISSUE_DEVICES,
  ERROR_ISSUE_DEVICES,
  RELEASE_COMPARE_ALPHA,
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

/** Every version the findings ask isReleased about: crash clusters, update failures and release comparisons. */
export function versionsNamed(health: HealthPayload, groups: UpdateFailureGroup[], comparisons: readonly { version: string }[]): string[] {
  const all = [...health.crash_clusters.map((c) => c.version), ...groups.flatMap((g) => [g.from, g.to]), ...comparisons.map((c) => c.version)]
  return [...new Set(all.filter((v) => !namesNoVersion(v)))]
}

const NOT_A_RELEASE = ' (not a release)'
const noTag = (version: string): string => `no v${version} tag`

/** A finding plus the device count it is ordered by. */
interface Ranked {
  finding: Finding
  devices: number
}

const query = (params: Record<string, string>): string => {
  const q = new URLSearchParams(params).toString()
  return q ? `?${q}` : ''
}

function actionsFor(alert: boolean, issue: boolean): Action[] {
  return [...(alert ? (['alert'] as const) : []), ...(issue ? (['issue'] as const) : []), 'report']
}

type CrashRow = HealthPayload['crash_clusters'][number]

/**
 * Whether a crash seen on other versions this week is worse on `version`: its share of
 * `version`'s devices against its pooled share of the other versions' devices, by Fisher's
 * test. Versions without a device count in the payload cannot be pooled; with none left, a
 * carried-over crash is never worse.
 */
function worseThanElsewhere(health: HealthPayload, version: string, devices: number, others: CrashRow[]): boolean {
  const devicesOf = new Map(health.releases.map((r) => [r.version, r.cur.devices]))
  const own = devicesOf.get(version) ?? 0
  let elsewhere = 0
  let pool = 0
  for (const v of new Set(others.map((c) => c.version))) {
    const n = devicesOf.get(v)
    if (!n) continue
    pool += n
    elsewhere += others.filter((c) => c.version === v).reduce((s, c) => s + c.devices, 0)
  }
  if (own === 0 || pool === 0) return false
  return fisherGreater(devices, own, elsewhere, pool) < RELEASE_COMPARE_ALPHA
}

/**
 * One finding per (signal, fault, version, frame); a crash without a frame keys on the first
 * three alone. The payload splits a cluster by board, and a device reports one board, so the
 * per-board device counts are disjoint and sum exactly. A frame is an offset into one
 * version's binary, so a crash is matched across versions by signal and fault only. A crash new to the week alerts at CLUSTER_ALERT_DEVICES. A crash other versions
 * also show this week is carried over: a new release inherits it with a first week of zero,
 * so it alerts and files only when its device share is significantly higher than elsewhere.
 */
function crashFindings(health: HealthPayload, released: ReleasedVersions): Ranked[] {
  const groups = new Map<string, CrashRow[]>()
  for (const c of health.crash_clusters) {
    const fp = fingerprint('crash_cluster', [c.signal, c.fault_code, c.version, ...(c.frame ? [c.frame] : [])])
    groups.set(fp, [...(groups.get(fp) ?? []), c])
  }
  return [...groups].map(([fp, rows]) => {
    const { signal, fault_code, version, frame } = rows[0]
    const sum = (pick: (c: CrashRow) => number): number => rows.reduce((n, c) => n + pick(c), 0)
    const devices = sum((c) => c.devices)
    const prev = sum((c) => c.prev)
    const boards = [...new Set(rows.map((c) => c.board))].sort()
    const ours = isReleased(released, version)
    const others = health.crash_clusters.filter((c) => c.signal === signal && c.fault_code === fault_code && c.version !== version)
    const carried = others.length > 0
    const stands = !carried || worseThanElsewhere(health, version, devices, others)
    return {
      devices,
      finding: {
        kind: 'crash_cluster',
        fingerprint: fp,
        actions: ours && stands ? actionsFor(devices >= CLUSTER_ALERT_DEVICES && prev === 0, devices >= CLUSTER_ISSUE_DEVICES) : ['report'],
        title: `Crash ${signal} ${fault_code}${frame ? ` at ${frame}` : ''} in ${version}${ours ? '' : NOT_A_RELEASE}`,
        summary: {
          signal,
          fault_code,
          ...(frame ? { frame } : {}),
          version,
          boards: boards.join(', '),
          crashes: sum((c) => c.cur),
          previous_crashes: prev,
          devices,
          ...(carried ? { also_on: [...new Set(others.map((c) => c.version))].sort().join(', ') } : {}),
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

/**
 * One finding per metric a release does worse on than the stable before it, read at the same
 * age (release_sample.ts). A worse crash or hang metric alerts; any other is reported. The
 * fingerprint names the version and metric, so a regression alerts once, not every day it lasts.
 */
function releaseFindings(comparisons: ReleaseComparison[], released: ReleasedVersions): Ranked[] {
  return comparisons.flatMap((c) => {
    const ours = isReleased(released, c.version)
    return c.verdict.metrics
      .filter((m) => m.call === 'worse')
      .map((m): Ranked => ({
        devices: c.a.session_devices,
        finding: {
          kind: 'release_regression',
          fingerprint: fingerprint('release_regression', [c.version, m.metric]),
          actions: ours ? actionsFor(m.severity === 'regression', false) : ['report'],
          title: `${METRIC_NAMES[m.metric]} of ${c.version} is worse than ${c.baseline}${ours ? '' : NOT_A_RELEASE}`,
          summary: {
            version: c.version,
            baseline: c.baseline,
            age_days: c.age_days,
            metric: METRIC_NAMES[m.metric],
            value: m.a ?? 'n/a',
            baseline_value: m.b ?? 'n/a',
            ...(m.p !== undefined ? { p: Number(m.p.toPrecision(2)) } : {}),
            devices: c.a.session_devices,
            baseline_devices: c.b.session_devices,
            ...(ours ? {} : { release: noTag(c.version) }),
          },
          dashboardPath: `/releases${query({ compare: `${c.version},${c.baseline}`, age: `${c.age_days}d` })}`,
        },
      }))
  })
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
  comparisons: ReleaseComparison[] = [],
): Finding[] {
  return [
    ...crashFindings(health, released),
    ...errorFindings(health),
    ...updateFindings(updateGroups, released),
    ...releaseFindings(comparisons, released),
    ...dataHealthFindings(health, week),
  ]
    .sort((a, b) => rank(a.finding) - rank(b.finding) || b.devices - a.devices)
    .map((r) => r.finding)
}
