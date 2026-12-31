// SPDX-License-Identifier: GPL-3.0-or-later
// Debug bundles carry their device's tag, and only the admin key with the switch on deletes them.

import { describe, it, expect, vi } from "vitest";
import worker from "../index";
import { deviceTag } from "../../../shared/device";

const DEVICE = "5bf9f4b3d98cb33a5ebe525a345f3fd2ea295b6d2c23b29eeb04f1139289ef96";

function setup(enabled = "true") {
  const objects = new Map<string, { customMetadata?: Record<string, string> }>();
  const env = {
    ADMIN_API_KEY: "admin",
    INGEST_API_KEY: "ingest",
    DELETIONS_ENABLED: enabled,
    DEBUG_BUNDLE_LIMITER: { limit: async () => ({ success: true }) },
    DEBUG_BUNDLES: {
      async put(key: string, _body: unknown, opts: { customMetadata?: Record<string, string> }) {
        objects.set(key, { customMetadata: opts.customMetadata });
      },
      async head(key: string) {
        return objects.get(key) ?? null;
      },
      async delete(keys: string[]) {
        for (const k of keys) objects.delete(k);
      },
    },
  };
  const call = (path: string, init: RequestInit) =>
    worker.fetch(new Request(`https://crash.helixscreen.org${path}`, init), env as never, {
      waitUntil: () => {},
    } as never);
  const del = (body: unknown, key = "admin") =>
    call("/v1/debug-bundle/delete", { method: "POST", headers: { "X-Admin-Key": key }, body: JSON.stringify(body) });
  return { objects, call, del };
}

const gzip = async (text: string) =>
  new Response(new Blob([text]).stream().pipeThrough(new CompressionStream("gzip"))).arrayBuffer();

describe("debug bundle deletion", () => {
  it("tags a new bundle with its device, never with the id", async () => {
    vi.spyOn(console, "error").mockImplementation(() => {});
    const { objects, call } = setup();
    const res = await call("/v1/debug-bundle", {
      method: "POST",
      headers: { "X-API-Key": "ingest" },
      body: await gzip(JSON.stringify({ version: "1.2.0", device_id: DEVICE })),
    });
    expect(res.status).toBe(201);
    const [stored] = [...objects.values()];
    expect(stored.customMetadata?.device_tag).toBe(await deviceTag(DEVICE));
    expect(JSON.stringify(stored.customMetadata)).not.toContain(DEVICE);
  });

  it("deletes the tag's bundles and untagged ones named with it, and nothing of another device", async () => {
    vi.spyOn(console, "log").mockImplementation(() => {});
    const { objects, del } = setup();
    const tag = await deviceTag(DEVICE);
    objects.set("MINE2345", { customMetadata: { device_tag: tag } });
    objects.set("OLDB2345", { customMetadata: {} });
    objects.set("THEM2345", { customMetadata: { device_tag: "0".repeat(16) } });

    expect((await del({ device_tag: tag, codes: ["MINE2345"] }, "ingest")).status).toBe(401);
    expect((await del({ device_tag: tag, codes: ["MINE2345", "THEM2345"] })).status).toBe(400);
    expect(objects.size).toBe(3);
    expect((await del({ device_tag: tag, codes: ["MINE2345", "OLDB2345"] })).status).toBe(200);
    expect([...objects.keys()]).toEqual(["THEM2345"]);
  });

  it("refuses while the switch is off", async () => {
    const { objects, del } = setup("false");
    const tag = await deviceTag(DEVICE);
    objects.set("MINE2345", { customMetadata: { device_tag: tag } });
    expect((await del({ device_tag: tag, codes: ["MINE2345"] })).status).toBe(503);
    expect(objects.size).toBe(1);
  });
});
