// SPDX-License-Identifier: GPL-3.0-or-later
// The weekly summary and the alert email. Pure: each email is built as sections of
// rows once, then rendered to HTML and to plain text, so both bodies carry the same
// facts. Fingerprints never appear; findings are named by their titles.

import { escapeHtml, type EmailMessage } from '../../../shared/email'
import { METRIC_NAMES, verdictLine, type MetricCall, type MetricId } from '../release_verdict'
import type { ReleaseSnapshot } from '../release_snapshot'
import type { Mover } from '../usage'
import type { ReleaseComparison } from '../release_sample'
import { RELEASE_COMPARE_MIN_DEVICES } from './thresholds'
import type { Finding } from './findings'
import { dashboardLink, type IssueOutcome } from './issues'
import type { WeeklyReport } from './report'

interface Link {
  text: string
  href: string
}
type Cell = string | Link

interface Section {
  title: string
  /** Column names; the first column needs none in the text body. */
  head?: string[]
  rows: Cell[][]
  /** Shown instead of an empty table. */
  empty?: string
}

const cellText = (c: Cell): string => (typeof c === 'string' ? c : `${c.text} ${c.href}`)
const cellHtml = (c: Cell): string =>
  typeof c === 'string' ? escapeHtml(c) : `<a href="${escapeHtml(c.href)}">${escapeHtml(c.text)}</a>`

const TD = 'padding: 4px 12px 4px 0; text-align: left; vertical-align: top;'

function sectionHtml(s: Section): string {
  const parts = [`<h3 style="margin: 20px 0 6px;">${escapeHtml(s.title)}</h3>`]
  if (!s.rows.length) {
    parts.push(`<p style="color: #666;">${escapeHtml(s.empty ?? 'None.')}</p>`)
    return parts.join('\n')
  }
  parts.push('<table style="border-collapse: collapse; font-size: 14px;">')
  if (s.head) parts.push(`<tr>${s.head.map((h) => `<th style="${TD}">${escapeHtml(h)}</th>`).join('')}</tr>`)
  for (const row of s.rows) parts.push(`<tr>${row.map((c) => `<td style="${TD}">${cellHtml(c)}</td>`).join('')}</tr>`)
  parts.push('</table>')
  return parts.join('\n')
}

function sectionText(s: Section): string {
  const lines = [s.title, '-'.repeat(s.title.length)]
  if (!s.rows.length) lines.push(s.empty ?? 'None.')
  for (const row of s.rows) {
    // An empty cell would leave its column's name standing alone.
    const cells = row.map((c, i) => (i > 0 && s.head?.[i] && cellText(c) ? `${s.head[i]} ${cellText(c)}` : cellText(c))).filter(Boolean)
    lines.push(`- ${cells.join(', ')}`)
  }
  return lines.join('\n')
}

function render(subject: string, intro: string, sections: Section[], footer: Link): EmailMessage {
  const html = [
    '<div style="font-family: sans-serif; max-width: 760px;">',
    `<h2>${escapeHtml(subject)}</h2>`,
    `<p>${escapeHtml(intro)}</p>`,
    ...sections.map(sectionHtml),
    `<p style="margin-top: 20px;">${escapeHtml(footer.text)}: ${cellHtml({ text: footer.href, href: footer.href })}</p>`,
    '</div>',
  ].join('\n')
  const text = [subject, '', intro, '', ...sections.map((s) => `${sectionText(s)}\n`), `${footer.text}: ${footer.href}`].join('\n')
  return { subject, html, text }
}

function signed(v: number, digits: number): string {
  const s = v.toFixed(digits)
  return Number(s) === 0 ? (0).toFixed(digits) : v > 0 ? `+${s}` : s
}

const pct = (v: number | null): string => (v === null ? 'n/a' : `${(v * 100).toFixed(1)}%`)

/** A rate with its change in percentage points, when both windows have one. */
function rateWithChange(cur: number | null, prev: number | null, formatted = pct(cur)): string {
  return cur === null || prev === null ? formatted : `${formatted} (${signed((cur - prev) * 100, 1)} pt)`
}

function countWithChange(cur: number, prev: number): string {
  return prev > 0 ? `${cur} (${signed(((cur - prev) / prev) * 100, 0)}% week over week)` : `${cur}`
}

/** The week in four lines: fleet size both ways, the newest release's verdict, and how many findings alerted. */
function headlineSection(report: WeeklyReport): Section {
  const { fleet } = report.health
  const cdn = fleet.cdn_sources === null ? 'not available' : `${fleet.cdn_sources}${fleet.cdn_date ? ` (${fleet.cdn_date})` : ''}`
  const newest = report.releases?.[0]
  const alerts = report.findings.filter((f) => f.actions.includes('alert')).length
  return {
    title: 'This week',
    rows: [
      [`Opt-in actives: ${countWithChange(fleet.actives_cur, fleet.actives_prev)}`],
      [`CDN sources: ${cdn}`],
      [newest ? `Newest release: ${newest.version} at day ${newest.age_days} against ${newest.baseline}: ${verdictLine(newest.verdict)}` : 'Newest release: no comparison'],
      [`Findings that alerted: ${alerts}`],
    ],
  }
}

/** Where time went and which features moved, over the days before the run; none when no digest was read. */
function usageSections(report: WeeklyReport): Section[] {
  const u = report.usage
  if (!u) return []
  const span = `last ${u.days} days`
  const mover = (m: Mover): Cell[] => [m.label, rateWithChange(m.reach, m.prev_reach)]
  return [
    {
      title: `Where time went, ${span}`,
      rows: [
        [`Devices counting features: ${u.eligible}`],
        [`Idle: ${pct(u.idle_share)} of reported time`],
        ...u.top_screens.map((s) => [`${s.screen}: ${pct(s.share)}`]),
      ],
    },
    {
      title: `Features most used, ${span}`,
      head: ['Feature', 'Devices', 'Reach'],
      rows: u.top_features.map((f) => [f.label, `${f.devices}`, rateWithChange(f.reach, f.prev_reach)]),
      empty: 'No feature use reported.',
    },
    {
      title: `Reach moved up, against the ${u.days} days before`,
      head: ['Feature', 'Reach'],
      rows: u.movers.up.map(mover),
      empty: 'Nothing moved up.',
    },
    {
      title: `Reach moved down, against the ${u.days} days before`,
      head: ['Feature', 'Reach'],
      rows: u.movers.down.map(mover),
      empty: 'Nothing moved down.',
    },
    {
      title: `Funnels, ${span}`,
      head: ['Funnel', 'Started', 'Finished'],
      rows: u.funnels.map((f) => [f.label, `${f.starts}`, pct(f.completion)]),
    },
  ]
}

/**
 * Where people hit friction over the same days. A run that left the digest out says why in a
 * one-line section; a setup without one shows none.
 */
function frictionSections(report: WeeklyReport): Section[] {
  const f = report.friction
  if (!f) return report.friction_skipped ? [{ title: 'Friction', rows: [[`Friction ${report.friction_skipped}.`]] }] : []
  const span = `last ${f.days} days`
  const fl = f.first_layer
  const cam = f.camera
  return [
    {
      title: `Friction, ${span}`,
      rows: [
        [`Taps on nothing: ${Math.round(f.touch_misses.misses)} (${pct(f.touch_misses.rate)} of taps)`],
        [
          `Setup wizard: ${Math.round(f.wizard.runs)} runs, ${pct(f.wizard.completion)} finished` +
            (f.wizard.top_abandoned ? `; most left at ${f.wizard.top_abandoned.step} (${f.wizard.top_abandoned.runs})` : ''),
        ],
        [`First-layer cancels: ${pct(fl.rate)} of ${Math.round(fl.prints)} prints; ${pct(fl.recent_rate)} after a calibration run in the last 7 days, ${pct(fl.other_rate)} otherwise`],
        [
          `Camera: ${Math.round(cam.starts)} stream starts, ${pct(cam.failure_rate)} showed no picture` +
            (cam.worst ? `; worst ${cam.worst.service} at ${pct(cam.worst.failure_rate)} of ${Math.round(cam.worst.starts)}` : ''),
        ],
      ],
    },
    {
      title: `Greyed-out controls tapped, ${span}`,
      head: ['Control', 'Taps', 'Devices'],
      rows: f.disabled_taps.map((t) => [t.key, `${Math.round(t.taps)}`, `${t.devices}`]),
      empty: 'No taps on greyed-out controls.',
    },
    {
      title: `Closed within 3 seconds of opening, ${span}`,
      head: ['Screen', 'Kind', 'Opens', 'Closed at once'],
      rows: f.bounces.map((b) => [b.name, b.kind, `${Math.round(b.opens)}`, pct(b.rate)]),
      empty: 'No overlay or dialog opened often enough to rank.',
    },
    {
      title: `System alerts, ${span}`,
      head: ['Alert', 'Shown', 'Acted on'],
      rows: f.alerts.map((a) => [a.alert_id, `${Math.round(a.shown)}`, pct(a.acted_share)]),
      empty: 'No system alerts shown.',
    },
  ]
}

function releaseComparisonSection(report: WeeklyReport): Section {
  return {
    title: 'Releases against the stable before each, at the same age',
    head: ['Release', 'Against', 'Age', 'Devices', 'Verdict'],
    rows: (report.releases ?? []).map((c) => [
      c.version,
      c.baseline,
      `${c.age_days} d`,
      `${c.a.session_devices} vs ${c.b.session_devices}`,
      verdictLine(c.verdict),
    ]),
    empty: 'No release to compare.',
  }
}

/** This week against last, per version with at least RELEASE_COMPARE_MIN_DEVICES; the rest fold into one row. */
function releaseSection(report: WeeklyReport): Section {
  const [shown, folded] = [
    report.health.releases.filter((r) => r.cur.devices >= RELEASE_COMPARE_MIN_DEVICES),
    report.health.releases.filter((r) => r.cur.devices < RELEASE_COMPARE_MIN_DEVICES),
  ]
  const foldedRow: Cell[][] = folded.length
    ? [[`${folded.length} other ${folded.length === 1 ? 'version' : 'versions'}`, `${folded.reduce((n, r) => n + r.cur.devices, 0)}`, '', '', '', '']]
    : []
  return {
    title: 'Releases, week over week',
    head: ['Version', 'Devices', 'Crash-free', 'Crash rate', 'Update failure', 'Print success'],
    rows: [...shown.map(({ version, cur, prev }) => {
      const attempts = cur.update_failures + cur.update_successes
      const crashRate =
        cur.crash_rate === null
          ? 'n/a'
          : prev.crash_rate === null
            ? `${cur.crash_rate.toFixed(3)} per session`
            : `${cur.crash_rate.toFixed(3)} per session (${signed(cur.crash_rate - prev.crash_rate, 3)})`
      return [
        version,
        countWithChange(cur.devices, prev.devices),
        rateWithChange(cur.crash_free, prev.crash_free),
        crashRate,
        rateWithChange(cur.update_failure_rate, prev.update_failure_rate, `${pct(cur.update_failure_rate)}, ${cur.update_failures} of ${attempts}`),
        rateWithChange(cur.print_success, prev.print_success),
      ]
    }), ...foldedRow],
    empty: 'No release data.',
  }
}

function errorSection(report: WeeklyReport): Section {
  return {
    title: 'New and rising error codes',
    head: ['Error', 'Status', 'Count', 'Devices'],
    rows: report.health.errors
      .filter((e) => e.status !== 'steady')
      .map((e) => [`${e.category} ${e.code}`, e.status, `${e.cur} (previous ${e.prev})`, `${e.devices}`]),
  }
}

/** Each cluster, with the other versions the same crash shows on this week: a carried-over crash is not new to its release. */
function crashSection(report: WeeklyReport): Section {
  const clusters = report.health.crash_clusters
  const alsoOn = (c: (typeof clusters)[number]): string =>
    [...new Set(clusters.filter((o) => o.signal === c.signal && o.fault_code === c.fault_code && o.version !== c.version).map((o) => o.version))]
      .sort()
      .join(', ') || '-'
  return {
    title: 'Crash clusters',
    head: ['Crash', 'Version', 'Board', 'Crashes', 'Devices', 'Also on'],
    rows: clusters.map((c) => [`${c.signal} ${c.fault_code}${c.frame ? ` at ${c.frame}` : ''}`, c.version, c.board, `${c.cur} (previous ${c.prev})`, `${c.devices}`, alsoOn(c)]),
  }
}

function dataHealthSection(report: WeeklyReport): Section {
  return {
    title: 'Data health',
    head: ['Kind', 'Latest day', 'Median', 'Status'],
    rows: report.health.data_health.map((d) => [d.kind, `${d.latest}`, `${d.median}`, d.low ? 'LOW' : 'ok']),
    empty: 'No ingest data.',
  }
}

const ISSUE_ACTIONS: Partial<Record<IssueOutcome['action'], string>> = { created: 'Opened', commented: 'Commented', reopened: 'Reopened' }

function issueSections(report: WeeklyReport): Section[] {
  if (report.issues_not_synced) {
    return [{ title: 'Issues', rows: [[`Issues were not synced: ${report.issues_not_synced}.`]] }]
  }
  const titles = new Map(report.findings.map((f) => [f.fingerprint, f.title]))
  const titleOf = (fp: string): string => titles.get(fp) ?? 'Untitled finding'
  const touched = report.issues.flatMap((o) => {
    const label = ISSUE_ACTIONS[o.action]
    return o.issue && label ? [{ label, title: titleOf(o.fingerprint), url: o.issue.url }] : []
  })
  const held = report.issues.filter((o) => o.action === 'held')
  return [
    {
      title: 'Issues opened or commented on',
      rows: touched.map((t) => [t.label, { text: t.title, href: t.url }]),
    },
    {
      title: 'Held back',
      rows: held.map((o) => [titleOf(o.fingerprint), o.error ? 'GitHub error, retried next week' : 'issue cap, filed next week']),
    },
  ]
}

export function weeklyEmail(report: WeeklyReport, dashboardUrl: string): EmailMessage {
  return render(
    `HelixScreen telemetry, week ${report.week}`,
    `Telemetry for ${report.week}, generated ${report.generated_at}.`,
    [
      headlineSection(report),
      ...usageSections(report),
      ...frictionSections(report),
      releaseComparisonSection(report),
      releaseSection(report),
      errorSection(report),
      crashSection(report),
      dataHealthSection(report),
      ...issueSections(report),
    ],
    { text: 'Full report', href: dashboardLink(dashboardUrl, `/reports/${report.week}`) },
  )
}

/** What the issue sync filed, commented on or held back for the report's week. */
export function issuesEmail(report: WeeklyReport, dashboardUrl: string): EmailMessage {
  return render(
    `HelixScreen telemetry issues, week ${report.week}`,
    `Issues synced for ${report.week} at ${report.issues_synced_at ?? 'an unknown time'}.`,
    issueSections(report),
    { text: 'Full report', href: dashboardLink(dashboardUrl, `/reports/${report.week}`) },
  )
}

export function alertEmail(findings: Finding[], dashboardUrl: string, today: string): EmailMessage {
  return render(
    `HelixScreen telemetry alert: ${findings.length} new`,
    `New telemetry alerts on ${today}.`,
    findings.map((f) => ({
      title: f.title,
      rows: [
        ...Object.entries(f.summary).map(([k, v]): Cell[] => [`${k}: ${v}`]),
        [{ text: 'Dashboard', href: dashboardLink(dashboardUrl, f.dashboardPath) }],
      ],
    })),
    { text: 'Dashboard', href: dashboardLink(dashboardUrl, '/') },
  )
}


const METRIC_FORMAT: Record<MetricId, (v: number) => string> = {
  crash_free: (v) => pct(v),
  crash_rate: (v) => `${v.toFixed(3)} per session`,
  hang_rate: (v) => `${v.toFixed(3)} per device-hour`,
  update_failure: (v) => pct(v),
  print_success: (v) => pct(v),
  p95_frame: (v) => `${v.toFixed(1)} ms`,
  p95_rss: (v) => `${(v / 1024).toFixed(0)} MB`,
}

const CALL_WORDS: Record<MetricCall['call'], string> = { better: 'better', same: 'no change', worse: 'WORSE', too_few: 'too few to call' }

function callText(m: MetricCall): string {
  const p = m.p !== undefined && m.call !== 'too_few' ? ` (p ${m.p < 0.001 ? '< 0.001' : `= ${m.p.toFixed(3)}`})` : ''
  return `${CALL_WORDS[m.call]}${p}`
}

/** How a release compares with the stable before it, both over their first `age_days` days. */
export function releaseEmail(snap: ReleaseSnapshot, dashboardUrl: string): EmailMessage {
  const hours = snap.age_days * 24
  const fmt = (m: MetricCall, v: number | null): string => (v === null ? 'n/a' : METRIC_FORMAT[m.metric](v))
  return render(
    `HelixScreen ${snap.version} at ${hours} h: ${verdictLine(snap.verdict)}`,
    `${snap.version} against ${snap.baseline}, each over its first ${snap.age_days} ${snap.age_days === 1 ? 'day' : 'days'}: ` +
      `${snap.a.session_devices} devices against ${snap.b.session_devices}.`,
    [
      {
        title: 'Compared with the previous stable',
        head: ['Metric', snap.version, snap.baseline, 'Call'],
        rows: snap.verdict.metrics.map((m) => [METRIC_NAMES[m.metric], fmt(m, m.a), fmt(m, m.b), callText(m)]),
      },
    ],
    {
      text: 'Compare on the dashboard',
      href: dashboardLink(dashboardUrl, `/releases?compare=${encodeURIComponent(`${snap.version},${snap.baseline}`)}&age=${snap.age_days}d`),
    },
  )
}
