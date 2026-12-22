// SPDX-License-Identifier: GPL-3.0-or-later
// Tests for the CDN fleet snapshot: the daily install-base estimate derived
// from update-manifest polls in Cloudflare zone analytics.

import { describe, it, expect, vi, beforeEach, afterEach } from "vitest";
import {
  snapshotDay,
  snapshotToDataPoints,
  snapshotR2Key,
  previousUtcDay,
  utcDay,
  TRACKED_CHANNELS,
} from "../cdn_fleet";

/** Build a GraphQL response body for one channel. */
function gqlOk(rows: Array<{ ip: string; country: string; status: number; count: number }>) {
  return {
    ok: true,
    json: async () => ({
      data: {
        viewer: {
          zones: [
            {
              httpRequestsAdaptiveGroups: rows.map((r) => ({
                count: r.count,
                dimensions: {
                  clientIP: r.ip,
                  clientCountryName: r.country,
                  edgeResponseStatus: r.status,
                },
              })),
            },
          ],
        },
      },
    }),
  } as unknown as Response;
}

function gqlError(message: string) {
  return {
    ok: true,
    json: async () => ({ errors: [{ message }] }),
  } as unknown as Response;
}

describe("date helpers", () => {
  it("names the UTC day and the one before it", () => {
    expect(utcDay(new Date("2026-08-15T18:33:00Z"))).toBe("2026-08-15");
    const rows: [string, string][] = [
      ["2026-08-15T23:30:00Z", "2026-08-14"],
      ["2026-08-01T02:10:00Z", "2026-07-31"],
      ["2026-01-01T02:10:00Z", "2025-12-31"],
    ];
    for (const [now, day] of rows) expect(previousUtcDay(new Date(now)), now).toBe(day);
  });
});

describe("snapshotR2Key", () => {
  // Outside the events/ prefix that /v1/events/list walks.
  it("partitions by year and month under cdn/", () => {
    expect(snapshotR2Key("2026-08-14")).toBe("cdn/2026/08/2026-08-14.json");
  });
});

describe("snapshotDay", () => {
  let fetchMock: ReturnType<typeof vi.fn>;

  beforeEach(() => {
    fetchMock = vi.fn();
    vi.stubGlobal("fetch", fetchMock);
  });

  afterEach(() => {
    vi.unstubAllGlobals();
  });

  it("counts distinct IPs, not polls", async () => {
    // 3 polls from 2 addresses must report 2 sources, 3 polls.
    fetchMock.mockResolvedValue(
      gqlOk([
        { ip: "1.1.1.1", country: "US", status: 200, count: 2 },
        { ip: "2.2.2.2", country: "US", status: 200, count: 1 },
      ]),
    );

    const snap = await snapshotDay("tok", "zone", "2026-08-14");
    const stable = snap.channels.find((c) => c.channel === "stable")!;
    expect(stable.sources).toBe(2);
    expect(stable.polls).toBe(3);
    expect(stable.countries).toBe(1);
  });

  it("separates error polls from successful ones", async () => {
    // A 404 must not inflate the fleet estimate, but must be reported: it means
    // installs on that channel are failing their update check.
    fetchMock.mockResolvedValue(
      gqlOk([
        { ip: "1.1.1.1", country: "US", status: 200, count: 5 },
        { ip: "9.9.9.9", country: "DE", status: 404, count: 7 },
      ]),
    );

    const snap = await snapshotDay("tok", "zone", "2026-08-14");
    const stable = snap.channels.find((c) => c.channel === "stable")!;
    expect(stable.polls).toBe(5);
    expect(stable.errors).toBe(7);
    // The erroring address must not be counted as a live install.
    expect(stable.sources).toBe(1);
    expect(stable.countries).toBe(1);
  });

  it("queries every tracked channel", async () => {
    fetchMock.mockResolvedValue(gqlOk([]));
    await snapshotDay("tok", "zone", "2026-08-14");

    expect(fetchMock).toHaveBeenCalledTimes(TRACKED_CHANNELS.length);
    const paths = fetchMock.mock.calls.map(
      (c) => JSON.parse((c[1] as RequestInit).body as string).variables.path,
    );
    for (const ch of TRACKED_CHANNELS) {
      expect(paths).toContain(`/${ch}/manifest.json`);
    }
  });

  it("bounds the query to the requested UTC day", async () => {
    fetchMock.mockResolvedValue(gqlOk([]));
    await snapshotDay("tok", "zone", "2026-08-14");

    const vars = JSON.parse((fetchMock.mock.calls[0][1] as RequestInit).body as string).variables;
    expect(vars.start).toBe("2026-08-14T00:00:00Z");
    expect(vars.end).toBe("2026-08-14T23:59:59Z");
    expect(vars.zone).toBe("zone");
  });

  it("keeps the channels that succeeded when one fails", async () => {
    // A partial day beats no day: zone analytics will not still have it
    // tomorrow, so one bad channel must not discard the others.
    fetchMock
      .mockResolvedValueOnce(gqlOk([{ ip: "1.1.1.1", country: "US", status: 200, count: 4 }]))
      .mockResolvedValueOnce(gqlError("boom"))
      .mockResolvedValueOnce(gqlOk([]));

    const snap = await snapshotDay("tok", "zone", "2026-08-14");
    expect(snap.channels.length).toBe(2);
    expect(snap.channels.some((c) => c.channel === "stable")).toBe(true);
  });

  it("carries the underlying reason when every channel fails", async () => {
    // A bare "all channels failed" cannot distinguish a bad token from a
    // missing scope from an empty zone, and those need different fixes.
    fetchMock.mockResolvedValue(gqlError("Unauthorized to access requested resource"));
    await expect(snapshotDay("tok", "zone", "2026-08-14")).rejects.toThrow(
      /Unauthorized to access requested resource/,
    );
  });

  it("surfaces an HTTP failure rather than recording an empty day", async () => {
    // Recording zeroes on an auth failure would look like the fleet vanished.
    fetchMock.mockResolvedValue({ ok: false, status: 403 } as unknown as Response);
    await expect(snapshotDay("tok", "zone", "2026-08-14")).rejects.toThrow();
  });
});

describe("snapshotToDataPoints", () => {
  // The dashboard groups on blob1 (the day) and filters on blob2 (the channel).
  // Doubles are polls, sources, countries, errors. A truncated day is flagged so
  // an undercount is not read as a real drop.
  it("writes one point per channel in the dataset's 12 blob / 8 double shape", () => {
    const channel = (name: "stable" | "beta" | "dev", n: number[], truncated = false) => {
      const [polls, sources, countries, errors] = n;
      return { channel: name, polls, sources, countries, errors, truncated };
    };
    const pts = snapshotToDataPoints({
      date: "2026-08-14",
      channels: [
        channel("stable", [1184, 475, 56, 0]),
        channel("beta", [0, 0, 0, 150]),
        channel("dev", [1, 1, 1, 0], true),
      ],
    });
    const rows: [string, string, number[]][] = [
      ["stable", "", [1184, 475, 56, 0]],
      ["beta", "", [0, 0, 0, 150]],
      ["dev", "truncated", [1, 1, 1, 0]],
    ];
    expect(pts.length).toBe(rows.length);
    rows.forEach(([name, flag, doubles], i) => {
      expect(pts[i].indexes[0], name).toBe("cdn_fleet_daily");
      expect(pts[i].blobs.slice(0, 3), name).toEqual(["2026-08-14", name, flag]);
      expect(pts[i].doubles.slice(0, 4), name).toEqual(doubles);
      expect([pts[i].blobs.length, pts[i].doubles.length], name).toEqual([12, 8]);
    });
  });
});
