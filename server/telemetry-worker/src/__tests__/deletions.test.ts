// SPDX-License-Identifier: GPL-3.0-or-later
// Self-service deletion: what a request accepts, what ingest then refuses, and what the admin
// endpoints will and will not remove.

import { describe, it, expect, vi, beforeEach } from "vitest";
import worker from "../index";
import { deviceIdFrom, doneKey, limiterKey, pendingKey, purgeOldDoneMarkers, stuckDeletions } from "../deletions";
import { deviceTag } from "../../../shared/device";
import { registerKey, updateFirstSeen, FIRST_SEEN_KEY } from "../first_seen";
import { r2Store } from "../loop/ports";
import { runLoop, type LoopDeps } from "../loop/run";

vi.mock("../queries", async (importOriginal) => ({
  ...((await importOriginal()) as Record<string, unknown>),
  executeQuery: vi.fn(),
}));
import { executeQuery } from "../queries";

// Shared with the app and the Python job; the id is sha256sum's, not this code's.
const SALT = "66666666-7777-4888-8999-aaaaaaaaaaaa";
const UUID_HASH = "cf4c4732fd3b8f8a55b60871950a2f22c893ea7afd75d2146826534e3f67cc49";
const DEVICE = "5bf9f4b3d98cb33a5ebe525a345f3fd2ea295b6d2c23b29eeb04f1139289ef96";
const OTHER = "b".repeat(64);

function bucket() {
  const objects = new Map<string, { body: string; uploaded: Date }>();
  const wrap = (key: string) => {
    const o = objects.get(key);
    return o ? { key, uploaded: o.uploaded, text: async () => o.body } : null;
  };
  return {
    objects,
    async get(key: string) {
      return wrap(key);
    },
    async head(key: string) {
      return wrap(key);
    },
    async put(key: string, body: string) {
      objects.set(key, { body, uploaded: new Date() });
    },
    async delete(keys: string | string[]) {
      for (const k of [keys].flat()) objects.delete(k);
    },
    async list({ prefix = "", limit = 1000 }: { prefix?: string; limit?: number } = {}) {
      const all = [...objects].filter(([k]) => k.startsWith(prefix));
      return {
        objects: all.slice(0, limit).map(([key, o]) => ({ key, uploaded: o.uploaded })),
        truncated: all.length > limit,
      };
    },
  };
}

type Bucket = ReturnType<typeof bucket>;

function env(over: Record<string, unknown> = {}) {
  const points: { indexes?: string[]; blobs?: string[] }[] = [];
  return {
    INGEST_API_KEY: "ingest",
    ADMIN_API_KEY: "admin",
    DELETIONS_ENABLED: "true",
    TELEMETRY_BUCKET: bucket(),
    INGEST_LIMITER: { limit: async () => ({ success: true }) },
    DELETIONS_LIMITER: { limit: async () => ({ success: true }) },
    TELEMETRY_ANALYTICS: { writeDataPoint: (p: { blobs?: string[] }) => points.push(p) },
    CLOUDFLARE_ACCOUNT_ID: "acct",
    points,
    ...over,
  };
}
type TestEnv = ReturnType<typeof env>;

const call = (e: TestEnv, path: string, init: RequestInit) =>
  worker.fetch(new Request(`https://telemetry.helixscreen.org${path}`, init), e as never);
const post = (e: TestEnv, path: string, body: unknown, key = "admin") =>
  call(e, path, {
    method: "POST",
    headers: { "Content-Type": "application/json", "X-API-Key": key },
    body: typeof body === "string" ? body : JSON.stringify(body),
  });
const ask = (e: TestEnv, body: unknown = { uuid_hash: UUID_HASH, salt: SALT }) => post(e, "/v1/deletions", body, "ingest");

const event = (device_id: string) => ({ schema_version: 2, event: "session", device_id, timestamp: "2026-12-30T00:00:00Z" });
const file = (n: number, tag?: string) => `events/2026/12/30/179860000000${n}-abcdef${tag ? `-${tag}` : ""}.json`;
const keysOf = (b: Bucket, prefix: string) => [...b.objects.keys()].filter((k) => k.startsWith(prefix)).sort();

beforeEach(() => {
  vi.spyOn(console, "log").mockImplementation(() => {});
});

describe("deletion request", () => {
  it("computes the device id itself and marks it pending", async () => {
    expect(await deviceIdFrom(UUID_HASH, SALT)).toBe(DEVICE);
    const e = env();
    expect((await ask(e)).status).toBe(202);
    expect(keysOf(e.TELEMETRY_BUCKET, "deletions/")).toEqual([`deletions/pending/${DEVICE}.json`]);
  });

  it("answers an unknown device exactly as a known one, and a repeat keeps the first time", async () => {
    const e = env();
    await e.TELEMETRY_BUCKET.put(file(1), JSON.stringify([event(DEVICE)]));
    const known = await ask(e);
    const first = e.TELEMETRY_BUCKET.objects.get(pendingKey(DEVICE));
    const unknown = await ask(e, { uuid_hash: "0".repeat(64), salt: SALT });
    const repeat = await ask(e);
    expect([known.status, unknown.status, repeat.status]).toEqual([202, 202, 202]);
    expect(await known.text()).toBe(await unknown.text());
    expect(e.TELEMETRY_BUCKET.objects.get(pendingKey(DEVICE))).toBe(first);
  });

  it("refuses every other body shape, a device_id above all", async () => {
    const e = env();
    const good = { uuid_hash: UUID_HASH, salt: SALT };
    for (const body of [
      { device_id: DEVICE },
      { ...good, device_id: DEVICE },
      { ...good, uuid_hash: UUID_HASH.toUpperCase() },
      { ...good, salt: "nope" },
      { uuid_hash: UUID_HASH },
      [good],
      "{",
    ]) {
      expect((await ask(e, body)).status).toBe(400);
    }
    expect(e.TELEMETRY_BUCKET.objects.size).toBe(0);
  });

  it("stops reading past 512 bytes whatever the length header says", async () => {
    const e = env();
    const big = new TextEncoder().encode(JSON.stringify({ uuid_hash: UUID_HASH, salt: SALT }).padEnd(600, " "));
    const stream = new ReadableStream({
      start(c) {
        c.enqueue(big);
        c.close();
      },
    });
    const res = await call(e, "/v1/deletions", {
      method: "POST",
      headers: { "X-API-Key": "ingest", "Content-Length": "10" },
      body: stream,
      duplex: "half",
    } as RequestInit);
    expect(res.status).toBe(413);
    expect(e.TELEMETRY_BUCKET.objects.size).toBe(0);
  });

  it("refuses a new device once 1,000 wait, not one already waiting", async () => {
    const e = env();
    for (let i = 0; i < 999; i++) await e.TELEMETRY_BUCKET.put(pendingKey(i.toString(16).padStart(64, "0")), "{}");
    expect((await ask(e)).status).toBe(202);
    expect((await ask(e, { uuid_hash: "1".repeat(64), salt: SALT })).status).toBe(429);
    expect((await ask(e)).status).toBe(202);
    const known = await deviceIdFrom("2".repeat(64), SALT);
    await e.TELEMETRY_BUCKET.put(FIRST_SEEN_KEY, JSON.stringify({ devices: { [await registerKey(known)]: [] } }));
    expect((await ask(e, { uuid_hash: "2".repeat(64), salt: SALT })).status).toBe(202);
    expect([limiterKey("2001:db8:1:2:aaaa::1"), limiterKey("2001:0DB8:1:2::"), limiterKey("10.0.0.1")]).toEqual([
      "2001:db8:1:2",
      "2001:db8:1:2",
      "10.0.0.1",
    ]);
  });

  it("is refused, with the admin deletes, unless switched on", async () => {
    const e = env({ DELETIONS_ENABLED: "false" });
    await e.TELEMETRY_BUCKET.put(file(1), "[]");
    await e.TELEMETRY_BUCKET.put(pendingKey(DEVICE), "{}");
    expect((await ask(e)).status).toBe(503);
    for (const [path, body] of [
      ["delete", { device_id: DEVICE, keys: [file(1)] }],
      ["rewrite", { device_id: DEVICE, key: file(1) }],
      ["finish", { device_id: DEVICE }],
    ] as const) {
      expect((await post(e, `/v1/admin/deletions/${path}`, body)).status).toBe(503);
    }
    expect(e.TELEMETRY_BUCKET.objects.size).toBe(2);
  });
});

describe("ingest after a request", () => {
  it("stores nothing for a pending or done device, keeping the rest of the batch", async () => {
    const e = env();
    await ask(e);
    const gone = "c".repeat(64);
    await e.TELEMETRY_BUCKET.put(await doneKey(gone), "{}");
    const res = await post(e, "/v1/events", [event(DEVICE), event(OTHER), event(gone)], "ingest");
    expect(res.status).toBe(200);
    const [key] = keysOf(e.TELEMETRY_BUCKET, "events/");
    expect(JSON.parse(e.TELEMETRY_BUCKET.objects.get(key)!.body)).toEqual([event(OTHER)]);
    expect(key.endsWith(`-${await deviceTag(OTHER)}.json`)).toBe(true);
    expect(JSON.stringify(e.points)).not.toContain(DEVICE);
    expect((await post(e, "/v1/events", [event(DEVICE)], "ingest")).status).toBe(200);
    expect(keysOf(e.TELEMETRY_BUCKET, "events/")).toHaveLength(1);
  });

  it("stores nothing when a marker cannot be read, and tags a mixed batch", async () => {
    const e = env();
    const head = e.TELEMETRY_BUCKET.head;
    e.TELEMETRY_BUCKET.head = async () => {
      throw new Error("R2 down");
    };
    expect((await post(e, "/v1/events", [event(DEVICE), event(OTHER)], "ingest")).status).toBe(500);
    expect(e.TELEMETRY_BUCKET.objects.size).toBe(0);
    e.TELEMETRY_BUCKET.head = head;
    expect((await post(e, "/v1/events", [event(DEVICE), event(OTHER)], "ingest")).status).toBe(200);
    const [key] = keysOf(e.TELEMETRY_BUCKET, "events/");
    expect(key.endsWith("-mixed.json")).toBe(true);
    expect(JSON.parse(e.TELEMETRY_BUCKET.objects.get(key)!.body)).toHaveLength(2);
  });
});

describe("admin deletion", () => {
  it("deletes only event files that could be this device's alone, all or nothing", async () => {
    const e = env();
    const mine = file(1, await deviceTag(DEVICE));
    const untagged = file(2);
    const others = [file(3, await deviceTag(OTHER)), file(4, "mixed"), "fleet/first_seen.json", "cdn/x.json"];
    for (const k of [mine, untagged, ...others]) await e.TELEMETRY_BUCKET.put(k, "[]");
    const del = (keys: string[]) => post(e, "/v1/admin/deletions/delete", { device_id: DEVICE, keys });

    expect((await del([mine])).status).toBe(409); // no pending request
    await e.TELEMETRY_BUCKET.put(pendingKey(DEVICE), "{}");
    for (const bad of [...others, "events/../cdn/x.json"]) expect((await del([mine, bad])).status).toBe(400);
    expect(e.TELEMETRY_BUCKET.objects.size).toBe(7);
    expect((await post(e, "/v1/admin/deletions/delete", { device_id: DEVICE, keys: [mine] }, "ingest")).status).toBe(401);

    expect((await del([mine, untagged])).status).toBe(200);
    expect(e.TELEMETRY_BUCKET.objects.has(mine) || e.TELEMETRY_BUCKET.objects.has(untagged)).toBe(false);
  });

  it("rewrites a mixed file without the device's events", async () => {
    const e = env();
    const key = file(1, "mixed");
    await e.TELEMETRY_BUCKET.put(key, JSON.stringify([event(DEVICE), event(OTHER), event(DEVICE)]));
    await e.TELEMETRY_BUCKET.put(pendingKey(DEVICE), "{}");
    const res = await post(e, "/v1/admin/deletions/rewrite", { device_id: DEVICE, key });
    expect(await res.json()).toEqual({ removed: 2, remaining: 1 });
    expect(JSON.parse(e.TELEMETRY_BUCKET.objects.get(key)!.body)).toEqual([event(OTHER)]);
  });

  it("finishes: register entry and tallies gone, done marker kept, and a half-run repeats", async () => {
    const e = env();
    const b = e.TELEMETRY_BUCKET;
    const mine = await registerKey(DEVICE);
    const theirs = await registerKey(OTHER);
    const days: [string, string] = ["2026-12-01", "2026-12-29"];
    await b.put(FIRST_SEEN_KEY, JSON.stringify({ since: days[0], updated: days[1], devices: { [mine]: days, [theirs]: days } }));
    const today = new Date().toISOString().slice(0, 10);
    await b.put(`caps/errors/${today}/${DEVICE}.json`, "{}");
    await b.put(`caps/errors/${today}/${OTHER}.json`, "{}");
    await b.put(pendingKey(DEVICE), "{}");
    const finish = () => post(e, "/v1/admin/deletions/finish", { device_id: DEVICE });

    const put = b.put.bind(b);
    b.put = async (key: string, body: string) => {
      if (key.startsWith("deletions/done/")) throw new Error("crash");
      await put(key, body);
    };
    await expect(finish()).rejects.toThrow("crash");
    expect(b.objects.has(pendingKey(DEVICE))).toBe(true);
    b.put = put;

    expect((await finish()).status).toBe(200);
    expect((await finish()).status).toBe(200);
    expect(keysOf(b, "deletions/")).toEqual([await doneKey(DEVICE)]);
    expect(Object.keys(JSON.parse(b.objects.get(FIRST_SEEN_KEY)!.body).devices)).toEqual([theirs]);
    expect(keysOf(b, "caps/")).toEqual([`caps/errors/${today}/${OTHER}.json`]);
  });

  it("does not bring a deleted device back when the register is rebuilt", async () => {
    const b = bucket();
    const mine = await registerKey(DEVICE);
    const theirs = await registerKey(OTHER);
    await b.put(FIRST_SEEN_KEY, JSON.stringify({ since: "2026-12-01", updated: "2026-12-29", devices: { [mine]: ["2026-12-01", "2026-12-29"] } }));
    await b.put(await doneKey(DEVICE), "{}");
    vi.mocked(executeQuery).mockResolvedValue({
      data: [DEVICE, OTHER].map((device) => ({ device, first_day: "2026-12-29", last_day: "2026-12-30" })),
    });
    const next = await updateFirstSeen(r2Store(b as never), { accountId: "a", apiToken: "t" }, new Date("2026-12-30T02:10:00Z"));
    expect(Object.keys(next.devices)).toEqual([theirs]);
  });

  it("expires done markers after 365 days and counts requests waiting over 7", async () => {
    const b = bucket();
    const now = new Date("2026-12-30T12:00:00Z");
    const ago = (days: number) => new Date(now.getTime() - days * 86_400_000);
    for (const [key, days] of [
      ["deletions/done/old.json", 366],
      ["deletions/done/new.json", 364],
      [pendingKey(DEVICE), 9],
      [pendingKey(OTHER), 6],
    ] as const) {
      b.objects.set(key, { body: "{}", uploaded: ago(days) });
    }
    expect(await stuckDeletions(b as never, now)).toEqual({ count: 1, oldestDays: 9 });
    await purgeOldDoneMarkers(b as never, now);
    expect(keysOf(b, "deletions/done/")).toEqual(["deletions/done/new.json"]);
  });

  it("alerts in the daily run when requests are stuck", async () => {
    const run = (count: number) =>
      runLoop(
        "daily",
        {
          health: async () => ({ crash_clusters: [], errors: [], data_health: [], releases: [] }),
          updateGroups: async () => [],
          releasedVersions: null,
          stuckDeletions: async () => ({ count, oldestDays: 9 }),
          tracker: null,
          mailer: null,
          store: r2Store(bucket() as never),
          now: new Date("2026-12-30T13:00:00Z"),
          dashboardUrl: "",
        } as unknown as LoopDeps,
        true,
      );
    expect((await run(2)).email?.subject).toContain("1 new");
    expect((await run(0)).email).toBeUndefined();
  });
});
