// SPDX-License-Identifier: GPL-3.0-or-later
// Tests for credential removal: the rules, the upload path, and the pass over stored bundles.

import { chmodSync, existsSync, mkdtempSync, readdirSync, rmSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { gunzipSync, gzipSync } from "node:zlib";
import { describe, expect, it, vi } from "vitest";
import worker from "../index";
import { scrubBundle } from "../bundle-scrub";
import { pendingCodes, prepareBackupDir, restoreStored, scrubStored, unexpectedDifference } from "../../scripts/scrub-stored";

const HUE = "fakeHueLogin0123456789-abcdefghijklmnop_";

// Raw JSON: 18446744073709551615 and 1.0 do not survive a parse and re-serialize.
const DIRTY = String.raw`{"version":"1.0.2","user_note":"it stopped","device_id":"fake-device",
"system":{"platform":"ad5m","big":18446744073709551615,"ratio":1.0},"printer":{"model":"AD5M"},
"platform_files":{"Adventurer5M.json":{"general":{"userPass":"fakePass1","lanCode":"","name":"é \"x\""},
"cloud":[{"polarCloudPINCode":"fakePin","printerSerialNumber":"FAKESN","polarCloudSerialNo":null}]}},
"other":{"count":3},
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

function harness(extraEnv: Record<string, string> = {}) {
  const objects = new Map<string, Stored>();
  const waits: Promise<unknown>[] = [];
  let puts = 0;
  const failPut = { from: Infinity };
  const env = {
    INGEST_API_KEY: "ingest",
    ADMIN_API_KEY: "admin",
    ...extraEnv,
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

  // Each line sits after a newline, which JSON text spells as the letter n
  // right before the key.
  it.each([
    ["password = hunter2", "password = [REDACTED]"],
    ["\tdb_pwd:\tab c", "\tdb_pwd:\t[REDACTED]"],
    ["Passwd\t= x", "Passwd\t= [REDACTED]"],
    ["password = ab&Secret9", "password = [REDACTED]"],
    ["password: ab Secret9: x", "password: [REDACTED]"],
    ["password = 'ab\"Secret9", "password = [REDACTED]"],
    ['password = "ab"Secret9', "password = [REDACTED]"],
    ["password = true-Secret9", "password = [REDACTED]"],
    ["password = none&Secret9", "password = [REDACTED]"],
    ["wifi_psk=Secret9", "wifi_psk=[REDACTED]"],
    ["passphrase: Secret9", "passphrase: [REDACTED]"],
    ["Authorization: Bearer Secret9", "Authorization: Bearer [REDACTED]"],
    ["{'Authorization': 'Bearer Secret9', 'n': 1}", "{'Authorization': [REDACTED], 'n': 1}"],
    ["auth = open Secret9", "auth = [REDACTED]"],
    ["flashCloudRegCode: Secret9", "flashCloudRegCode: [REDACTED]"],
    ["printerSerialNumber=Secret9", "printerSerialNumber=[REDACTED]"],
    ["url mqtt://pi:Secret9@host:1883 up", "url mqtt://[REDACTED] up"],
    ["GET http://pi:Sec@ret9@host/x?a=1 ok", "GET http://[REDACTED]@host/x?a=1 ok"],
    ["url: tgram://Secret9/123", "url: tgram://[REDACTED]"],
    ["url: x://Key9/Secret9/Token9/More9", "url: x://[REDACTED]"],
    ["Cached: A://.cache/helix_thumbs/1.bin", "Cached: A://.cache/helix_thumbs/1.bin"],
    ["POST http://ha:8123/api/webhook/Secret9 200", "POST http://ha:8123/api/webhook/[REDACTED] 200"],
    ["root:$6$salt$Secret9:1", "root:[REDACTED]"],
    ["{'token': None, 'password': 'Secret9', 'port': 80}", "{'token': None, 'password': [REDACTED], 'port': 80}"],
    [`{'api_key': 'a\\'b', 'port': 80}`, `{'api_key': [REDACTED], 'port': 80}`],
    [`"access_token": "ab c", "n": 1`, `"access_token": [REDACTED], "n": 1`],
    ["GET /websocket?token=ABC123 HTTP/1.1 200", "GET /websocket?token=[REDACTED] HTTP/1.1 200"],
    [`user: ${HUE}`, "user: [REDACTED]"],
    [`'user': '${HUE}'`, `'user': '[REDACTED]'`],
    ["password:\nport: 1", null],
    ["tokens: 12", null],
    ["tokens = 987654321012", "tokens = [REDACTED]"],
    ["token = 4821", "token = [REDACTED]"],
    ["password = no)Secret9", "password = [REDACTED]"],
    ["{'x': 1, 'token': None}", null],
    ["; token = 3", null],
    ["pwm: PB3\npwm_pin = PA1", null],
    ["enable_api_key = True", null],
    ["api_key = None", null],
    ["password: '[REDACTED]'", null],
    ["user: preston\nusername = pi", null],
    ["Unknown token near line 4", null],
    ["ws://192.168.1.5:7125/websocket http://h:80/a@b", null],
  ])("text rule: %j", (line, expected) => {
    const before = JSON.stringify({ klipper_log: `a\n${line}\nb` });
    const { text } = scrubBundle(before);
    expect(JSON.parse(text).klipper_log).toBe(`a\n${expected ?? line}\nb`);
    expect(unexpectedDifference(before, text)).toBeNull();
    expect(scrubBundle(text).redacted).toEqual([]);
  });

  it("redacts a credential-named key's value of any type, in any section", () => {
    const before = String.raw`{"platform_files":{"f":{"lanCode":12345678, "userPass":["a",{"b":"]"}],"polarCloudAccount":{"x":1},"printerSerialNumber":""}},
"moonraker":{"mqtt_password":"a","passwd":7,"db":{"api_key":"k","enable_api_key":true,"password":null},"authorization":{"cors":["*"]}},
"n":{"max_tokens":128000,"token":3,"token_id":"x","gcode_macro SET_TOKEN":{"v":1},"author":"me","pwm":1}}`;
    const { text } = scrubBundle(before);
    expect(text).toBe(
      before
        .replace("12345678", '"[REDACTED]"')
        .replace('["a",{"b":"]"}]', '"[REDACTED]"')
        .replace('{"x":1}', '"[REDACTED]"')
        .replace('"mqtt_password":"a"', '"mqtt_password":"[REDACTED]"')
        .replace('"passwd":7', '"passwd":"[REDACTED]"')
        .replace('"k"', '"[REDACTED]"')
    );
    expect(unexpectedDifference(before, text)).toBeNull();
  });

  it.each([
    ["the wifi password: does not work, screen is black", null],
    ["token: 3 of 4 fail, auth: broken since 1.0.9", null],
    ["lancode: 12345678, then it froze", "lancode: [REDACTED] then it froze"],
    ["it stopped. password: Hunter22, thanks", "it stopped. password: [REDACTED] thanks"],
  ])("user note: %j", (note, expected) => {
    const before = JSON.stringify({ user_note: note });
    const { text } = scrubBundle(before);
    expect(JSON.parse(text).user_note).toBe(expected ?? note);
    expect(unexpectedDifference(before, text)).toBeNull();
  });

  it("stays linear on crafted lines", () => {
    const n = 200_000;
    const lines = [
      `password=${" ".repeat(n)}`,
      `password${" ".repeat(n)}`,
      `password="${"\\a ".repeat(n)}`,
      "token=1 ".repeat(n / 8),
      "auth= bearer ".repeat(n / 12),
      "a-a.".repeat(n / 4),
      `://${"a:".repeat(n / 2)}`,
      "?a_".repeat(n / 3),
      "$a$".repeat(n / 3),
    ];
    for (const line of lines) {
      const start = performance.now();
      scrubBundle(JSON.stringify({ klipper_log: `$ :// ${line}` }));
      expect(performance.now() - start, line.slice(0, 12)).toBeLessThan(250);
    }
  });
});

describe("POST /v1/debug-bundle", () => {
  it("replaces a bundle with credentials by a clean copy, keeping its metadata", async () => {
    const h = harness();
    const { status, code, atResponse } = await h.upload(gzipSync(DIRTY));
    expect(status).toBe(201);
    expect(atResponse.customMetadata.scrub).toBe("pending");
    expect(textOf(atResponse)).toBe(DIRTY);
    await Promise.all(h.waits);

    const { scrub: _, ...metadata } = atResponse.customMetadata;
    expect(textOf(h.objects.get(code)!)).toBe(CLEAN);
    expect(h.objects.get(code)!.customMetadata).toEqual(metadata);
    expect(metadata).toMatchObject({ version: "1.0.2", printer_model: "AD5M", platform: "ad5m" });

    const res = await h.call(`https://x/v1/debug-bundle/${code}`, { headers: { "X-Admin-Key": "admin" } });
    expect(res.headers.get("Content-Encoding")).toBeNull();
    expect(await res.text()).toBe(CLEAN);
  });

  it("starts the scrub only after a slow notification and the response", async () => {
    vi.stubGlobal("fetch", async () => {
      await new Promise((resolve) => setTimeout(resolve, 250));
      return new Response("{}");
    });
    try {
      const h = harness({ RESEND_API_KEY: "fake", NOTIFICATION_EMAIL: "to@example.com" });
      const { code, atResponse } = await h.upload(gzipSync(DIRTY));
      expect(atResponse.etag).toBe("etag1");
      expect(atResponse.customMetadata.scrub).toBe("pending");
      await Promise.all(h.waits);
      expect(textOf(h.objects.get(code)!)).toBe(CLEAN);
    } finally {
      vi.unstubAllGlobals();
    }
  });

  it("marks a log bundle whose only credential follows a newline", async () => {
    const h = harness();
    const { code } = await h.upload(gzipSync(JSON.stringify({ moonraker_log: `[power x]\nuser: ${HUE}` })));
    await Promise.all(h.waits);
    expect(textOf(h.objects.get(code)!)).not.toMatch(SECRETS);
  });

  it("keeps a clean bundle's bytes and clears its mark", async () => {
    const h = harness();
    const body = gzipSync(CLEAN);
    const { code } = await h.upload(body);
    await Promise.all(h.waits);
    const stored = h.objects.get(code)!;
    expect(Buffer.from(stored.bytes)).toEqual(body);
    expect(stored.httpMetadata.contentEncoding).toBe("gzip");
    expect(stored.customMetadata).not.toHaveProperty("scrub");
  });

  it("keeps the upload, marked, when it cannot be scrubbed", async () => {
    const failing = harness();
    failing.failPut.from = 2;
    const kept = await failing.upload(gzipSync(DIRTY));
    await Promise.all(failing.waits);
    expect(kept.status).toBe(201);
    expect(textOf(failing.objects.get(kept.code)!)).toBe(DIRTY);
    expect(await pendingCodes(failing.store)).toEqual([kept.code]);
  });

  it("refuses a body that is not a gzipped JSON object, storing nothing", async () => {
    for (const body of [gzipSync("{not json"), gzipSync("[1]"), new TextEncoder().encode("not gzip")]) {
      const h = harness();
      expect((await h.upload(body)).status).toBe(400);
      expect(h.objects.size).toBe(0);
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
      expect(await pendingCodes(h.store)).toEqual(["NEWMETA2"]);
      expect(readdirSync(dir).sort()).toEqual(["NEWMETA2.json.gz", "NQMETA22.json.gz"]);
      // The backup from the first run is the same original, so a second run accepts it.
      expect(await scrubStored(h.store, "NEWMETA2", dir)).toContain("replaced");
    } finally {
      rmSync(dir, { recursive: true });
    }
  });

  it("replaces nothing when the backup already there is not this bundle's", async () => {
    const dir = mkdtempSync(join(tmpdir(), "scrub-"));
    try {
      const h = harness();
      put(h, "NEWMETA2", {});
      for (const bad of [Buffer.from("cut short"), gzipSync(DIRTY).subarray(0, 100), gzipSync('{"a":1}')]) {
        writeFileSync(join(dir, "NEWMETA2.json.gz"), bad);
        await expect(scrubStored(h.store, "NEWMETA2", dir)).rejects.toThrow("not replaced");
        expect(h.objects.get("NEWMETA2")!.etag).toBe("old");
      }
      chmodSync(dir, 0o750);
      expect(() => prepareBackupDir(dir)).toThrow("0700");
      prepareBackupDir(join(dir, "new"));
      expect(existsSync(join(dir, "new"))).toBe(true);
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
    expect(await attempt("admin", "old", gzipSync("{not json"))).toBe(400);
    expect(await attempt("admin", "old", gzipSync(`"${" ".repeat(17 * 1024 * 1024)}"`))).toBe(400);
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
    const line = (log: string) => JSON.stringify({ klipper_log: log });
    for (const [before, after] of [
      ["'api_key': 'x', 'port': 80", "'api_key': [REDACTED]"],
      ["GET /a?token=x HTTP/1.1 200", "GET /a?token=[REDACTED]"],
      ["http://a:b@host/path", "http://[REDACTED]"],
      ["password = ab cd", "password = [REDACTED] cd"],
      [`user: ${HUE} on`, "user: [REDACTED]"],
    ]) {
      expect(unexpectedDifference(line(before), line(after)), before).not.toBeNull();
    }
  });
});
