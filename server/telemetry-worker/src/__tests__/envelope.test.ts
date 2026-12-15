// SPDX-License-Identifier: GPL-3.0-or-later
import { describe, expect, it } from "vitest";
import { fillEnvelopeFromBatch } from "../envelope";
import type { EventRecord } from "../schema";

const A = "a".repeat(64);
const B = "b".repeat(64);

// A pre-envelope error report: no app_version, no app_platform.
const bareError = (device_id: string): EventRecord => ({
  schema_version: 2,
  event: "error_encountered",
  device_id,
  category: "ui",
  code: "subject_type_mismatch",
});

const snapshot = (device_id: string, app_version: string, app_platform: string): EventRecord => ({
  schema_version: 2,
  event: "memory_snapshot",
  device_id,
  app_version,
  app_platform,
});

describe("fillEnvelopeFromBatch", () => {
  it("gives a bare event the version and platform its device's other events carry", () => {
    const [error] = fillEnvelopeFromBatch([bareError(A), snapshot(A, "0.99.118", "creator5")]);
    expect(error.app_version).toBe("0.99.118");
    expect(error.app_platform).toBe("creator5");
  });

  it("reads a session's app section", () => {
    const session: EventRecord = { event: "session", device_id: A, app: { version: "1.0.4", platform: "pi" } };
    const [error] = fillEnvelopeFromBatch([bareError(A), session]);
    expect(error.app_version).toBe("1.0.4");
    expect(error.app_platform).toBe("pi");
  });

  it("borrows only from the same device", () => {
    const [error] = fillEnvelopeFromBatch([bareError(A), snapshot(B, "1.0.4", "pi")]);
    expect(error.app_version).toBeUndefined();
    expect(error.app_platform).toBeUndefined();
  });

  it("borrows nothing when the device's events name two versions", () => {
    const [error] = fillEnvelopeFromBatch([
      bareError(A),
      snapshot(A, "1.0.4", "pi"),
      snapshot(A, "1.0.5", "pi"),
    ]);
    expect(error.app_version).toBeUndefined();
    // The platform still agrees, so it is filled on its own.
    expect(error.app_platform).toBe("pi");
  });

  it("keeps an event's own values", () => {
    const own = { ...bareError(A), app_version: "1.1.3", app_platform: "k2" };
    const [error] = fillEnvelopeFromBatch([own, snapshot(A, "1.0.4", "pi")]);
    expect(error.app_version).toBe("1.1.3");
    expect(error.app_platform).toBe("k2");
  });

  it("neither lends nor borrows for crash and update events", () => {
    const crash: EventRecord = { event: "crash", device_id: A, app_version: "1.0.2" };
    const update: EventRecord = { event: "update_failed", device_id: A, version: "1.0.5" };
    const [error, , filledUpdate] = fillEnvelopeFromBatch([bareError(A), crash, update, snapshot(A, "1.0.4", "pi")]);
    expect(error.app_version).toBe("1.0.4");
    expect(filledUpdate.app_version).toBeUndefined();
  });

  it("leaves the caller's events unchanged", () => {
    const events = [bareError(A), snapshot(A, "1.0.4", "pi")];
    fillEnvelopeFromBatch(events);
    expect(events[0].app_version).toBeUndefined();
  });
});
