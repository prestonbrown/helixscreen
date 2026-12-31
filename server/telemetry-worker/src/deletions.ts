// SPDX-License-Identifier: GPL-3.0-or-later
// Self-service deletion of one device's telemetry. A device asks with the two values only it
// holds (POST /v1/deletions), which leaves a pending marker; scripts/telemetry-deletions.py then
// removes the data through the admin endpoints here, and `finish` turns the marker into a done
// marker. While either marker exists, ingest stores nothing for that device.
//
// Who guarantees what about a deleted file: this worker checks the key is a raw event file, that
// its device tag does not name another device or several, and that the device has a pending
// request. It cannot open 1,000 files within its CPU budget, so the job proves that every event
// in each file it lists is that device's. A file holding other devices' events is rewritten one
// at a time, and there the worker removes the events itself.

import { deviceTag, isDeviceId, sha256Hex } from "../../shared/device";
import { registerKey, DONE_PREFIX, loadFirstSeen, FIRST_SEEN_KEY } from "./first_seen";
import { tallyKey } from "./flood_cap";
import { json } from "./http";
import { r2Store } from "./loop/ports";
import type { EventRecord } from "./schema";

export const PENDING_PREFIX = "deletions/pending/";
/** Requests waiting for the job at once; past it a new one is told to try later. */
export const MAX_PENDING = 1000;
/** Bytes of a request body that are read. */
export const MAX_REQUEST_BYTES = 512;
/** Event files one delete call may name (R2 takes 1,000 keys in one delete). */
export const MAX_DELETE_KEYS = 1000;
/** Days a done marker keeps refusing a device's events. */
export const DONE_KEEP_DAYS = 365;
/** A request older than this is reported by the daily alert run. */
export const STUCK_AFTER_DAYS = 7;
/** Days of error tallies `finish` removes, today included. */
const TALLY_DAYS_REMOVED = 7;

const DAY_MS = 86_400_000;

/** A raw event file: events/YYYY/MM/DD/<epochMs>-<random>[-<device tag or "mixed">].json */
const EVENT_KEY_RE = /^events\/\d{4}\/\d{2}\/\d{2}\/\d{10,14}-[0-9a-f]{6}(?:-([0-9a-f]{16}|mixed))?\.json$/;

export interface DeletionEnv {
  TELEMETRY_BUCKET: R2Bucket;
  INGEST_API_KEY: string;
  ADMIN_API_KEY: string;
  /** Requests and deletes are refused unless this is exactly "true". */
  DELETIONS_ENABLED?: string;
  DELETIONS_LIMITER: { limit(options: { key: string }): Promise<{ success: boolean }> };
}

export const pendingKey = (deviceId: string): string => `${PENDING_PREFIX}${deviceId}.json`;

/** Done markers are named by the same one-way hash the first-seen register uses. */
export const doneKey = async (deviceId: string): Promise<string> => `${DONE_PREFIX}${await registerKey(deviceId)}.json`;

/** What the client computes as its device id from the values it sends. */
export const deviceIdFrom = (uuidHash: string, salt: string): Promise<string> => sha256Hex(uuidHash + salt);

const shortId = async (deviceId: string): Promise<string> => (await deviceTag(deviceId)).slice(0, 8);

/** What the request limit counts: the address, or an IPv6 caller's /64, which one home holds whole. */
export function limiterKey(address: string): string {
  if (!address.includes(":") || address.includes(".")) return address;
  const [head, tail] = address.split("::");
  const groups = head ? head.split(":") : [];
  if (tail !== undefined) {
    const rest = tail ? tail.split(":") : [];
    while (groups.length + rest.length < 8) groups.push("0");
    groups.push(...rest);
  }
  return groups.slice(0, 4).map((g) => parseInt(g, 16).toString(16)).join(":");
}

const log = (line: string): void => console.log(`${new Date().toISOString()} [deletions] ${line}`);

/** The body's text, or null when it is over `limit` bytes, whatever Content-Length says. */
async function readCapped(request: Request, limit: number): Promise<string | null> {
  if (!request.body) return "";
  const reader = request.body.getReader();
  const chunks: Uint8Array[] = [];
  let size = 0;
  for (;;) {
    const { done, value } = await reader.read();
    if (done) break;
    size += value.byteLength;
    if (size > limit) {
      await reader.cancel();
      return null;
    }
    chunks.push(value);
  }
  return new Blob(chunks).text();
}

function parseObject(text: string): Record<string, unknown> | null {
  try {
    const v: unknown = JSON.parse(text);
    return typeof v === "object" && v !== null && !Array.isArray(v) ? (v as Record<string, unknown>) : null;
  } catch {
    return null;
  }
}

/** True when the first-seen register holds the device. */
async function isRegistered(bucket: R2Bucket, deviceId: string): Promise<boolean> {
  const register = await loadFirstSeen(r2Store(bucket));
  return register !== null && (await registerKey(deviceId)) in register.devices;
}

/** POST /v1/deletions: the same answer whether or not the device has any data. */
async function requestDeletion(request: Request, env: DeletionEnv): Promise<Response> {
  if (!env.INGEST_API_KEY || request.headers.get("x-api-key") !== env.INGEST_API_KEY) {
    return json({ error: "Unauthorized" }, 401);
  }
  if (env.DELETIONS_ENABLED !== "true") return json({ error: "Deletion is not available, try later" }, 503);
  const clientIP = request.headers.get("CF-Connecting-IP") || "unknown";
  if (!(await env.DELETIONS_LIMITER.limit({ key: limiterKey(clientIP) })).success) {
    return json({ error: "Rate limit exceeded" }, 429);
  }

  const text = await readCapped(request, MAX_REQUEST_BYTES);
  if (text === null) return json({ error: "Body too large" }, 413);
  const body = parseObject(text);
  const { uuid_hash: uuidHash, salt, ...extra } = body ?? {};
  if (
    typeof uuidHash !== "string" ||
    !/^[0-9a-f]{64}$/.test(uuidHash) ||
    typeof salt !== "string" ||
    !/^[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}$/.test(salt) ||
    Object.keys(extra).length > 0
  ) {
    return json({ error: "Body must be exactly uuid_hash and salt" }, 400);
  }

  const deviceId = await deviceIdFrom(uuidHash, salt);
  const key = pendingKey(deviceId);
  // One listing answers both questions: is it already waiting, and is there room.
  const waiting = await env.TELEMETRY_BUCKET.list({ prefix: PENDING_PREFIX, limit: MAX_PENDING });
  // A repeat keeps the first request's time, which the stuck-request alert reads.
  if (!waiting.objects.some((o) => o.key === key)) {
    // A full queue still takes a device the fleet knows: only the holder of its uuid hash and
    // salt can produce its id, so made-up requests cannot keep real ones out.
    const full = waiting.truncated || waiting.objects.length >= MAX_PENDING;
    if (full && !(await isRegistered(env.TELEMETRY_BUCKET, deviceId))) {
      return json({ error: "Too many pending requests, try later" }, 429);
    }
    await env.TELEMETRY_BUCKET.put(key, JSON.stringify({ requested_at: new Date().toISOString() }), {
      httpMetadata: { contentType: "application/json" },
    });
    log(`request accepted for ${await shortId(deviceId)}`);
  }
  return json({ status: "accepted" }, 202);
}

async function listPending(env: DeletionEnv): Promise<Response> {
  const page = await env.TELEMETRY_BUCKET.list({ prefix: PENDING_PREFIX, limit: MAX_PENDING });
  const pending = page.objects
    .map((o) => ({ device_id: o.key.slice(PENDING_PREFIX.length, -".json".length), requested_at: o.uploaded.toISOString() }))
    .filter((p) => isDeviceId(p.device_id));
  return json({ pending, truncated: page.truncated });
}

async function deleteFiles(env: DeletionEnv, deviceId: string, keys: unknown): Promise<Response> {
  if (!Array.isArray(keys) || keys.length === 0 || keys.length > MAX_DELETE_KEYS) {
    return json({ error: `keys must list 1-${MAX_DELETE_KEYS} event files` }, 400);
  }
  const tag = await deviceTag(deviceId);
  for (const key of keys) {
    const match = typeof key === "string" ? EVENT_KEY_RE.exec(key) : null;
    // One bad key refuses the whole call: nothing is deleted on a caller that is confused.
    if (!match || (match[1] !== undefined && match[1] !== tag)) {
      return json({ error: "Every key must be an event file of this device alone", key: String(key) }, 400);
    }
  }
  if (!(await env.TELEMETRY_BUCKET.head(pendingKey(deviceId)))) return json({ error: "No pending request" }, 409);
  await env.TELEMETRY_BUCKET.delete(keys as string[]);
  log(`deleted ${keys.length} event files for ${await shortId(deviceId)}`);
  return json({ deleted: keys.length });
}

async function rewriteFile(env: DeletionEnv, deviceId: string, key: unknown): Promise<Response> {
  if (typeof key !== "string" || !EVENT_KEY_RE.test(key)) return json({ error: "Invalid event file key" }, 400);
  if (!(await env.TELEMETRY_BUCKET.head(pendingKey(deviceId)))) return json({ error: "No pending request" }, 409);
  const obj = await env.TELEMETRY_BUCKET.get(key);
  if (!obj) return json({ removed: 0, remaining: 0 });
  let events: unknown;
  try {
    events = JSON.parse(await obj.text());
  } catch {
    events = null;
  }
  if (!Array.isArray(events)) return json({ error: "File is not an event array" }, 422);
  const kept = events.filter((e) => (e as EventRecord | null)?.device_id !== deviceId);
  const removed = events.length - kept.length;
  if (removed > 0) {
    if (kept.length === 0) await env.TELEMETRY_BUCKET.delete(key);
    else {
      await env.TELEMETRY_BUCKET.put(key, JSON.stringify(kept), { httpMetadata: { contentType: "application/json" } });
    }
    log(`removed ${removed} events of ${await shortId(deviceId)} from ${key}, ${kept.length} left`);
  }
  return json({ removed, remaining: kept.length });
}

/**
 * Writes the done marker, removes the device's first-seen entry and error tallies, and removes
 * the pending marker last: stopping after any step leaves a request that a repeat completes.
 * A device with no files, no bundles and no register entry gets no done marker: there is
 * nothing to keep away, and made-up requests would otherwise leave one each.
 */
async function finishDeletion(env: DeletionEnv, deviceId: string, foundNothing: boolean, now: Date): Promise<Response> {
  const bucket = env.TELEMETRY_BUCKET;
  const done = await doneKey(deviceId);
  if (!(await bucket.head(pendingKey(deviceId)))) {
    return (await bucket.head(done)) ? json({ status: "done" }) : json({ error: "No pending request" }, 409);
  }

  const store = r2Store(bucket);
  const register = await loadFirstSeen(store);
  const entry = await registerKey(deviceId);
  const registered = register !== null && entry in register.devices;
  // Before the register entry goes: a repeat after a stop must still know to mark the device.
  if (!foundNothing || registered) {
    await bucket.put(done, JSON.stringify({ finished_at: now.toISOString() }), {
      httpMetadata: { contentType: "application/json" },
    });
  }
  if (register && registered) {
    delete register.devices[entry];
    await store.put(FIRST_SEEN_KEY, JSON.stringify(register));
  }
  await bucket.delete(
    Array.from({ length: TALLY_DAYS_REMOVED }, (_, i) =>
      tallyKey(new Date(now.getTime() - i * DAY_MS).toISOString().slice(0, 10), deviceId),
    ),
  );
  await bucket.delete(pendingKey(deviceId));
  log(`finished ${await shortId(deviceId)}`);
  return json({ status: "done" });
}

/** True for the paths handleDeletions answers. */
export function isDeletionPath(pathname: string): boolean {
  return pathname === "/v1/deletions" || pathname === "/v1/admin/deletions" || pathname.startsWith("/v1/admin/deletions/");
}

export async function handleDeletions(request: Request, env: DeletionEnv, pathname: string): Promise<Response> {
  if (pathname === "/v1/deletions") {
    return request.method === "POST" ? requestDeletion(request, env) : json({ error: "Method not allowed" }, 405);
  }

  if (!env.ADMIN_API_KEY || request.headers.get("x-api-key") !== env.ADMIN_API_KEY) {
    return json({ error: "Unauthorized" }, 401);
  }
  if (pathname === "/v1/admin/deletions" && request.method === "GET") return listPending(env);
  if (request.method !== "POST") return json({ error: "Not found" }, 404);
  if (env.DELETIONS_ENABLED !== "true") return json({ error: "Deletion is switched off" }, 503);

  const body = parseObject(await request.text());
  const deviceId = body?.device_id;
  if (!body || typeof deviceId !== "string" || !isDeviceId(deviceId)) return json({ error: "Invalid device_id" }, 400);
  switch (pathname.slice("/v1/admin/deletions/".length)) {
    case "delete":
      return deleteFiles(env, deviceId, body.keys);
    case "rewrite":
      return rewriteFile(env, deviceId, body.key);
    case "finish":
      return finishDeletion(env, deviceId, body.found_nothing === true, new Date());
    default:
      return json({ error: "Not found" }, 404);
  }
}

/**
 * The events of a batch that may be stored: those of a device with a deletion pending or done
 * are left out. A marker that cannot be read rejects, so nothing is stored and the sender
 * tries again: a finished device is never looked at again.
 */
export async function dropDeletedDevices(events: EventRecord[], bucket: R2Bucket): Promise<EventRecord[]> {
  const ids = [...new Set(events.map((e) => String(e.device_id)).filter(isDeviceId))];
  const gone = new Set<string>();
  await Promise.all(
    ids.map(async (id) => {
      if ((await bucket.head(pendingKey(id))) || (await bucket.head(await doneKey(id)))) gone.add(id);
    }),
  );
  return gone.size ? events.filter((e) => !gone.has(String(e.device_id))) : events;
}

/** The tag a raw event file is named with: its one device's, or "mixed". */
export async function batchTag(events: EventRecord[]): Promise<string> {
  const ids = new Set(events.map((e) => String(e.device_id)));
  return ids.size === 1 ? deviceTag([...ids][0]) : "mixed";
}

/** Deletes done markers written more than DONE_KEEP_DAYS ago. Returns how many. */
export async function purgeOldDoneMarkers(bucket: Pick<R2Bucket, "list" | "delete">, now: Date): Promise<number> {
  const cutoff = now.getTime() - DONE_KEEP_DAYS * DAY_MS;
  let deleted = 0;
  let cursor: string | undefined;
  do {
    const page = await bucket.list({ prefix: DONE_PREFIX, cursor });
    const stale = page.objects.filter((o) => o.uploaded.getTime() < cutoff).map((o) => o.key);
    if (stale.length > 0) {
      await bucket.delete(stale);
      deleted += stale.length;
    }
    cursor = page.truncated ? page.cursor : undefined;
  } while (cursor);
  return deleted;
}

export interface StuckDeletions {
  count: number;
  oldestDays: number;
}

/** Pending requests that have waited more than STUCK_AFTER_DAYS. */
export async function stuckDeletions(bucket: Pick<R2Bucket, "list">, now: Date): Promise<StuckDeletions> {
  const page = await bucket.list({ prefix: PENDING_PREFIX, limit: MAX_PENDING });
  const ages = page.objects.map((o) => (now.getTime() - o.uploaded.getTime()) / DAY_MS).filter((d) => d > STUCK_AFTER_DAYS);
  return { count: ages.length, oldestDays: Math.floor(Math.max(0, ...ages)) };
}
