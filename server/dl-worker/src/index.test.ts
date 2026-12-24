// SPDX-License-Identifier: GPL-3.0-or-later
// Tests for dl-worker R2 proxy endpoints.

import { describe, it, expect } from "vitest";
import worker from "./index";

// ---------- Mock R2 helpers ----------

interface StoredObject {
  key: string;
  body: ArrayBuffer;
  size: number;
  httpEtag: string;
}

function createMockBucket() {
  const storage = new Map<string, StoredObject>();

  return {
    _storage: storage,

    /** Seed a file into the mock bucket for testing. */
    seed(key: string, content: string) {
      const encoded = new TextEncoder().encode(content);
      storage.set(key, {
        key,
        body: encoded.buffer,
        size: encoded.byteLength,
        httpEtag: `"${key}-etag"`,
      });
    },

    async head(key: string) {
      return storage.get(key) ?? null;
    },

    async get(key: string, options?: { range?: { offset: number; length: number } }) {
      const obj = storage.get(key);
      if (!obj) return null;
      const { offset, length } = options?.range ?? { offset: 0, length: obj.size };
      return {
        key: obj.key,
        size: obj.size,
        httpEtag: obj.httpEtag,
        body: new ReadableStream({
          start(controller) {
            controller.enqueue(new Uint8Array(obj.body, offset, length));
            controller.close();
          },
        }),
      };
    },
  };
}

// ---------- Mock rate limiter ----------

function createMockRateLimiter(shouldLimit = false) {
  return {
    limit: async (_opts: { key: string }) => ({ success: !shouldLimit }),
  };
}

// ---------- Test env factory ----------

function createEnv(overrides?: Partial<{
  RELEASES_BUCKET: ReturnType<typeof createMockBucket>;
  DL_LIMITER: ReturnType<typeof createMockRateLimiter>;
}>) {
  return {
    RELEASES_BUCKET: createMockBucket(),
    DL_LIMITER: createMockRateLimiter(),
    ...overrides,
  };
}

// ---------- Request helpers ----------

function makeRequest(path: string, init?: RequestInit): Request {
  return new Request(`https://dl.helixscreen.org${path}`, init);
}

// ---------- Tests ----------

describe("Service endpoints", () => {
  it("answers the health check, rate limited or not", async () => {
    const env = createEnv({ DL_LIMITER: createMockRateLimiter(true) });
    for (const path of ["/", "/health"]) {
      const res = await worker.fetch(makeRequest(path), env);
      expect(res.status, path).toBe(200);
      expect(await res.json(), path).toMatchObject({ service: "helix-dl-worker", status: "ok" });
    }
  });

  it("refuses methods that write", async () => {
    for (const method of ["POST", "PUT", "DELETE"]) {
      const res = await worker.fetch(makeRequest("/install.sh", { method }), createEnv());
      expect(res.status, method).toBe(405);
    }
  });

  it("returns 429 when rate limited", async () => {
    const env = createEnv({ DL_LIMITER: createMockRateLimiter(true) });
    env.RELEASES_BUCKET.seed("install.sh", "#!/bin/bash");
    const res = await worker.fetch(makeRequest("/install.sh"), env);
    expect(res.status).toBe(429);
  });
});

const SHA = "a".repeat(64);
const DAY = "public, max-age=86400, immutable";
const FIVE_MIN = "public, max-age=300";

describe("Served paths", () => {
  it("serves each allowed path from its R2 key with its type and cache headers", async () => {
    const esp = (part: string) => `releases/v1.2.0/helixscreen-esp32-ktouch-${part}-v1.2.0.bin`;
    // [request path, R2 key, content type, cache control]
    const rows: [string, string, string, string][] = [
      ["install.sh", "install.sh", "text/x-shellscript", FIVE_MIN],
      ["stable/manifest.json", "stable/manifest.json", "application/json", FIVE_MIN],
      ["beta/manifest.json", "beta/manifest.json", "application/json", FIVE_MIN],
      ["dev/manifest.json", "dev/manifest.json", "application/json", FIVE_MIN],
      ["stable/manifest.json.minisig", "stable/manifest.json.minisig", "text/plain", FIVE_MIN],
      ["dev/manifest.json.pqsig", "dev/manifest.json.pqsig", "text/plain", FIVE_MIN],
      ["stable/helixscreen-1.0.0-arm.tar.gz", "stable/helixscreen-1.0.0-arm.tar.gz", "application/gzip", DAY],
      // The retired k1 name is served from the unified mips object.
      [
        "releases/v0.99.25/helixscreen-k1-v0.99.25.tar.gz",
        "releases/v0.99.25/helixscreen-mips-v0.99.25.tar.gz",
        "application/gzip",
        DAY,
      ],
      ["releases/v1.1.0/helixscreen-ad5m.zip", "releases/v1.1.0/helixscreen-ad5m.zip", "application/zip", DAY],
      [esp("app"), esp("app"), "application/octet-stream", DAY],
      [esp("main"), esp("main"), "application/octet-stream", DAY],
      [esp("storage"), esp("storage"), "application/octet-stream", DAY],
      [
        `verify/mips/${SHA}/helix-verify`,
        `verify/mips/${SHA}/helix-verify`,
        "application/octet-stream",
        "public, max-age=31536000, immutable",
      ],
    ];
    for (const [path, key, type, cache] of rows) {
      const env = createEnv();
      env.RELEASES_BUCKET.seed(key, `bytes of ${key}`);
      const res = await worker.fetch(makeRequest(`/${path}`), env);
      expect(res.status, path).toBe(200);
      expect(await res.text(), path).toBe(`bytes of ${key}`);
      expect(res.headers.get("Content-Type"), path).toBe(type);
      expect(res.headers.get("Cache-Control"), path).toBe(cache);
    }
  });

  it("returns 404 for an allowed path with no object", async () => {
    const res = await worker.fetch(makeRequest("/install.sh"), createEnv());
    expect(res.status).toBe(404);
  });

  it("serves retired k1/ad5x tarball names from the unified mips object", async () => {
    // One binary serves the K1 series and the AD5X; the board keys live on
    // only as URL aliases so deployed binaries keep finding an update.
    const env = createEnv();
    env.RELEASES_BUCKET.seed("stable/helixscreen-mips-v1.1.0.tar.gz", "mips-bytes");
    for (const retired of ["k1", "ad5x"]) {
      const res = await worker.fetch(
        makeRequest(`/stable/helixscreen-${retired}-v1.1.0.tar.gz`),
        env,
      );
      expect(res.status, retired).toBe(200);
      expect(await res.text(), retired).toBe("mips-bytes");
    }
  });

  it("does not rewrite a longer key that shares the k1 prefix", async () => {
    // "k1-decoy" is synthetic: no platform key extends k1, and the rewrite
    // must stay anchored on the version's 'v' if one ever does.
    const env = createEnv();
    env.RELEASES_BUCKET.seed("stable/helixscreen-mips-v0.99.31.tar.gz", "mips-bytes");
    const res = await worker.fetch(
      makeRequest("/stable/helixscreen-k1-decoy-v0.99.31.tar.gz"),
      env,
    );
    expect(res.status).toBe(404);
  });
});

describe("Disallowed paths", () => {
  it("returns 404 for a path outside the allow list even when the object exists", async () => {
    const paths = [
      "some/random/path",
      "etc/passwd",
      "nightly/manifest.json",
      "nightly/manifest.json.minisig",
      "nightly/manifest.json.pqsig",
      "stable/manifest.json.sig",
      "alpha/helixscreen-1.0.0.tar.gz",
      "releases/latest/helixscreen-k1-v1.0.0.tar.gz",
      "releases/v1.0.0/secrets.txt",
      "stable/secrets.txt",
      "stable/sub/helixscreen-1.0.0.tar.gz",
      "stable/helixscreen-ad5m.zip",
      "releases/v1.1.0/other.zip",
      "releases/v1.2.0/helixscreen-esp32-ktouch-factory-v1.2.0.bin",
      "releases/v1.2.0/firmware.bin",
      "stable/helixscreen-esp32-ktouch-app-v1.2.0.bin",
      `verify/mips/${SHA}/other`,
      "verify/mips/abc/helix-verify",
      `verify/MIPS/${SHA}/helix-verify`,
      `verify/mips/${SHA}`,
    ];
    const env = createEnv();
    for (const path of paths) env.RELEASES_BUCKET.seed(path, "bytes");
    for (const path of paths) {
      const res = await worker.fetch(makeRequest(`/${path}`), env);
      expect(res.status, path).toBe(404);
    }
  });
});

describe("Range requests", () => {
  it("serves one plain byte range of the same version, and the whole file otherwise", async () => {
    const env = createEnv();
    env.RELEASES_BUCKET.seed("install.sh", "0123456789");
    const same = '"install.sh-etag"';
    // [Range, If-Range, status, body, Content-Range]
    const rows: [string, string | null, number, string, string | null][] = [
      ["bytes=4-", null, 206, "456789", "bytes 4-9/10"],
      ["bytes=4-", same, 206, "456789", "bytes 4-9/10"],
      ["bytes=2-5", null, 206, "2345", "bytes 2-5/10"],
      ["bytes=8-99", null, 206, "89", "bytes 8-9/10"],
      ["bytes=4-", '"another version"', 200, "0123456789", null],
      ["bytes=10-", null, 416, "", "bytes */10"],
      ["bytes=5-2", null, 200, "0123456789", null],
      ["bytes=-3", null, 200, "0123456789", null],
      ["bytes=0-1,4-5", null, 200, "0123456789", null],
    ];
    for (const [range, ifRange, status, body, contentRange] of rows) {
      const headers: Record<string, string> = { Range: range };
      if (ifRange) headers["If-Range"] = ifRange;
      const res = await worker.fetch(makeRequest("/install.sh", { headers }), env);
      expect(res.status, range).toBe(status);
      expect(await res.text(), range).toBe(body);
      expect(res.headers.get("Content-Range"), range).toBe(contentRange);
      if (status === 206) expect(res.headers.get("Content-Length"), range).toBe(`${body.length}`);
    }
  });
});

describe("HEAD requests", () => {
  it("answers with headers and no body, or 404 for a missing file", async () => {
    const env = createEnv();
    env.RELEASES_BUCKET.seed("install.sh", "#!/bin/bash");
    const head = (path: string) => worker.fetch(makeRequest(path, { method: "HEAD" }), env);
    const res = await head("/install.sh");
    expect(res.status).toBe(200);
    expect(res.headers.get("Content-Type")).toBe("text/x-shellscript");
    expect(res.headers.get("Content-Length")).toBe("11");
    expect(res.headers.get("ETag")).toBe('"install.sh-etag"');
    expect(res.body).toBeNull();
    expect((await head("/stable/manifest.json")).status).toBe(404);
  });
});
