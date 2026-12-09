// SPDX-License-Identifier: GPL-3.0-or-later
// Every scheduled invocation of the feedback loop stays within the subrequests one Worker
// invocation may send, with the Health reads, issue sync and email of a busy week, counting
// fetches against the 50 limit and R2 binding calls against the internal-services one.

import { describe, it, expect, vi, beforeAll, beforeEach, afterEach } from 'vitest'
import { readFileSync } from 'node:fs'
import { resolve } from 'node:path'
import { fingerprint, markerFor } from '../loop/fingerprint'
import { ALL_ISSUE_LABELS } from '../loop/issues'
import {
  INTERNAL_SUBREQUESTS_PER_INVOCATION,
  ISSUE_WRITES_PER_RUN,
  SUBREQUESTS_PER_INVOCATION,
  WEEKLY_FALLBACK_SUBREQUEST_CEILING,
  WEEKLY_SUBREQUEST_CEILING,
} from '../loop/thresholds'
import { ISSUE_SYNC_CRON, LOOP_CRON, RELEASE_CRON, WEEKLY_LOOP_CRON } from '../index'

vi.mock('../queries', async (importOriginal) => {
  const actual = (await importOriginal()) as Record<string, unknown>
  return { ...actual, executeQuery: vi.fn() }
})

import { executeQuery } from '../queries'
import worker from '../index'

const mockExecuteQuery = vi.mocked(executeQuery)

const REPO = 'acme/widgets'
/** A Monday, when every loop cron fires. */
const MONDAY = new Date('2026-12-07T13:00:00Z')
const VERSIONS = Array.from({ length: 15 }, (_, i) => `1.1.${i}`)
/** The clusters that already have an open issue, so the run comments on them. */
const FILED = VERSIONS.slice(0, 8)

/** A fault of its own per version, so no cluster is carried over from another version and each one files. */
const faultOf = (ver: string): string => `SEGV_${ver.replace(/\./g, '_')}`
const clusterFp = (ver: string): string => fingerprint('crash_cluster', ['SIGSEGV', faultOf(ver), ver])

/** Analytics Engine: a crash cluster per version this week and none last week, and a few hangs. */
function aeResponse(sql: string): unknown {
  const currentWeek = !sql.includes('timestamp < NOW()')
  if (sql.includes(' as sig') && currentWeek) {
    return {
      data: VERSIONS.map((ver) => ({ sig: 'SIGSEGV', fault: faultOf(ver), ver, board: 'pi', count: 9, devices: 4 })),
    }
  }
  if (sql.includes(' as wchan')) {
    return {
      data: [1, 2, 3].map((i) => ({ device: `dev${i}`, at: 1_765_000_000 + i, uptime: 600, mem: 0, weight: 1 })),
    }
  }
  return { data: [] }
}

const jsonResponse = (body: unknown, init: ResponseInit = {}): Response =>
  new Response(JSON.stringify(body), { status: 200, headers: { 'Content-Type': 'application/json' }, ...init })

/** The labels the repo has. A first run's repo has none of the telemetry labels, so each is created. */
let repoLabels: readonly string[] = ['bug']

/** GitHub and Resend, enough of each for a full run to succeed. */
function outsideWorld(input: RequestInfo | URL, init?: RequestInit): Response {
  const url = new URL(typeof input === 'string' ? input : input instanceof URL ? input.href : input.url)
  const method = init?.method ?? 'GET'
  if (url.hostname === 'api.resend.com') return jsonResponse({ id: 'email-1' })
  const path = url.pathname
  if (path.endsWith('/installation')) return jsonResponse({ id: 7 })
  if (path.endsWith('/access_tokens')) return jsonResponse({ token: 'installation-token' })
  if (path.includes('/git/matching-refs/tags/')) {
    return jsonResponse(VERSIONS.map((v) => ({ ref: `refs/tags/v${v}` })))
  }
  if (path.endsWith('/labels') && method === 'GET') return jsonResponse(repoLabels.map((name) => ({ name })))
  if (path.endsWith('/labels')) return jsonResponse({}, { status: 201 })
  if (path.endsWith(`/repos/${REPO}/issues`) && method === 'GET') {
    return jsonResponse(
      FILED.map((ver, i) => ({
        number: 100 + i,
        state: 'open',
        html_url: `https://github.test/${REPO}/issues/${100 + i}`,
        body: markerFor(clusterFp(ver)),
        labels: [{ name: 'telemetry' }],
      })),
    )
  }
  if (path.endsWith(`/repos/${REPO}/issues`)) {
    return jsonResponse({ number: 900, state: 'open', html_url: 'https://github.test/900', body: '', labels: [{ name: 'telemetry' }] })
  }
  return jsonResponse({})
}

let pem = ''

beforeAll(async () => {
  const key = (await crypto.subtle.generateKey(
    { name: 'RSASSA-PKCS1-v1_5', modulusLength: 2048, publicExponent: new Uint8Array([1, 0, 1]), hash: 'SHA-256' },
    true,
    ['sign'],
  )) as CryptoKeyPair
  const der = Buffer.from((await crypto.subtle.exportKey('pkcs8', key.privateKey)) as ArrayBuffer).toString('base64')
  pem = `-----BEGIN PRIVATE KEY-----\n${der.match(/.{1,64}/g)!.join('\n')}\n-----END PRIVATE KEY-----`
})

/**
 * A release index naming every crashing version, with a stable and a newer beta recent enough
 * that the daily run compares both with their baselines, and the release run has every snapshot
 * of the stable and two of the beta to freeze.
 */
const RELEASE_INDEX = JSON.stringify({
  generated_at: '2026-12-07T02:10:00.000Z',
  releases: [
    ...VERSIONS.slice(0, 13).map((version, i) => ({ version, published_at: `2026-0${1 + Math.floor(i / 2)}-1${i % 2}T00:00:00Z`, prerelease: false })),
    { version: '1.1.13', published_at: '2026-10-25T00:00:00Z', prerelease: false },
    { version: '1.1.14', published_at: '2026-11-20T00:00:00Z', prerelease: false },
    { version: '1.2.0-beta.1', published_at: '2026-12-04T00:00:00Z', prerelease: true },
  ],
})

/** The same index as the 02:10 cron of two days before left it: too old to name the released versions. */
const STALE_INDEX = RELEASE_INDEX.replace('2026-12-07T02:10:00.000Z', '2026-12-05T02:10:00.000Z')

function env(index = RELEASE_INDEX) {
  const storage = new Map<string, string>([['releases/index.json', index]])
  /** R2 binding calls, which count against the internal-services limit. */
  const r2 = { calls: 0 }
  return {
    r2,
    TELEMETRY_BUCKET: {
      async get(key: string) {
        r2.calls++
        const body = storage.get(key)
        return body === undefined ? null : { text: async () => body }
      },
      async put(key: string, value: string) {
        r2.calls++
        storage.set(key, value)
      },
      async list() {
        r2.calls++
        return { objects: [], truncated: false }
      },
      async delete() {
        r2.calls++
      },
    },
    TELEMETRY_ANALYTICS: { writeDataPoint() {} },
    CLOUDFLARE_ACCOUNT_ID: 'acct',
    HELIX_ANALYTICS_READ_TOKEN: 'ae-token',
    GITHUB_REPO: REPO,
    GITHUB_APP_ID: '1',
    GITHUB_APP_PRIVATE_KEY: pem,
    RESEND_API_KEY: 'resend-key',
    NOTIFICATION_EMAIL: 'ops@example.test',
    EMAIL_FROM: 'loop@example.test',
    DASHBOARD_URL: 'https://dash.example.test',
  }
}

function wranglerCrons(): string[] {
  const toml = readFileSync(resolve(__dirname, '../../wrangler.toml'), 'utf8')
  const line = toml.match(/^\s*crons\s*=\s*\[(.*)\]/m)
  return [...line![1].matchAll(/"([^"]+)"/g)].map((m) => m[1])
}

/** GitHub requests the last subrequestsOf run sent, and how many of them wrote (anything but a GET). */
let githubCalls = 0
let githubWrites = 0

/**
 * Runs one cron's invocation to completion and returns the fetch subrequests it sent (Analytics
 * Engine SQL, GitHub, Resend). Its R2 binding calls, which Cloudflare counts against the separate
 * internal-services limit, are checked against that limit here.
 */
async function subrequestsOf(cron: string, bindings = env()): Promise<number> {
  mockExecuteQuery.mockClear()
  bindings.r2.calls = 0
  const fetchSpy = vi.spyOn(globalThis, 'fetch').mockImplementation(async (input, init) => outsideWorld(input, init))
  const waits: Promise<unknown>[] = []
  const ctx = { waitUntil: (p: Promise<unknown>) => void waits.push(p), passThroughOnException() {} }
  await worker.scheduled({ cron, scheduledTime: MONDAY.getTime(), noRetry() {} } as never, bindings as never, ctx as never)
  await Promise.allSettled(waits)
  const sent = mockExecuteQuery.mock.calls.length + fetchSpy.mock.calls.length
  const tokens = fetchSpy.mock.calls.filter(([input]) => String(input).endsWith('/access_tokens')).length
  const github = fetchSpy.mock.calls.filter(([input]) => String(input).includes('api.github.com'))
  githubCalls = github.length
  // Minting the installation token is a POST but files nothing.
  githubWrites = github.filter(([input, init]) => (init?.method ?? 'GET') !== 'GET' && !String(input).endsWith('/access_tokens')).length
  fetchSpy.mockRestore()
  expect(tokens, `cron "${cron}" minted ${tokens} installation tokens`).toBeLessThanOrEqual(1)
  const internal = bindings.r2.calls
  expect(internal, `cron "${cron}" made ${internal} R2 calls`).toBeLessThanOrEqual(INTERNAL_SUBREQUESTS_PER_INVOCATION)
  return sent
}

/** The weekly report the run stored for the week before MONDAY. */
async function storedReport(bindings: ReturnType<typeof env>): Promise<Record<string, unknown>> {
  const obj = await bindings.TELEMETRY_BUCKET.get('reports/2026-W49.json')
  return JSON.parse(await obj!.text())
}

describe('loop subrequest budget', () => {
  beforeEach(() => {
    mockExecuteQuery.mockReset()
    mockExecuteQuery.mockImplementation(async (_config, sql) => aeResponse(sql))
    repoLabels = ['bug']
    vi.spyOn(console, 'log').mockImplementation(() => {})
    vi.spyOn(console, 'warn').mockImplementation(() => {})
    vi.spyOn(console, 'error').mockImplementation(() => {})
  })
  afterEach(() => vi.restoreAllMocks())

  it('keeps every loop cron of a busy Monday within one invocation\'s subrequests, run in schedule order', async () => {
    const order = [LOOP_CRON, WEEKLY_LOOP_CRON, RELEASE_CRON, ISSUE_SYNC_CRON]
    expect(wranglerCrons().filter((c) => !c.startsWith('10 2 ')).sort()).toEqual([...order].sort())
    const bindings = env()
    for (const cron of order) {
      const sent = await subrequestsOf(cron, bindings)
      expect(sent, `cron "${cron}" sent ${sent} subrequests`).toBeLessThanOrEqual(SUBREQUESTS_PER_INVOCATION)
    }
  })

  it('keeps the weekly run under its own ceiling, and off GitHub, on a Monday the daily run already read', async () => {
    const bindings = env()
    await subrequestsOf(LOOP_CRON, bindings)
    const sent = await subrequestsOf(WEEKLY_LOOP_CRON, bindings)
    expect(sent, `weekly run sent ${sent} subrequests`).toBeLessThanOrEqual(WEEKLY_SUBREQUEST_CEILING)
    expect(githubCalls).toBe(0)
    expect(await storedReport(bindings)).toHaveProperty('friction')
  })

  it('keeps the weekly run under its fallback ceiling, and off GitHub, when the daily run stored nothing that day', async () => {
    const bindings = env()
    const sent = await subrequestsOf(WEEKLY_LOOP_CRON, bindings)
    expect(sent, `weekly run sent ${sent} subrequests reading everything itself`).toBeLessThanOrEqual(WEEKLY_FALLBACK_SUBREQUEST_CEILING)
    expect(githubCalls).toBe(0)
    expect(await storedReport(bindings)).toHaveProperty('friction_skipped')
  })

  it('keeps the weekly run under its fallback ceiling when it also reads the release tags, the index being stale', async () => {
    const sent = await subrequestsOf(WEEKLY_LOOP_CRON, env(STALE_INDEX))
    expect(githubCalls).toBeGreaterThan(0)
    expect(sent, `weekly run with a stale index sent ${sent} subrequests`).toBeLessThanOrEqual(WEEKLY_FALLBACK_SUBREQUEST_CEILING)
  })

  /** Runs the weekly run, then the issue sync on the report it stored; returns the sync's subrequests. */
  async function syncAfterWeekly(): Promise<{ sent: number; bindings: ReturnType<typeof env> }> {
    const bindings = env()
    await subrequestsOf(WEEKLY_LOOP_CRON, bindings)
    mockExecuteQuery.mockClear()
    const sent = await subrequestsOf(ISSUE_SYNC_CRON, bindings)
    expect(sent, `issue sync sent ${sent} subrequests`).toBeLessThanOrEqual(SUBREQUESTS_PER_INVOCATION)
    expect(mockExecuteQuery).not.toHaveBeenCalled()
    return { sent, bindings }
  }

  it("fills the issue sync's write cap from the stored report on a repo that has every label", async () => {
    repoLabels = ['bug', ...ALL_ISSUE_LABELS]
    const { bindings } = await syncAfterWeekly()
    // The fixture's week comments and files past the cap; a week that files nothing measures nothing.
    expect(githubWrites, 'GitHub writes of the issue sync').toBe(ISSUE_WRITES_PER_RUN)
    const logged = vi.mocked(console.log).mock.calls.map((c) => c.join(' '))
    expect(logged.filter((l) => l.includes('sync run:'))).toEqual([expect.stringContaining('issues={"commented":8,"created":2,"held":5}')])
    expect(await storedReport(bindings)).toHaveProperty('issues_synced_at')
  })

  it('counts the labels a repo missing every telemetry label needs against the write cap, and still comments', async () => {
    await syncAfterWeekly()
    expect(githubWrites, 'GitHub writes of the issue sync, label creates included').toBeLessThanOrEqual(ISSUE_WRITES_PER_RUN)
    expect(githubWrites, 'GitHub writes of the issue sync').toBeGreaterThanOrEqual(FILED.length)
  })

  it('sends nothing from the issue sync when no weekly report is stored', async () => {
    expect(await subrequestsOf(ISSUE_SYNC_CRON)).toBe(0)
  })

  it('asks GitHub nothing on the daily run while the release index is fresh', async () => {
    await subrequestsOf(LOOP_CRON)
    expect(githubCalls).toBe(0)
  })

  it('reads the release tags from GitHub on the daily run when the index is stale, and stays within the cap', async () => {
    const sent = await subrequestsOf(LOOP_CRON, env(STALE_INDEX))
    expect(githubCalls).toBeGreaterThan(0)
    expect(sent, `daily run with a stale index sent ${sent} subrequests`).toBeLessThanOrEqual(SUBREQUESTS_PER_INVOCATION)
  })
})
