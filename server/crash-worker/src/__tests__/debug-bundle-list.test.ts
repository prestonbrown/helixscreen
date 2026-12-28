// SPDX-License-Identifier: GPL-3.0-or-later
// Tests for the debug bundle list endpoint.

import { describe, it, expect } from "vitest";

// We test by calling the worker's fetch handler directly.
// Import the default export (the worker).
import worker from "../index";

/** Create a minimal Env with a mock DEBUG_BUNDLES R2 bucket. */
function createEnv(objects: MockR2Object[] = []): Env {
  return {
    DEBUG_BUNDLES: createMockBucket(objects),
    RELEASES_BUCKET: {} as R2Bucket,
    CRASH_LIMITER: { limit: async () => ({ success: true }) } as unknown as RateLimit,
    DEBUG_BUNDLE_LIMITER: { limit: async () => ({ success: true }) } as unknown as RateLimit,
    GITHUB_REPO: "test/repo",
    GITHUB_APP_ID: "123",
    NOTIFICATION_EMAIL: "",
    EMAIL_FROM: "",
    INGEST_API_KEY: "test-ingest-key",
    GITHUB_APP_PRIVATE_KEY: "",
    ADMIN_API_KEY: "test-admin-key",
    RESEND_API_KEY: "",
  } as Env;
}

interface MockR2Object {
  key: string;
  size: number;
  uploaded: Date;
  customMetadata?: Record<string, string>;
}

function createMockBucket(objects: MockR2Object[]): R2Bucket {
  return {
    async list(options?: R2ListOptions) {
      const cursor = options?.cursor ? parseInt(options.cursor, 10) : 0;
      // R2 may answer with fewer objects than asked for.
      const limit = Math.min(options?.limit || 1000, 3);
      const slice = objects.slice(cursor, cursor + limit);
      const nextCursor = cursor + limit;
      const truncated = nextCursor < objects.length;
      return {
        objects: slice.map((obj) => ({
          key: obj.key,
          size: obj.size,
          uploaded: obj.uploaded,
          customMetadata: obj.customMetadata || {},
          httpMetadata: {},
        })),
        truncated,
        cursor: truncated ? String(nextCursor) : undefined,
      };
    },
    async get() {
      return null;
    },
    async put() {
      return {} as R2Object;
    },
  } as unknown as R2Bucket;
}

/** Shorthand to create a mock R2 object with metadata. */
function mockBundle(
  key: string,
  opts: {
    size?: number;
    uploaded?: string;
    version?: string;
    printer_model?: string;
    platform?: string;
    klipper_version?: string;
  } = {}
): MockR2Object {
  return {
    key,
    size: opts.size || 50000,
    uploaded: new Date(opts.uploaded || "2026-02-26T12:00:00Z"),
    customMetadata: {
      version: opts.version || "0.13.8",
      printer_model: opts.printer_model || "Voron 2.4",
      platform: opts.platform || "pi",
      klipper_version: opts.klipper_version || "v0.12.0",
      uploaded: opts.uploaded || "2026-02-26T12:00:00Z",
    },
  };
}

async function fetchList(env: Env, query = ""): Promise<{ status: number; body: Record<string, unknown> }> {
  const request = new Request(`https://crash.helixscreen.org/v1/debug-bundle${query}`, {
    method: "GET",
    headers: { "X-Admin-Key": "test-admin-key" },
  });
  const response = await worker.fetch(request, env);
  const body = await response.json();
  return { status: response.status, body: body as Record<string, unknown> };
}

// --- Tests ---

describe("GET /v1/debug-bundle (list)", () => {
  it("answers 401 to anything but the admin key", async () => {
    // The ingest key ships in every binary, so it must not read user bundles.
    for (const key of [undefined, "wrong-key", "test-ingest-key"]) {
      const headers: Record<string, string> = key ? { "X-Admin-Key": key, "X-API-Key": key } : {};
      const request = new Request("https://crash.helixscreen.org/v1/debug-bundle", { headers });
      expect((await worker.fetch(request, createEnv())).status, String(key)).toBe(401);
    }
  });

  it("lists every bundle newest first, with empty metadata where a bundle has none", async () => {
    const env = createEnv([
      mockBundle("OLDEST01", { uploaded: "2026-02-20T10:00:00Z", version: "0.13.7", platform: "ad5x" }),
      mockBundle("NEWEST01", { uploaded: "2026-02-27T10:00:00Z", size: 4321 }),
      { key: "NOMETA01", size: 12345, uploaded: new Date("2026-02-24T10:00:00Z") },
    ]);
    const { status, body } = await fetchList(env);
    expect(status).toBe(200);
    const bundles = body.bundles as Array<Record<string, any>>;
    expect(bundles.map((b) => b.share_code)).toEqual(["NEWEST01", "NOMETA01", "OLDEST01"]);
    expect(bundles[0]).toMatchObject({ size: 4321, uploaded: "2026-02-27T10:00:00Z" });
    expect(bundles[1].metadata).toMatchObject({ version: "", printer_model: "" });
    expect(bundles[2].metadata).toMatchObject({ version: "0.13.7", platform: "ad5x" });
  });

  it("filters by since and until date range", async () => {
    const env = createEnv([
      mockBundle("EARLY001", { uploaded: "2026-02-18T10:00:00Z" }),
      mockBundle("MIDDLE01", { uploaded: "2026-02-22T10:00:00Z" }),
      mockBundle("LATE0001", { uploaded: "2026-02-28T10:00:00Z" }),
    ]);
    const { body } = await fetchList(env, "?since=2026-02-20&until=2026-02-25");
    const bundles = body.bundles as Array<Record<string, unknown>>;
    expect(bundles.map((b) => b.share_code)).toEqual(["MIDDLE01"]);
  });

  it("matches text against version, model, platform and share code", async () => {
    const env = createEnv([
      mockBundle("PLAIN001"),
      mockBundle("BBBB2222", { version: "0.13.7", printer_model: "Ender 3 S1", platform: "ad5x" }),
    ]);
    for (const match of ["0.13.7", "ender", "ad5x", "bbbb"]) {
      const { body } = await fetchList(env, `?match=${match}`);
      const bundles = body.bundles as Array<Record<string, unknown>>;
      expect(bundles.map((b) => b.share_code), match).toEqual(["BBBB2222"]);
    }
  });

  it("cuts to the limit after every page, so a date filter keeps the newest", async () => {
    const env = createEnv([
      mockBundle("BUND0001", { uploaded: "2026-02-21T10:00:00Z" }),
      mockBundle("BUND0002", { uploaded: "2026-02-22T10:00:00Z" }),
      mockBundle("BUND0003", { uploaded: "2026-02-23T10:00:00Z" }),
      mockBundle("BUND0004", { uploaded: "2026-02-24T10:00:00Z" }),
      mockBundle("BUND0005", { uploaded: "2026-02-25T10:00:00Z" }),
    ]);
    const { body } = await fetchList(env, "?limit=2&since=2026-02-20");
    const bundles = body.bundles as Array<Record<string, unknown>>;
    expect(bundles.map((b) => b.share_code)).toEqual(["BUND0005", "BUND0004"]);
    expect(body.truncated).toBe(true);
  });
});
