// SPDX-License-Identifier: GPL-3.0-or-later
import { describe, it, expect } from "vitest";
import { buildDevicePage, isDeviceId } from "../devices";
import { deviceQueries } from "../queries";
import { EVENT_FANOUT, col } from "../schema";

const ID = "a".repeat(32) + "0123456789abcdef".repeat(2);

describe("isDeviceId", () => {
  it("accepts 64 lowercase hex characters", () => {
    expect(isDeviceId(ID)).toBe(true);
  });
  it.each([
    ["uppercase", ID.toUpperCase().replace(/0X/, "0x")],
    ["63 chars", ID.slice(1)],
    ["65 chars", ID + "a"],
    ["empty", ""],
    ["injection", "abc' OR 1=1"],
    ["trailing newline", ID + "\n"],
  ])("rejects %s", (_n, id) => {
    expect(isDeviceId(id)).toBe(false);
  });
});

describe("device_id slot", () => {
  it("is blob1 for every event kind, the slot deviceQueries filters on", () => {
    for (const kinds of Object.values(EVENT_FANOUT)) {
      for (const k of kinds) expect(col(k, "device_id")).toBe("blob1");
    }
  });
});

describe("deviceQueries", () => {
  it("throws on a bad id", () => {
    expect(() => deviceQueries("abc' OR 1=1")).toThrow();
    expect(() => deviceQueries(ID.toUpperCase().replace(/0X/, "0x") + "G")).toThrow();
  });
});

describe("buildDevicePage", () => {
  const row = (kind: string, ts: string, slots: Record<string, unknown>) => ({ timestamp: ts, index1: kind, blob1: ID, ...slots });
  const rows = {
    data: [
      row("crash", "2026-10-03 00:00:00", { blob2: "1.0.0", blob3: "SIGSEGV", double1: 12 }),
      row("settings_snapshot", "2026-10-02 12:00:00", { blob2: "1.0.0", blob3: "pi", double1: 80 }),
      row("settings_snapshot", "2026-10-01 12:00:00", { blob2: "0.9.0", blob3: "pi", double1: 50 }),
      row("hardware_profile", "2026-10-01 00:00:00", { blob2: "0.9.0", blob3: "pi", blob4: "Voron 2.4", double1: 1 }),
    ],
  };
  const versions = {
    data: [
      { version: "0.9.0", first_seen: "2026-09-20 00:00:00", last_seen: "2026-10-01 00:00:00" },
      { version: "1.0.0-beta.9", first_seen: "2026-10-01 00:00:00", last_seen: "2026-10-01 20:00:00" },
      { version: "1.0.0-beta.10", first_seen: "2026-10-01 20:00:00", last_seen: "2026-10-02 00:00:00" },
    ],
  };

  it("builds the page from a device's rows, and nothing from none", () => {
    expect(buildDevicePage(ID, { data: [] }, versions)).toBeNull();
    expect(buildDevicePage(ID, undefined, undefined)).toBeNull();

    const p = buildDevicePage(ID, rows, versions)!;
    expect(p).toMatchObject({
      device_id: ID,
      model: "Voron 2.4",
      platform: "pi",
      version: "1.0.0",
      first_seen: "2026-09-20 00:00:00",
      last_seen: "2026-10-03 00:00:00",
      settings: { brightness_pct: 80 },
    });
    expect(p.versions.map((v) => v.version)).toEqual(["1.0.0-beta.10", "1.0.0-beta.9", "0.9.0"]);
    // Empty and zero fields and the device id are left out of every table.
    expect(p.hardware).toEqual({ app_version: "0.9.0", app_platform: "pi", printer_model: "Voron 2.4", extruder_count: 1 });
    for (const table of [p.hardware!, p.settings!]) {
      expect(table).not.toHaveProperty("device_id");
      expect(Object.values(table).filter((v) => v === "" || v === 0)).toEqual([]);
    }
    expect(p.timeline.map((t) => t.kind)).toEqual(["crash", "settings_snapshot", "settings_snapshot", "hardware_profile"]);
    expect(p.timeline[0].fields).toEqual({ app_version: "1.0.0", signal_name: "SIGSEGV", uptime_sec: 12 });
  });
});
