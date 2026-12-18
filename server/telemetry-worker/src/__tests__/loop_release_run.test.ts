// SPDX-License-Identifier: GPL-3.0-or-later
// The release run across days on a fake clock: which snapshots it freezes, which emails it sends
// and when, and what it leaves alone.

import { describe, it, expect, vi, beforeEach } from 'vitest'
import { runRelease, type ReleaseRunDeps, type ReleaseSource } from '../loop/release_run'
import { releaseEmail } from '../loop/email'
import { loadState } from '../loop/state'
import { RELEASE_RUN_MAX_COMPARISONS } from '../loop/thresholds'
import type { IndexedRelease, ReleaseIndex } from '../release_index'
import type { ReleaseComparison } from '../release_sample'
import { snapshotKey, type ReleaseSnapshot } from '../release_snapshot'
import { releaseVerdict, type ReleaseSample } from '../release_verdict'
import { FakeMailer, FakeStore } from './loop_fakes'

const URL = 'https://dash.test'
const STABLE_OUT = '2026-12-01T10:00:00Z'

const sample = (over: Partial<ReleaseSample> = {}): ReleaseSample => ({
  session_devices: 150,
  crash_devices: 3,
  sessions: 1500,
  crashes: 4,
  update_failures: 1,
  update_successes: 99,
  print_successes: 700,
  print_total: 1000,
  ...over,
})

function index(...extra: IndexedRelease[]): ReleaseIndex {
  return {
    generated_at: '2026-12-01T02:10:00Z',
    releases: [
      { version: '1.1.1', published_at: '2026-11-10T00:00:00Z', prerelease: false },
      { version: '1.1.2', published_at: STABLE_OUT, prerelease: false },
      ...extra,
    ],
  }
}

/** Compares every release with 1.1.1 using `samples(version, age)`, counting the calls. */
function source(idx: ReleaseIndex, samples: (version: string, age: number) => ReleaseSample = () => sample()) {
  const calls: string[] = []
  const src: ReleaseSource = {
    index: async () => idx,
    async compare(release, ageDays): Promise<ReleaseComparison | null> {
      const age = ageDays!
      calls.push(`${release.version}@${age}`)
      const a = samples(release.version, age)
      const b = sample()
      return { version: release.version, baseline: '1.1.1', age_days: age, windows: [], a, b, verdict: releaseVerdict(a, b) }
    },
  }
  return { src, calls }
}

interface Rig {
  deps: ReleaseRunDeps
  mailer: FakeMailer
  store: FakeStore
}

function rig(src: ReleaseSource | null): Rig {
  const mailer = new FakeMailer()
  const store = new FakeStore()
  return { deps: { releases: src, mailer, store, now: new Date(), dashboardUrl: URL }, mailer, store }
}

/** Runs the 14:00 release run on each day from `from` to `to` (inclusive, December). */
async function days(r: Rig, from: number, to: number) {
  const out = []
  for (let d = from; d <= to; d++) {
    out.push(await runRelease({ ...r.deps, now: new Date(`2026-12-${String(d).padStart(2, '0')}T14:00:00Z`) }, false))
  }
  return out
}

beforeEach(() => {
  vi.spyOn(console, 'warn').mockImplementation(() => {})
})

describe('release run', () => {
  it('emails a stable release at 24 h and at 72 h, each exactly once', async () => {
    const r = rig(source(index()).src)
    await days(r, 1, 12)
    expect(r.mailer.sent.map((m) => m.subject)).toEqual(['HelixScreen 1.1.2 at 24 h: OK', 'HelixScreen 1.1.2 at 72 h: OK'])
    expect((await loadState(r.store)).releaseMails).toEqual({ '1.1.2': { '1d': '2026-12-02', '3d': '2026-12-04' } })
  })

  it('freezes each age once and never rewrites it', async () => {
    const { src, calls } = source(index())
    const r = rig(src)
    await days(r, 1, 20)
    expect(calls).toEqual(['1.1.2@1', '1.1.2@3', '1.1.2@7', '1.1.2@14'])
    const frozen = JSON.parse(r.store.data.get(snapshotKey('1.1.2', 3))!) as ReleaseSnapshot
    expect(frozen.generated_at).toBe('2026-12-04T14:00:00.000Z')
    expect(frozen.age_days).toBe(3)
  })

  it('retries a failed send the next day, within the grace days', async () => {
    const r = rig(source(index()).src)
    r.mailer.failWith = new Error('resend down')
    const [day2] = await days(r, 2, 2)
    expect(day2.skipped).toEqual(['email 1.1.2 at 24 h: resend down'])
    r.mailer.failWith = null
    await days(r, 3, 3)
    expect(r.mailer.sent.map((m) => m.subject)).toEqual(['HelixScreen 1.1.2 at 24 h: OK'])
  })

  it('sends nothing for a release first seen past its grace days', async () => {
    const r = rig(source(index()).src)
    const [late] = await days(r, 12, 12)
    expect(r.mailer.sent).toEqual([])
    expect(late.snapshots).toEqual(['1d', '3d', '7d'].map((a) => snapshotKey('1.1.2', Number.parseInt(a))))
  })

  it('holds a too-early stable to its 72 h email, which goes out still too early', async () => {
    const r = rig(source(index(), () => sample({ session_devices: 12 })).src)
    const runs = await days(r, 1, 5)
    expect(runs[1].notSent).toEqual(['1.1.2 at 24 h: too early to call; the 72 h email follows'])
    expect(r.mailer.sent.map((m) => m.subject)).toEqual(['HelixScreen 1.1.2 at 72 h: TOO EARLY'])
  })

  it('emails a prerelease only at 72 h, and only with at least 20 devices', async () => {
    const beta = { version: '1.2.0-beta.1', published_at: '2026-12-01T20:00:00Z', prerelease: true }
    const many = rig(source(index(beta), (v) => (v === beta.version ? sample({ session_devices: 20 }) : sample())).src)
    await days(many, 1, 6)
    expect(many.mailer.sent.map((m) => m.subject).filter((s) => s.includes('beta'))).toEqual(['HelixScreen 1.2.0-beta.1 at 72 h: OK'])

    const few = rig(source(index(beta), (v) => (v === beta.version ? sample({ session_devices: 19 }) : sample())).src)
    const runs = await days(few, 1, 6)
    expect(few.mailer.sent.map((m) => m.subject).filter((s) => s.includes('beta'))).toEqual([])
    expect(runs.flatMap((x) => x.notSent)).toContain('1.2.0-beta.1 at 72 h: fewer than 20 devices run it')
  })

  it('names the worse metrics in a regressed subject', async () => {
    const r = rig(source(index(), (_v, age) => (age === 3 ? sample({ crash_devices: 14 }) : sample())).src)
    await days(r, 1, 5)
    expect(r.mailer.sent.map((m) => m.subject)).toEqual(['HelixScreen 1.1.2 at 24 h: OK', 'HelixScreen 1.1.2 at 72 h: REGRESSED: crash-free devices'])
  })

  it('computes at most its share of comparisons a run, youngest release first', async () => {
    const beta = { version: '1.2.0-beta.1', published_at: '2026-11-20T20:00:00Z', prerelease: true }
    const old = { version: '1.1.3', published_at: '2026-11-15T00:00:00Z', prerelease: false }
    const { src, calls } = source({ generated_at: '', releases: [...index().releases, old, beta] })
    const r = rig(src)
    const [first] = await days(r, 30, 30)
    expect(calls).toHaveLength(RELEASE_RUN_MAX_COMPARISONS)
    expect(calls.slice(0, 4)).toEqual(['1.2.0-beta.1@1', '1.2.0-beta.1@3', '1.2.0-beta.1@7', '1.2.0-beta.1@14'])
    expect(first.skipped).toHaveLength(2)
  })

  it('writes and sends nothing in a dry run, and still builds the emails', async () => {
    const r = rig(source(index()).src)
    const res = await runRelease({ ...r.deps, now: new Date('2026-12-04T14:00:00Z') }, true)
    expect(res.emails.map((m) => m.subject)).toEqual(['HelixScreen 1.1.2 at 24 h: OK', 'HelixScreen 1.1.2 at 72 h: OK'])
    expect(r.mailer.sent).toEqual([])
    expect(r.store.data.size).toBe(0)
  })

  it('does nothing, and says why, without a release index', async () => {
    const r = rig(null)
    const [res] = await days(r, 4, 4)
    expect(res.skipped).toEqual(['releases: no release index'])
    expect(r.store.data.size).toBe(0)
  })
})

describe('release email', () => {
  it('carries the same comparison in its text and HTML bodies', () => {
    const a = sample({ crash_devices: 14, p95_frame_ms: 31.5, p95_rss_kb: 92_160 })
    const b = sample({ p95_frame_ms: 30, p95_rss_kb: 90_112 })
    const snap: ReleaseSnapshot = {
      version: '1.1.2',
      baseline: '1.1.1',
      age_days: 3,
      windows: [],
      a,
      b,
      verdict: releaseVerdict(a, b),
      generated_at: '2026-12-04T14:00:00.000Z',
    }
    const email = releaseEmail(snap, URL)
    expect(email.subject).toBe('HelixScreen 1.1.2 at 72 h: REGRESSED: crash-free devices')
    expect(email.text).toMatchInlineSnapshot(`
      "HelixScreen 1.1.2 at 72 h: REGRESSED: crash-free devices

      1.1.2 against 1.1.1, each over its first 3 days: 150 devices against 150.

      Compared with the previous stable
      ---------------------------------
      - crash-free devices, 1.1.2 90.7%, 1.1.1 98.0%, Call WORSE (p = 0.005)
      - crashes per session, 1.1.2 0.003 per session, 1.1.1 0.003 per session, Call no change (p = 0.637)
      - update failure rate, 1.1.2 1.0%, 1.1.1 1.0%, Call no change (p = 0.751)
      - print success, 1.1.2 70.0%, 1.1.1 70.0%, Call no change (p = 0.519)
      - p95 frame time, 1.1.2 31.5 ms, 1.1.1 30.0 ms, Call no change
      - p95 memory, 1.1.2 90 MB, 1.1.1 88 MB, Call no change

      Compare on the dashboard: https://dash.test/releases?compare=1.1.2%2C1.1.1&age=3d"
    `)
    for (const fact of ['90.7%', '98.0%', 'WORSE (p = 0.005)', '31.5 ms', '88 MB', 'https://dash.test/releases?compare=1.1.2%2C1.1.1&amp;age=3d']) {
      expect(email.html).toContain(fact)
    }
  })
})
