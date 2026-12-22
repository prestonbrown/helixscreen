// SPDX-License-Identifier: GPL-3.0-or-later
import { describe, it, expect, vi } from 'vitest'
import { loadState, saveState, alertDue, loopHistory, type LoopState } from '../loop/state'
import { githubIssueTracker, githubReleaseList, githubReleasedVersions, resendMailer, r2Store, RELEASE_LIST_PAGES } from '../loop/ports'
import { markerFor } from '../loop/fingerprint'
import { ALL_ISSUE_LABELS } from '../loop/issues'
import { ALERT_REPEAT_DAYS } from '../loop/thresholds'
import { FakeStore } from './loop_fakes'

const dayPlus = (base: string, days: number) =>
  new Date(Date.parse(base) + days * 86_400_000).toISOString().slice(0, 10)

describe('loop state', () => {
  it('round-trips through the store', async () => {
    const store = new FakeStore()
    const state: LoopState = { alerts: { 'a:b': '2026-10-01' }, issueComments: { 'a:b': '2026-W40' }, releaseMails: { '1.1.2': { '3d': '2026-12-06' } } }
    await saveState(store, state)
    expect(store.puts()).toEqual(['loop/state.json'])
    expect(await loadState(store)).toEqual(state)
  })

  it('reads what it can of the stored text, and gives an empty state for the rest', async () => {
    const warn = vi.spyOn(console, 'warn').mockImplementation(() => {})
    const empty: LoopState = { alerts: {}, issueComments: {}, releaseMails: {} }
    const mails = { '1.1.2': { '1d': '2026-12-04', '3d': 7 }, '1.1.1': 'x' }
    // [case, stored text, state, warnings]
    const table: [string, string | null, LoopState, number][] = [
      ['nothing stored', null, empty, 0],
      ['corrupt JSON', '{not json', empty, 1],
      ['release mails of the wrong shape', JSON.stringify({ alerts: {}, issueComments: {}, releaseMails: mails }), { ...empty, releaseMails: { '1.1.2': { '1d': '2026-12-04' } } }, 0],
      ['fields of the wrong shape', JSON.stringify({ alerts: { a: 5, b: '2026-10-01' }, issueComments: 'x' }), { ...empty, alerts: { b: '2026-10-01' } }, 0],
    ]
    for (const [name, stored, state, warnings] of table) {
      const store = new FakeStore()
      if (stored !== null) store.data.set('loop/state.json', stored)
      warn.mockClear()
      expect(await loadState(store), name).toEqual(state)
      expect(warn.mock.calls.length, name).toBe(warnings)
    }
    warn.mockRestore()
  })

  it('alerts on a fingerprint never sent, and again only after ALERT_REPEAT_DAYS', () => {
    const sent = '2026-09-01'
    const state: LoopState = { alerts: { x: sent }, issueComments: {}, releaseMails: {} }
    // [fingerprint, days since, due]
    const table: [string, number, boolean][] = [
      ['never sent', 0, true],
      ['x', ALERT_REPEAT_DAYS - 1, false],
      ['x', ALERT_REPEAT_DAYS, false],
      ['x', ALERT_REPEAT_DAYS + 1, true],
    ]
    for (const [fp, days, due] of table) expect(alertDue(state, fp, dayPlus(sent, days)), `${fp} +${days}`).toBe(due)
  })
})

describe('loopHistory', () => {
  it('lists every alert and release email with its date, newest first', () => {
    const state: LoopState = {
      alerts: { 'crash:old': '2026-11-02', 'crash:new': '2026-12-05' },
      issueComments: { 'crash:old': '2026-W45' },
      releaseMails: { '1.1.1': { '1d': '2026-11-21', '3d': '2026-11-23' }, '1.1.2': { '1d': '2026-12-05' } },
    }
    expect(loopHistory(state)).toEqual({
      alerts: [
        { fingerprint: 'crash:new', date: '2026-12-05' },
        { fingerprint: 'crash:old', date: '2026-11-02' },
      ],
      releaseMails: [
        { version: '1.1.2', email: '1d', date: '2026-12-05' },
        { version: '1.1.1', email: '3d', date: '2026-11-23' },
        { version: '1.1.1', email: '1d', date: '2026-11-21' },
      ],
    })
  })
})

interface Seen { url: string; init: RequestInit }
interface FakeResponse { status?: number; json?: unknown; text?: string; headers?: Record<string, string> }
function fakeFetch(responses: FakeResponse[]) {
  const seen: Seen[] = []
  const impl = (async (url: string, init: RequestInit = {}) => {
    seen.push({ url: String(url), init })
    const r = responses.shift() ?? {}
    return new Response(r.text ?? JSON.stringify(r.json ?? {}), { status: r.status ?? 200, headers: r.headers })
  }) as unknown as typeof fetch
  return { impl, seen }
}
const env = { GITHUB_REPO: 'acme/widgets' }
const getToken = async () => 'tok'
const issue = (number: number, state: string, body: string, extra: Record<string, unknown> = {}) => ({
  number, state, html_url: `u${number}`, body, labels: [{ name: 'telemetry' }], ...extra,
})
const nextLink = (page: number) => ({
  Link: `<https://api.github.com/repos/acme/widgets/issues?labels=telemetry&state=all&per_page=100&page=${page}>; rel="next", <https://api.github.com/repos/acme/widgets/issues?page=9>; rel="last"`,
})
/** The repo's label listing, holding every label but `missing`. */
const labelListing = (...missing: string[]): FakeResponse => ({
  json: ['bug', ...ALL_ISSUE_LABELS].filter((name) => !missing.includes(name)).map((name) => ({ name })),
})
/** A label listing holding every telemetry label, so a create can follow. */
const labelsExist = (): FakeResponse[] => [labelListing()]

describe('githubIssueTracker request shape', () => {
  it('lists telemetry issues in all states and returns the exact marker match', async () => {
    const fp = 'crash_cluster:abc'
    const { impl, seen } = fakeFetch([
      { json: [issue(9, 'open', markerFor('crash_cluster:abcd')), issue(4, 'closed', `x ${markerFor(fp)}`)] },
    ])
    const ref = await githubIssueTracker(env, { fetch: impl, getToken }).findByFingerprint(fp)
    expect(ref).toEqual({ number: 4, state: 'closed', url: 'u4', body: `x ${markerFor(fp)}`, labels: ['telemetry'] })
    const url = new URL(seen[0].url)
    expect(url.pathname).toBe('/repos/acme/widgets/issues')
    expect(url.searchParams.get('labels')).toBe('telemetry')
    expect(url.searchParams.get('state')).toBe('all')
    expect(url.searchParams.get('per_page')).toBe('100')
    expect((seen[0].init.headers as Record<string, string>).Authorization).toBe('Bearer tok')
  })

  it('follows the Link header across pages, once per run', async () => {
    const { impl, seen } = fakeFetch([
      { json: [issue(1, 'open', markerFor('a:1'))], headers: nextLink(2) },
      { json: [issue(2, 'open', markerFor('a:2'))] },
    ])
    const t = githubIssueTracker(env, { fetch: impl, getToken })
    expect((await t.findByFingerprint('a:2'))?.number).toBe(2)
    expect((await t.findByFingerprint('a:1'))?.number).toBe(1)
    expect(seen).toHaveLength(2)
    expect(new URL(seen[1].url).searchParams.get('page')).toBe('2')
  })

  it('prefers an open issue over a closed one, then the lowest number', async () => {
    const fp = 'error_code:x|1'
    const { impl } = fakeFetch([
      { json: [issue(3, 'closed', markerFor(fp)), issue(8, 'open', markerFor(fp))], headers: nextLink(2) },
      { json: [issue(5, 'open', markerFor(fp))] },
    ])
    expect((await githubIssueTracker(env, { fetch: impl, getToken }).findByFingerprint(fp))?.number).toBe(5)
  })

  it('ignores pull requests carrying the marker', async () => {
    const fp = 'a:pr'
    const { impl } = fakeFetch([{ json: [issue(2, 'open', markerFor(fp), { pull_request: { url: 'p' } })] }])
    expect(await githubIssueTracker(env, { fetch: impl, getToken }).findByFingerprint(fp)).toBeNull()
  })

  it('finds an issue it created earlier in the same run without listing again', async () => {
    const fp = 'crash_cluster:new'
    const body = markerFor(fp)
    const { impl, seen } = fakeFetch([{ json: [] }, ...labelsExist(), { json: issue(21, 'open', body) }])
    const t = githubIssueTracker(env, { fetch: impl, getToken })
    expect(await t.findByFingerprint(fp)).toBeNull()
    await t.create('T', body, ['telemetry'])
    const calls = seen.length
    expect((await t.findByFingerprint(fp))?.number).toBe(21)
    expect(seen).toHaveLength(calls)
  })

  it('creates an issue after reading every page of labels, once per run, making the missing one first', async () => {
    const { impl, seen } = fakeFetch([
      { json: [{ name: 'telemetry' }], headers: { Link: '<https://api.github.com/repos/acme/widgets/labels?per_page=100&page=2>; rel="next"' } },
      { json: ALL_ISSUE_LABELS.filter((n) => n !== 'telemetry' && n !== 'crash').map((name) => ({ name })) },
      { status: 201, json: {} },
      { json: issue(12, 'open', 'B', { labels: [{ name: 'telemetry' }, { name: 'crash' }] }) },
      { json: issue(13, 'open', 'C') },
    ])
    const t = githubIssueTracker(env, { fetch: impl, getToken })
    expect(await t.missingLabels()).toBe(1)
    const ref = await t.create('T', 'B', ['telemetry', 'crash'])
    expect(ref).toMatchObject({ number: 12, state: 'open', url: 'u12', labels: ['telemetry', 'crash'] })
    expect(await t.missingLabels()).toBe(0)
    await t.create('T2', 'C', ['telemetry'])

    const api = 'https://api.github.com/repos/acme/widgets'
    expect(seen.map((s) => [s.init.method ?? 'GET', s.url.slice(api.length)])).toEqual([
      ['GET', '/labels?per_page=100'],
      ['GET', '/labels?per_page=100&page=2'],
      ['POST', '/labels'],
      ['POST', '/issues'],
      ['POST', '/issues'],
    ])
    expect(JSON.parse(String(seen[2].init.body))).toEqual({ name: 'crash' })
    expect(JSON.parse(String(seen[3].init.body))).toEqual({ title: 'T', body: 'B', labels: ['telemetry', 'crash'] })
  })

  it('carries on when a label was made meanwhile, and stops on any other label error', async () => {
    const made = { json: issue(1, 'open', 'B') }
    // [case, answers, the error or null, requests sent]
    const table: [string, FakeResponse[], RegExp | null, number][] = [
      ['made meanwhile', [labelListing('crash'), { status: 422, json: { errors: [{ code: 'already_exists' }] } }, made], null, 3],
      ['create refused', [labelListing('crash'), { status: 403, text: 'no permission' }], /403.*no permission/, 2],
      ['listing refused', [{ status: 403, text: 'no listing' }], /403.*no listing/, 1],
      ['create invalid', [labelListing('crash'), { status: 422, json: { errors: [{ code: 'invalid' }] } }], /422/, 2],
    ]
    for (const [name, answers, error, requests] of table) {
      const { impl, seen } = fakeFetch(answers)
      const create = githubIssueTracker(env, { fetch: impl, getToken }).create('T', 'B', ['telemetry'])
      if (error) await expect(create, name).rejects.toThrow(error)
      else await create
      expect(seen.length, name).toBe(requests)
    }
  })

  it('comments and reopens', async () => {
    const { impl, seen } = fakeFetch([{}, {}])
    const t = githubIssueTracker(env, { fetch: impl, getToken })
    await t.comment(7, 'again')
    await t.reopen(7)
    expect(seen[0].url).toBe('https://api.github.com/repos/acme/widgets/issues/7/comments')
    expect(seen[0].init.method).toBe('POST')
    expect(JSON.parse(String(seen[0].init.body))).toEqual({ body: 'again' })
    expect(seen[1].url).toBe('https://api.github.com/repos/acme/widgets/issues/7')
    expect(seen[1].init.method).toBe('PATCH')
    expect(JSON.parse(String(seen[1].init.body))).toEqual({ state: 'open' })
  })

  it('throws with the status on a failed call', async () => {
    const { impl } = fakeFetch([{ status: 403, text: 'rate limited' }])
    await expect(githubIssueTracker(env, { fetch: impl, getToken }).reopen(1)).rejects.toThrow(/403.*rate limited/)
  })

  it('rejects when the GitHub App is not configured', async () => {
    const { impl, seen } = fakeFetch([])
    await expect(githubIssueTracker({ GITHUB_REPO: 'a/b' }, { fetch: impl }).reopen(1)).rejects.toThrow(/not configured/)
    expect(seen).toHaveLength(0)
  })
})

describe('githubReleasedVersions and githubReleaseList', () => {
  const rel = (tag: string) => ({ tag_name: tag, published_at: '2026-12-01T00:00:00Z', prerelease: false, draft: false })

  it('reads every v tag or release, and rejects any answer that is not a list', async () => {
    const refs = [{ ref: 'refs/tags/v1.1.1' }, { ref: 'refs/tags/v1.2.0-alpha.7' }, { ref: 'refs/tags/vnext' }]
    const { impl, seen } = fakeFetch([{ json: refs }])
    const versions = await githubReleasedVersions(env, { fetch: impl, getToken })()
    expect([...versions!].sort()).toEqual(['1.1.1', '1.2.0-alpha.7', 'next'])
    expect(seen.map((s) => s.url)).toEqual(['https://api.github.com/repos/acme/widgets/git/matching-refs/tags/v'])
    expect((seen[0].init.headers as Record<string, string>).Authorization).toBe('Bearer tok')

    const table: [string, typeof githubReleasedVersions | typeof githubReleaseList, RegExp][] = [
      ['tags', githubReleasedVersions, /did not list the release tags/],
      ['releases', githubReleaseList, /did not list the releases/],
    ]
    for (const [name, reader, error] of table) {
      for (const answer of [{ status: 403, text: 'denied' }, { json: { message: 'Not Found' } }]) {
        const { impl } = fakeFetch([{ ...answer }])
        await expect(reader(env, { fetch: impl, getToken })(), name).rejects.toThrow(error)
      }
    }
  })

  it('follows the next links through the releases up to the page cap, each page a subrequest', async () => {
    const releases = 'https://api.github.com/repos/acme/widgets/releases?per_page=100'
    const pages = Array.from({ length: RELEASE_LIST_PAGES + 2 }, (_, i) => ({
      json: [rel(`v1.0.${i}`)],
      headers: { Link: `<${releases}&page=${i + 2}>; rel="next"` },
    }))
    const { impl, seen } = fakeFetch(pages)
    const list = await githubReleaseList(env, { fetch: impl, getToken })()
    expect(list!.map((r) => r.tag_name)).toEqual(Array.from({ length: RELEASE_LIST_PAGES }, (_, i) => `v1.0.${i}`))
    expect(seen).toHaveLength(RELEASE_LIST_PAGES)
    expect(seen.slice(0, 2).map((s) => s.url)).toEqual([releases, `${releases}&page=2`])
  })
})

describe('resendMailer', () => {
  it('rejects without calling out when a secret is missing', async () => {
    const { impl, seen } = fakeFetch([])
    await expect(resendMailer({ NOTIFICATION_EMAIL: 'to@x' }, impl).send({ subject: '', html: '', text: '' })).rejects.toThrow(/not configured/)
    expect(seen).toHaveLength(0)
  })
})

describe('r2Store', () => {
  it('reads, writes and lists across pages', async () => {
    const objs = new Map<string, string>()
    const bucket = {
      get: async (k: string) => (objs.has(k) ? { text: async () => objs.get(k)! } : null),
      put: async (k: string, v: string) => void objs.set(k, v),
      list: async ({ prefix, cursor }: { prefix: string; cursor?: string }) => {
        const keys = [...objs.keys()].filter((k) => k.startsWith(prefix)).sort()
        const start = cursor ? Number(cursor) : 0
        const page = keys.slice(start, start + 2)
        const next = start + 2
        return { objects: page.map((key) => ({ key })), truncated: next < keys.length, cursor: String(next) }
      },
    } as unknown as R2Bucket
    const store = r2Store(bucket)
    for (const k of ['w/1', 'w/2', 'w/3', 'z/1']) await store.put(k, k)
    expect(await store.get('w/2')).toBe('w/2')
    expect(await store.get('missing')).toBeNull()
    expect(await store.list('w/')).toEqual(['w/1', 'w/2', 'w/3'])
  })
})
