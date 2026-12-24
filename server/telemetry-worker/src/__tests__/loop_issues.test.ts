// SPDX-License-Identifier: GPL-3.0-or-later
import { describe, it, expect } from 'vitest'
import { issueBody, syncIssues } from '../loop/issues'
import { findingsFromHealth, type Finding } from '../loop/findings'
import type { HealthPayload } from '../health'
import { fingerprintInBody, markerFor } from '../loop/fingerprint'
import { ISSUE_WRITES_PER_RUN, NEW_ISSUES_PER_RUN } from '../loop/thresholds'
import type { LoopState } from '../loop/state'
import { FakeTracker } from './loop_fakes'

const URL = 'https://dash.test'
const W1 = '2026-W42'
const W2 = '2026-W43'

const health: HealthPayload = {
  fleet: { actives_cur: 0, actives_prev: 0, cdn_sources: null, cdn_date: null },
  releases: [],
  errors: [],
  crash_clusters: [],
  data_health: [],
  not_applicable: { crashes: null, errors: null, prints: null, updates: null },
}

function finding(n: number, actions: Finding['actions'] = ['issue', 'report']): Finding {
  return {
    kind: 'crash_cluster',
    fingerprint: `crash_cluster:sigsegv|0x${n}|1.0.${n}`,
    actions,
    title: `Crash ${n}`,
    summary: { devices: 4, crashes: 9 },
    dashboardPath: '/stability?version=1.0.1',
  }
}
const fresh = (): LoopState => ({ alerts: {}, issueComments: {}, releaseMails: {} })

describe('issueBody', () => {
  it('starts with the marker and carries no 64-hex string', () => {
    const f = finding(1)
    const body = issueBody(f, URL, W1, 'acme/widgets')
    expect(body.split('\n')[0]).toBe(markerFor(f.fingerprint))
    expect(fingerprintInBody(body)).toBe(f.fingerprint)
    expect(body).toContain(`${URL}/stability?version=1.0.1`)
    expect(body).toContain(W1)
    expect(body).not.toMatch(/[0-9a-f]{64}/i)
  })

  it('renders device-supplied values as escaped code spans, one table row each', () => {
    const f = { ...finding(1), summary: { board: 'pi|4\n| x | y |', version: '@octocat', devices: 4 } }
    const body = issueBody(f, URL, W1, 'acme/widgets')
    expect(body).toContain('| board | `pi\\|4 \\| x \\| y \\|` |')
    expect(body).toContain('| version | `@\u200boctocat` |')
    expect(body).toContain('| devices | 4 |')
    expect(body).not.toMatch(/@octocat/)
  })
})

describe('issueBody crash-report link', () => {
  const crash = { ...finding(1), summary: { signal: 'SIGSEGV', fault_code: 'SEGV_MAPERR', version: '1.1.0-beta.9', devices: 4 } }

  it('files a crash body that links a search for the crash worker fingerprint, and no other kind does', async () => {
    const t = new FakeTracker()
    await syncIssues([crash], t, fresh(), W1, URL, false)
    const body = t.callsOf('create')[0].body
    expect(body).toContain('`SIGSEGV/1.1.0-beta.9/`')
    const link = body.match(new RegExp(`<(https://github\\.com/${t.repo}/issues\\?q=[^>]+)>`))
    expect(new URLSearchParams(link![1].split('?')[1]).get('q')).toBe('is:issue label:crash "Fingerprint: SIGSEGV/1.1.0-beta.9/" in:body')

    const other = issueBody({ ...crash, kind: 'error_code' }, URL, W1, t.repo)
    expect(other).not.toContain('Fingerprint:')
    expect(other).not.toContain('github.com')
  })
})

describe('issueBody hang causes', () => {
  it('names every cause the Health split counts of a main_loop_hang', () => {
    const hang: HealthPayload['errors'][number] = {
      category: 'ui',
      code: 'main_loop_hang',
      cur: 2,
      prev: 0,
      devices: 2,
      status: 'new',
      split: { suspended: 1, host_memory: 3, app_blocked: 2, unknown: 1 },
      total: 7,
    }
    const [f] = findingsFromHealth({ ...health, errors: [hang] }, [], W1)
    const body = issueBody(f, URL, W1, 'acme/widgets')
    for (const row of ['| hangs_app_blocked | 2 |', '| hangs_host_out_of_memory | 3 |', '| hangs_app_suspended | 1 |', '| hangs_cause_unknown | 1 |']) {
      expect(body).toContain(row)
    }
  })
})

describe('syncIssues', () => {
  it('files one issue per finding: unchanged the same week, commented the next, reopened after closing', async () => {
    const t = new FakeTracker()
    const state = fresh()
    const f = finding(1)
    const first = await syncIssues([f, { ...f, title: 'twin' }], t, state, W1, URL, false)
    expect(first).toEqual([{ fingerprint: f.fingerprint, action: 'created', issue: { number: 1, url: expect.any(String) } }])
    expect(t.callsOf('create')[0].labels).toEqual(['telemetry', 'crash'])
    expect(state.issueComments[f.fingerprint]).toBe(W1)

    expect((await syncIssues([f], t, state, W1, URL, false))[0].action).toBe('unchanged')
    expect(t.callsOf('comment')).toHaveLength(0)

    expect((await syncIssues([f], t, state, W2, URL, false))[0].action).toBe('commented')
    expect(t.callsOf('comment')).toHaveLength(1)
    expect(state.issueComments[f.fingerprint]).toBe(W2)

    t.close(1)
    const back = await syncIssues([f], t, state, '2026-W44', URL, false)
    expect(back[0]).toMatchObject({ action: 'reopened', issue: { number: 1 } })
    expect(t.callsOf('reopen')).toEqual([{ op: 'reopen', issue: 1 }])
    expect(t.callsOf('comment')[1].body).toContain('returned')
    expect(t.callsOf('create')).toHaveLength(1)
  })

  it('files the title through the title escaper', async () => {
    const t = new FakeTracker()
    await syncIssues([{ ...finding(1), title: 'Crash @octocat\nin 1.0' }], t, fresh(), W1, URL, false)
    expect(t.callsOf('create')[0].title).toBe('Crash @\u200boctocat in 1.0')
  })

  it('holds what is over the new-issue cap or the GitHub write cap', async () => {
    const N = NEW_ISSUES_PER_RUN
    const W = ISSUE_WRITES_PER_RUN
    const runs = (...groups: [string, number][]) => groups.flatMap(([action, n]) => Array<string>(n).fill(action))
    // [case, findings, issue already on file for finding i, labels still to create, actions]
    const table: [string, number, (i: number) => 'open' | 'closed' | null, number, string[]][] = [
      ['all new', N + 1, () => null, 0, runs(['created', N], ['held', 1])],
      ['an update is no new issue', N + 1, (i) => (i === 0 ? 'open' : null), 0, runs(['commented', 1], ['created', N])],
      ['write cap, a reopen counting two', W + 2, (i) => (i === 0 ? 'closed' : 'open'), 0, runs(['reopened', 1], ['commented', W - 2], ['held', 3])],
      ['write cap, created labels counted', W, (i) => (i === 0 ? null : 'open'), 3, runs(['created', 1], ['commented', W - 4], ['held', 3])],
    ]
    for (const [name, count, onFile, labels, actions] of table) {
      const t = new FakeTracker()
      t.labelsToCreate = labels
      const fs = Array.from({ length: count }, (_, i) => finding(i))
      fs.forEach((f, i) => {
        const issueState = onFile(i)
        if (issueState) t.seed(markerFor(f.fingerprint), issueState)
      })
      const state = fresh()
      const out = await syncIssues(fs, t, state, W1, URL, false)
      expect(out.map((o) => o.action), name).toEqual(actions)
      const writes = t.callsOf('comment').length + t.callsOf('reopen').length + t.callsOf('create').length + t.labelWrites()
      expect(writes, name).toBeLessThanOrEqual(W)
      for (const o of out.filter((o) => o.action === 'held')) {
        expect(o.error, name).toBeUndefined()
        // A held comment is not recorded, so the next run comments.
        expect(state.issueComments[o.fingerprint], name).toBeUndefined()
      }
    }
  })

  it('a dry run makes no write calls and leaves state alone but reports the same actions', async () => {
    const mk = () => {
      const t = new FakeTracker()
      const fs = Array.from({ length: NEW_ISSUES_PER_RUN + 3 }, (_, i) => finding(i))
      t.seed(markerFor(fs[0].fingerprint))
      t.seed(markerFor(fs[1].fingerprint), 'closed')
      return { t, fs }
    }
    const live = mk()
    const dry = mk()
    const state = fresh()
    const liveOut = await syncIssues(live.fs, live.t, fresh(), W1, URL, false)
    const dryOut = await syncIssues(dry.fs, dry.t, state, W1, URL, true)
    expect(dryOut.map((o) => [o.fingerprint, o.action])).toEqual(liveOut.map((o) => [o.fingerprint, o.action]))
    for (const op of ['create', 'comment', 'reopen'] as const) expect(dry.t.callsOf(op)).toHaveLength(0)
    expect(state.issueComments).toEqual({})
  })

  it('a failure on one finding does not stop the next', async () => {
    const t = new FakeTracker()
    const fs = [finding(1), finding(2)]
    const orig = t.create.bind(t)
    let n = 0
    t.create = async (...a) => {
      if (n++ === 0) throw new Error('first fails')
      return orig(...a)
    }
    const state = fresh()
    const out = await syncIssues(fs, t, state, W1, URL, false)
    expect(out.map((o) => o.action)).toEqual(['held', 'created'])
    expect(state.issueComments[fs[0].fingerprint]).toBeUndefined()
  })
})
