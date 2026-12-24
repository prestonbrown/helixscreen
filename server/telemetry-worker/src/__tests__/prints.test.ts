// SPDX-License-Identifier: GPL-3.0-or-later
import { describe, it, expect } from "vitest";
import { attributePrints, printsByVersion, UNKNOWN_VERSION } from "../prints";
import { buildHealth } from "../health";
import { deviceSessionsSql, printsQueries, releaseScorecardQueries } from "../queries";

const sessions = [
  { device_id: "a", model: "Voron 2.4", ver: "1.0.4" },
  { device_id: "b", model: "K1", ver: "1.0.3" },
];

describe("attributePrints", () => {
  it("counts a row under its own version or model, else its device's session, else the fallback", () => {
    const print = (device_id: string, ver: string, print_successes: number, print_total: number) =>
      ({ device_id, ver, print_successes, print_total });
    const rows = [print("a", "", 3, 4), print("b", "", 1, 1), print("a", "1.0.3", 2, 2), print("z", "", 1, 4)];
    expect(Object.fromEntries(attributePrints(rows, sessions, "ver", UNKNOWN_VERSION))).toEqual({
      "1.0.4": { successes: 3, total: 4 },
      "1.0.3": { successes: 3, total: 3 },
      [UNKNOWN_VERSION]: { successes: 1, total: 4 },
    });
    // Print rows carry no model.
    const bare = [{ device_id: "a", print_successes: 1, print_total: 2 }];
    expect(Object.fromEntries(attributePrints(bare, sessions, "model", "?"))).toEqual({
      "Voron 2.4": { successes: 1, total: 2 },
    });
  });
});

describe("printsByVersion", () => {
  it("lists versions newest first", () => {
    const rows = printsByVersion(
      [
        { device_id: "x", ver: "1.0.3", print_successes: 1, print_total: 1 },
        { device_id: "x", ver: "1.0.10", print_successes: 1, print_total: 1 },
        { device_id: "x", ver: "1.1.0-beta.2", print_successes: 1, print_total: 1 },
      ],
      [],
    );
    expect(rows.map((r) => r.ver)).toEqual(["1.1.0-beta.2", "1.0.10", "1.0.3"]);
  });

  it("drops the unknown version from per-version rows", () => {
    const rows = printsByVersion(
      [
        { device_id: "a", ver: "", print_successes: "9", print_total: "10" },
        { device_id: "z", ver: "", print_successes: 0, print_total: 50 },
      ],
      sessions,
    );
    expect(rows).toEqual([{ ver: "1.0.4", print_successes: 9, print_total: 10 }]);
  });
});

describe("print attribution SQL", () => {
  it("looks back over all of AE's 90 days, so a device whose only session is before the window still has a version", () => {
    const sql = deviceSessionsSql(0);
    expect(sql).toContain("timestamp >= NOW() - INTERVAL '90' DAY");
    expect(sql).not.toContain("timestamp < ");
    for (const days of [7, 30]) {
      expect(releaseScorecardQueries(["1.0.4"], days)).toContain(deviceSessionsSql(0));
      expect(printsQueries(days)).toContain(deviceSessionsSql(0));
    }
  });
});

describe("buildHealth print attribution", () => {
  it("attributes each window's prints through that window's sessions", () => {
    const keys = [
      "actives_cur", "actives_prev", "top_versions", "release_cur", "release_prev",
      "release_devices_cur", "release_devices_prev", "prints_cur", "prints_prev",
      "print_sessions_cur", "print_sessions_prev",
      "errors_cur", "errors_prev", "errors_baseline", "errors_by_device", "crashes_cur", "crashes_prev",
      "cdn_latest", "kind_days",
    ];
    const r = Object.fromEntries(keys.map((k) => [k, [] as unknown[]])) as never as Parameters<typeof buildHealth>[0];
    r.top_versions = [{ ver: "1.0.4" }, { ver: "1.0.3" }];
    r.prints_cur = [{ device_id: "a", ver: "", print_successes: 9, print_total: 10 }];
    r.prints_prev = [{ device_id: "a", ver: "", print_successes: 1, print_total: 2 }];
    r.print_sessions_cur = [{ device_id: "a", ver: "1.0.4" }];
    r.print_sessions_prev = [{ device_id: "a", ver: "1.0.3" }];
    const byVer = Object.fromEntries(buildHealth(r, "2026-10-15").releases.map((x) => [x.version, x]));
    expect(byVer["1.0.4"].cur.print_success).toBeCloseTo(0.9);
    expect(byVer["1.0.4"].prev.print_success).toBeNull();
    expect(byVer["1.0.3"].prev.print_success).toBeCloseTo(0.5);
    expect(byVer["1.0.3"].cur.print_success).toBeNull();
  });
});
