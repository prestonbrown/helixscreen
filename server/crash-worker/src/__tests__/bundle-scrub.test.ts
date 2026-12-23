// SPDX-License-Identifier: GPL-3.0-or-later
// Tests for credential removal: the rules, the upload path, and the pass over stored bundles.

import { mkdtempSync, rmSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { gunzipSync, gzipSync } from "node:zlib";
import { describe, expect, it } from "vitest";
import worker from "../index";
import { scrubBundle, scrubText } from "../bundle-scrub";
import { pendingCodes, restoreStored, scrubStored, unexpectedDifference } from "../../scripts/scrub-stored";

const HUE = "fakeHueLogin0123456789-abcdefghijklmnop_";

// Raw JSON: 18446744073709551615 and 1.0 do not survive a parse and re-serialize.
const DIRTY = String.raw`{"version":"1.0.2","user_note":"it stopped","device_id":"fake-device",
"system":{"platform":"ad5m","big":18446744073709551615,"ratio":1.0},"printer":{"model":"AD5M"},
"platform_files":{"Adventurer5M.json":{"general":{"userPass":"fakePass1","lanCode":"","name":"é \"x\""},
"cloud":[{"polarCloudPINCode":"fakePin","printerSerialNumber":"FAKESN","polarCloudSerialNo":null}]}},
"other":{"lanCode":"outside platform_files"},
"moonraker_log":"[mqtt]\nmqtt_password = fake pass\nuser = ${HUE}\nuser = pi\nport: 1883"}`;
const CLEAN = DIRTY.replace("fakePass1", "[REDACTED]")
  .replace("fakePin", "[REDACTED]")
  .replace("FAKESN", "[REDACTED]")
  .replace("fake pass", "[REDACTED]")
  .replace(HUE, "[REDACTED]");
const SECRETS = /fakePass1|fakePin|FAKESN|fake pass|fakeHue/;

interface Stored {
  bytes: Uint8Array;
  etag: string;
  uploaded: Date;
  httpMetadata: Record<string, string>;
  customMetadata: Record<string, string>;
}

function harness() {
  const objects = new Map<string, Stored>();
  const waits: Promise<unknown>[] = [];
  let puts = 0;
  const failPut = { from: Infinity };
  const env = {
    INGEST_API_KEY: "ingest",
    ADMIN_API_KEY: "admin",
    DEBUG_BUNDLE_LIMITER: { limit: async () => ({ success: true }) },
    DEBUG_BUNDLES: {
      async put(key: string, body: ArrayBuffer | string, o: any) {
        if (++puts >= failPut.from) throw new Error("R2 down");
        if (o.onlyIf && objects.get(key)?.etag !== o.onlyIf.etagMatches) return null;
        const bytes = typeof body === "string" ? new TextEncoder().encode(body) : new Uint8Array(body);
        objects.set(key, { ...o, bytes, etag: `etag${puts}`, uploaded: new Date() });
        return {};
      },
      head: async (key: string) => objects.get(key) ?? null,
      get: async (key: string) => {
        const object = objects.get(key);
        return object ? { ...object, body: object.bytes } : null;
      },
      list: async () => ({
        objects: [...objects].map(([key, o]) => ({ ...o, key, size: o.bytes.length })),
        truncated: false,
      }),
    },
  };
  const call = (url: string, init: RequestInit) =>
    worker.fetch(new Request(url, init) as any, env as any, { waitUntil: (p: any) => waits.push(p) } as any);
  const upload = async (body: Uint8Array) => {
    const res = await call("https://x/v1/debug-bundle", { method: "POST", headers: { "X-API-Key": "ingest" }, body });
    const { share_code } = (await res.json()) as { share_code: string };
    return { status: res.status, code: share_code, atResponse: objects.get(share_code)! };
  };
  return { objects, waits, failPut, call, upload, store: { adminKey: "admin", fetch: call } };
}

const textOf = (o: Stored) =>
  o.httpMetadata.contentEncoding === "gzip" ? gunzipSync(o.bytes).toString() : new TextDecoder().decode(o.bytes);

describe("scrubBundle", () => {
  it("replaces only the credentials, keeping every other byte", () => {
    const { text, redacted } = scrubBundle(DIRTY);
    expect(text).toBe(CLEAN);
    expect(redacted).toEqual([
      "moonraker_log:password",
      "moonraker_log:user",
      "platform_files:polarCloudPINCode",
      "platform_files:printerSerialNumber",
      "platform_files:userPass",
    ]);
    expect(scrubBundle(text)).toEqual({ text, redacted: [] });
  });

  // Through a bundle, so the cheap first test on the JSON text is covered too.
  it.each([
    ["password = hunter2", "password = [REDACTED]"],
    ["\tdb_pwd:\tab c", "\tdb_pwd:\t[REDACTED]"],
    ["Passwd\t= x", "Passwd\t= [REDACTED]"],
    [`{'api_key': 'a\\'b', 'port': 80}`, `{'api_key': [REDACTED], 'port': 80}`],
    [`"access_token": "ab c", "n": 1`, `"access_token": [REDACTED], "n": 1`],
    ["secret: one two host: pi", "secret: [REDACTED] host: pi"],
    ["GET /websocket?token=ABC123 HTTP/1.1 200", "GET /websocket?token=[REDACTED] HTTP/1.1 200"],
    [`'user': '${HUE}'`, `'user': '[REDACTED]'`],
    ["password:\nport: 1", null],
    ["tokens: 12", null],
    ["pwm: PB3\npwm_pin = PA1", null],
    ["enable_api_key = True", null],
    ["api_key = None", null],
    ["password: '[REDACTED]'", null],
    ["user: preston\nusername = pi", null],
    ["Unknown token near line 4", null],
  ])("text rule: %j", (line, expected) => {
    const { text } = scrubBundle(JSON.stringify({ klipper_log: `a\n${line}\nb` }));
    expect(JSON.parse(text).klipper_log).toBe(`a\n${expected ?? line}\nb`);
    expect(scrubText(line)).toBe(expected ?? line);
  });
});

describe("POST /v1/debug-bundle", () => {
  it("replaces a bundle with credentials by a clean copy, keeping its metadata", async () => {
    const h = harness();
    const { status, code, atResponse } = await h.upload(gzipSync(DIRTY));
    expect(status).toBe(201);
    expect(atResponse.customMetadata.scrub).toBe("pending");
    await Promise.all(h.waits);

    const { scrub: _, ...metadata } = atResponse.customMetadata;
    expect(textOf(h.objects.get(code)!)).toBe(CLEAN);
    expect(h.objects.get(code)!.customMetadata).toEqual(metadata);
    expect(metadata).toMatchObject({ version: "1.0.2", printer_model: "AD5M", platform: "ad5m" });

    const res = await h.call(`https://x/v1/debug-bundle/${code}`, { headers: { "X-Admin-Key": "admin" } });
    expect(res.headers.get("Content-Encoding")).toBeNull();
    expect(await res.text()).toBe(CLEAN);
  });

  it("stores a clean bundle once, as it came", async () => {
    const h = harness();
    const body = gzipSync(CLEAN.replace("outside platform_files", ""));
    const { atResponse } = await h.upload(body);
    expect(h.waits).toEqual([]);
    expect(Buffer.from(atResponse.bytes)).toEqual(body);
    expect(atResponse.customMetadata).not.toHaveProperty("scrub");
  });

  it("keeps the upload, marked, when it cannot be scrubbed", async () => {
    const failing = harness();
    failing.failPut.from = 2;
    const kept = await failing.upload(gzipSync(DIRTY));
    await Promise.all(failing.waits);
    expect(kept.status).toBe(201);
    expect(textOf(failing.objects.get(kept.code)!)).toBe(DIRTY);
    expect(await pendingCodes(failing.store)).toEqual([kept.code]);

    for (const body of [gzipSync("{not json"), new TextEncoder().encode("not gzip")]) {
      const h = harness();
      const { status, code } = await h.upload(body);
      await Promise.all(h.waits);
      expect(status).toBe(201);
      expect(h.objects.get(code)!.customMetadata.scrub).toBe("pending");
    }
  });
});

describe("the pass over stored bundles", () => {
  const put = (h: ReturnType<typeof harness>, code: string, customMetadata: Record<string, string>) =>
    h.objects.set(code, {
      bytes: gzipSync(DIRTY),
      etag: "old",
      uploaded: new Date("2026-02-20T10:00:00Z"),
      httpMetadata: { contentEncoding: "gzip" },
      customMetadata,
    });

  it("writes nothing in a dry run, replaces with a backup, and restores", async () => {
    const dir = mkdtempSync(join(tmpdir(), "scrub-"));
    try {
      const h = harness();
      put(h, "NEWMETA2", { version: "1.0.2", uploaded: "2026-02-19T08:00:00.000Z", scrub: "pending" });
      put(h, "NQMETA22", {});

      const dry = await scrubStored(h.store, "NEWMETA2");
      expect(dry).toContain("platform_files:userPass");
      expect(dry).not.toMatch(SECRETS);
      expect(h.objects.get("NEWMETA2")!.etag).toBe("old");

      for (const code of ["NEWMETA2", "NQMETA22"]) {
        expect(await scrubStored(h.store, code, dir)).toContain("replaced");
        expect(textOf(h.objects.get(code)!)).toBe(CLEAN);
      }
      expect(h.objects.get("NEWMETA2")!.customMetadata).toEqual({
        version: "1.0.2",
        uploaded: "2026-02-19T08:00:00.000Z",
      });
      // Without its own date in the metadata, R2's upload time is the date to keep.
      expect(h.objects.get("NQMETA22")!.customMetadata).toEqual({ uploaded: "2026-02-20T10:00:00.000Z" });

      await restoreStored(h.store, "NEWMETA2", dir);
      expect(textOf(h.objects.get("NEWMETA2")!)).toBe(DIRTY);
    } finally {
      rmSync(dir, { recursive: true });
    }
  });

  it("accepts a replacement only from the admin, for the object it was made from", async () => {
    const h = harness();
    put(h, "NEWMETA2", {});
    const attempt = async (key: string, etag: string, body: Uint8Array, code = "NEWMETA2") =>
      (
        await h.call(`https://x/v1/debug-bundle/${code}`, {
          method: "PUT",
          headers: { "X-Admin-Key": key, "X-API-Key": key, "X-Bundle-Etag": etag },
          body,
        })
      ).status;
    expect(await attempt("ingest", "old", gzipSync(CLEAN))).toBe(401);
    expect(await attempt("admin", "stale", gzipSync(CLEAN))).toBe(412);
    expect(await attempt("admin", "old", new TextEncoder().encode(CLEAN))).toBe(400);
    expect(await attempt("admin", "old", gzipSync(CLEAN), "ABSENT22")).toBe(404);
    expect(textOf(h.objects.get("NEWMETA2")!)).toBe(DIRTY);
  });

  it("refuses a copy that differs in anything but a credential value", () => {
    expect(unexpectedDifference(DIRTY, CLEAN)).toBeNull();
    for (const [from, to] of [
      ["18446744073709551615", "18446744073709552000"],
      ["port: 1883", "port: [REDACTED]"],
      ["user = pi", "user = [REDACTED]"],
      ['"fake-device"', '"[REDACTED]"'],
      ["\\nport", "port"],
    ]) {
      expect(CLEAN).toContain(from);
      expect(unexpectedDifference(DIRTY, CLEAN.replace(from, to)), to).not.toBeNull();
    }
  });
});
