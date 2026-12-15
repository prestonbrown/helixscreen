// SPDX-License-Identifier: GPL-3.0-or-later
// Clients before 1.1.0-beta.9 stamp the app version and platform on only some
// events: error_encountered, connection_stability, print_outcome and others
// arrive without them. The same upload nearly always carries another event of
// that device that has them, so the dashboards' copy borrows the value from it.
// R2 keeps each event as the client sent it.

import type { EventRecord } from "./schema";

/** Envelope fields an event borrows from its upload, and where a client may carry each. */
const BORROWED = [
  { field: "app_version", nestedKey: "version" },
  { field: "app_platform", nestedKey: "platform" },
] as const;

/**
 * Events whose version is not the sender's running build: a crash names the build that
 * crashed, and an update event the builds it moved between. They neither lend nor borrow.
 */
const OWN_VERSION_EVENTS: ReadonlySet<string> = new Set(["crash", "update_failed", "update_success"]);

/** The event's own value for an envelope field, or undefined when it carries none. */
function ownValue(e: EventRecord, field: string, nestedKey: string): string | undefined {
  const app = e.app;
  const fromApp =
    app !== null && typeof app === "object" ? (app as Record<string, unknown>)[nestedKey] : undefined;
  for (const v of [e[field], fromApp]) {
    if (typeof v === "string" && v !== "") return v;
  }
  return undefined;
}

/**
 * `events` with each event that lacks app_version or app_platform given the value every other
 * event of its device in the batch agrees on. A device whose events name two values (an upload
 * that spans an update) lends neither. Events that need nothing are returned as they are.
 */
export function fillEnvelopeFromBatch(events: readonly EventRecord[]): EventRecord[] {
  // device -> field -> the values its events carry
  const seen = new Map<string, Map<string, Set<string>>>();
  for (const e of events) {
    if (OWN_VERSION_EVENTS.has(String(e.event)) || typeof e.device_id !== "string") continue;
    let fields = seen.get(e.device_id);
    if (!fields) seen.set(e.device_id, (fields = new Map()));
    for (const { field, nestedKey } of BORROWED) {
      const v = ownValue(e, field, nestedKey);
      if (v === undefined) continue;
      let values = fields.get(field);
      if (!values) fields.set(field, (values = new Set()));
      values.add(v);
    }
  }

  return events.map((e) => {
    if (OWN_VERSION_EVENTS.has(String(e.event)) || typeof e.device_id !== "string") return e;
    let out = e;
    for (const { field, nestedKey } of BORROWED) {
      if (ownValue(e, field, nestedKey) !== undefined) continue;
      const values = seen.get(e.device_id)?.get(field);
      if (values?.size !== 1) continue;
      if (out === e) out = { ...e };
      out[field] = values.values().next().value;
    }
    return out;
  });
}
