// SPDX-License-Identifier: GPL-3.0-or-later
// Tests for telemetry worker endpoints.

import { describe, it, expect, vi, beforeEach } from "vitest";
import { ERROR_EVENTS_PER_DEVICE_PER_DAY } from "../flood_cap";
import worker, { CDN_CRON, ISSUE_SYNC_CRON, LOOP_CRON, RELEASE_CRON, WEEKLY_LOOP_CRON, configuredFeature, deriveFeatureAdoption } from "../index";
import { readFileSync } from "node:fs";
import { resolve } from "node:path";
import { col } from "../schema";
import { mapEventToDataPoints } from "../analytics";
import * as queries from "../queries";
import { parseRange } from "../queries";
import { buildReconcileTable, countR2Points, parseEnvValue } from "../../scripts/reconcile";
import { compareVersions } from "../versions";
import { compareVersions as dashboardCompareVersions } from "../../../analytics-dashboard/src/utils/chart";

// Mock the executeQuery function so dashboard tests don't hit real Cloudflare API
vi.mock("../queries", async (importOriginal) => {
  const actual = await importOriginal() as Record<string, unknown>;
  return {
    ...actual,
    executeQuery: vi.fn(),
  };
});

import { executeQuery } from "../queries";
const mockExecuteQuery = vi.mocked(executeQuery);

// ---------- Mock R2 helpers ----------

interface StoredObject {
  key: string;
  body: string;
  size: number;
  uploaded: Date;
  httpMetadata?: Record<string, string>;
}

function createMockBucket() {
  const storage = new Map<string, StoredObject>();

  return {
    _storage: storage,

    async put(key: string, value: string, opts?: { httpMetadata?: Record<string, string> }) {
      storage.set(key, {
        key,
        body: value,
        size: value.length,
        uploaded: new Date(),
        httpMetadata: opts?.httpMetadata,
      });
    },

    async get(key: string) {
      const obj = storage.get(key);
      if (!obj) return null;
      return {
        key: obj.key,
        size: obj.size,
        uploaded: obj.uploaded,
        text: async () => obj.body,
        body: new ReadableStream({
          start(controller) {
            controller.enqueue(new TextEncoder().encode(obj.body));
            controller.close();
          },
        }),
      };
    },

    async list(opts?: { prefix?: string; cursor?: string; limit?: number }) {
      const prefix = opts?.prefix ?? "";
      const limit = opts?.limit ?? 1000;
      const objects = Array.from(storage.values())
        .filter((o) => o.key.startsWith(prefix))
        .slice(0, limit)
        .map((o) => ({ key: o.key, size: o.size, uploaded: o.uploaded }));
      return { objects, truncated: false, cursor: undefined };
    },

    async delete(keys: string | string[]) {
      for (const k of Array.isArray(keys) ? keys : [keys]) storage.delete(k);
    },
  };
}

// ---------- Mock Analytics Engine ----------

function createMockAnalyticsEngine() {
  const points: Array<{ blobs?: string[]; doubles?: number[]; indexes?: string[] }> = [];
  return {
    _points: points,
    writeDataPoint: vi.fn((point: { blobs?: string[]; doubles?: number[]; indexes?: string[] }) => {
      points.push(point);
    }),
  };
}

// ---------- Test env factory ----------

function createMockRateLimiter(shouldLimit = false) {
  return {
    limit: async (_opts: { key: string }) => ({ success: !shouldLimit }),
  };
}

function createEnv(overrides?: Partial<{
  INGEST_API_KEY: string;
  ADMIN_API_KEY: string;
  TELEMETRY_BUCKET: ReturnType<typeof createMockBucket>;
  INGEST_LIMITER: ReturnType<typeof createMockRateLimiter>;
  TELEMETRY_ANALYTICS: ReturnType<typeof createMockAnalyticsEngine>;
  CLOUDFLARE_ACCOUNT_ID: string;
  HELIX_ANALYTICS_READ_TOKEN: string;
}>) {
  return {
    INGEST_API_KEY: "test-ingest-key",
    ADMIN_API_KEY: "test-admin-key",
    TELEMETRY_BUCKET: createMockBucket(),
    INGEST_LIMITER: createMockRateLimiter(),
    DELETIONS_LIMITER: createMockRateLimiter(),
    TELEMETRY_ANALYTICS: createMockAnalyticsEngine(),
    CLOUDFLARE_ACCOUNT_ID: "test-account-id",
    HELIX_ANALYTICS_READ_TOKEN: "test-api-token",
    ...overrides,
  };
}

// ---------- Request helpers ----------

function makeRequest(url: string, init?: RequestInit): Request {
  return new Request(`https://telemetry.helixscreen.org${url}`, init);
}

function validEvent(overrides?: Record<string, unknown>) {
  return {
    schema_version: 1,
    event: "app.started",
    device_id: "device-abc-123",
    timestamp: "2026-01-15T10:30:00Z",
    ...overrides,
  };
}

function ingestRequest(body: unknown, apiKey = "test-ingest-key") {
  return makeRequest("/v1/events", {
    method: "POST",
    headers: {
      "Content-Type": "application/json",
      "X-API-Key": apiKey,
    },
    body: JSON.stringify(body),
  });
}

// ---------- Tests ----------

describe("health, preflight and unknown routes", () => {
  it("reports healthy with the deployed git sha, open to any origin", async () => {
    const res = await worker.fetch(makeRequest("/health"), createEnv());
    expect(res.status).toBe(200);
    expect(await res.json()).toEqual({ status: "healthy", git_sha: "unknown" });
    expect(res.headers.get("Access-Control-Allow-Origin")).toBe("*");
    const deployed = await worker.fetch(makeRequest("/health"), { ...createEnv(), GIT_SHA: "abc1234" });
    expect(await deployed.json()).toEqual({ status: "healthy", git_sha: "abc1234" });
  });

  it("answers a preflight on any path with 204", async () => {
    for (const path of ["/v1/events", "/any/random/path"]) {
      const res = await worker.fetch(makeRequest(path, { method: "OPTIONS" }), createEnv());
      expect(res.status, path).toBe(204);
      expect(res.headers.get("Access-Control-Allow-Methods"), path).toContain("POST");
      expect(res.headers.get("Access-Control-Allow-Headers"), path).toContain("X-API-Key");
    }
  });

  it("answers an unknown path with 404", async () => {
    const res = await worker.fetch(makeRequest("/nonexistent"), createEnv());
    expect(res.status).toBe(404);
    expect((await res.json()).error).toBe("Not found");
  });
});

describe("admin routes", () => {
  it("refuses no key, a wrong key and the ingest key on every one, before doing anything", async () => {
    const dashboard = [
      "overview", "adoption", "prints", "crashes", "crash-list", "memory", "memory-warnings", "hardware",
      "engagement", "reliability", "stability", "releases", "fleet/retention", "performance", "features",
      "usage/features", "usage/first-use", "usage/time", "friction", "ux", "health", "releases/index",
      "releases/compare", "ops", "reports", "reports/2026-W42", "devices", `device/${"ab".repeat(32)}`,
    ];
    const routes: [string, string][] = [
      ["GET", "/v1/events/list"],
      ["GET", "/v1/events/get?key=events/2026/01/15/test.json"],
      ...dashboard.map((p): [string, string] => ["GET", `/v1/dashboard/${p}`]),
      ["POST", "/v1/admin/loop/run?mode=daily"],
      ["GET", "/v1/admin/ae-counts?date=2026-10-12"],
      ["POST", "/v1/admin/cdn-snapshot"],
    ];
    mockExecuteQuery.mockReset();
    const env = createEnv();
    for (const [method, path] of routes) {
      for (const key of [undefined, "wrong-key", "test-ingest-key"]) {
        const res = await worker.fetch(makeRequest(path, { method, headers: key ? { "X-API-Key": key } : {} }), env as never);
        expect(res.status, `${method} ${path} with ${key ?? "no key"}`).toBe(401);
      }
    }
    expect(mockExecuteQuery).not.toHaveBeenCalled();
    expect(env.TELEMETRY_BUCKET._storage.size).toBe(0);
  });
});

describe("POST /v1/events (ingestion)", () => {
  let env: ReturnType<typeof createEnv>;

  beforeEach(() => {
    env = createEnv();
  });

  // -- Auth --

  it("takes only the ingest key", async () => {
    for (const key of [undefined, "wrong-key", "test-admin-key"]) {
      const headers: Record<string, string> = { "Content-Type": "application/json", ...(key ? { "X-API-Key": key } : {}) };
      const res = await worker.fetch(makeRequest("/v1/events", { method: "POST", headers, body: JSON.stringify([validEvent()]) }), env);
      expect(res.status, key ?? "no key").toBe(401);
    }
  });

  // -- Rate limiting --

  it("returns 429 when rate limited", async () => {
    const limitedEnv = createEnv({ INGEST_LIMITER: createMockRateLimiter(true) });
    const res = await worker.fetch(ingestRequest([validEvent()]), limitedEnv);
    expect(res.status).toBe(429);
    const body = await res.json() as { error: string };
    expect(body.error).toContain("Rate limit");
  });

  // -- Bad requests --

  it("refuses a bad request with a status and a reason", async () => {
    const post = (body: string, type = "application/json") =>
      makeRequest("/v1/events", { method: "POST", headers: { "Content-Type": type, "X-API-Key": "test-ingest-key" }, body });
    const batch = (...events: unknown[]) => post(JSON.stringify(events));
    // [case, request, status, what the error says]
    const table: [string, Request, number, string][] = [
      ["GET", makeRequest("/v1/events", { headers: { "X-API-Key": "test-ingest-key" } }), 405, ""],
      ["not JSON content", post(JSON.stringify([validEvent()]), "text/plain"), 400, "application/json"],
      ["invalid JSON", post("not json{{{"), 400, "Invalid JSON"],
      ["non-array body", post(JSON.stringify({ not: "an array" })), 400, "array"],
      ["empty array", batch(), 400, "1-20"],
      ["21 events", batch(...Array.from({ length: 21 }, () => validEvent())), 400, "1-20"],
      ["no schema_version", batch(validEvent({ schema_version: undefined })), 400, "schema_version"],
      ["string schema_version", batch(validEvent({ schema_version: "1" })), 400, "schema_version"],
      ["no event name", batch(validEvent({ event: "" })), 400, "event"],
      ["no device_id", batch(validEvent({ device_id: "" })), 400, "device_id"],
      ["no timestamp", batch(validEvent({ timestamp: "" })), 400, "timestamp"],
      ["string event", batch("not an object"), 400, "must be an object"],
      ["null event", batch(null), 400, ""],
      ["second event bad", batch(validEvent(), validEvent({ event: "" })), 400, "event[1]"],
    ];
    for (const [name, request, status, says] of table) {
      const res = await worker.fetch(request, env);
      expect(res.status, name).toBe(status);
      expect((await res.json()).error, name).toContain(says);
    }
    expect(env.TELEMETRY_BUCKET._storage.size).toBe(0);
  });

  // -- Happy path --

  it("stores a full batch of 20 as sent, under events/", async () => {
    const events = Array.from({ length: 20 }, (_, i) => validEvent({ event: `event.${i}` }));
    const res = await worker.fetch(ingestRequest(events), env);
    expect(res.status).toBe(200);
    expect(await res.json()).toMatchObject({ status: "ok", stored: 20 });
    const stored = Array.from(env.TELEMETRY_BUCKET._storage.values());
    expect(stored).toHaveLength(1);
    expect(stored[0].key).toMatch(/^events\/\d{4}\/\d{2}\/\d{2}\/\d+-[0-9a-f]+-[0-9a-f]{16}\.json$/);
    expect(JSON.parse(stored[0].body)).toEqual(events);
  });

  it("answers 500 when R2 fails, writing nothing to Analytics Engine", async () => {
    const failBucket = createMockBucket();
    failBucket.put = vi.fn().mockRejectedValue(new Error("R2 down"));
    const failEnv = createEnv({ TELEMETRY_BUCKET: failBucket });
    const res = await worker.fetch(ingestRequest([validEvent()]), failEnv);
    expect(res.status).toBe(500);
    expect((await res.json()).error).toContain("Failed to store");
    expect(failEnv.TELEMETRY_ANALYTICS.writeDataPoint).not.toHaveBeenCalled();
  });
});

describe("GET /v1/events/list (admin listing)", () => {
  let env: ReturnType<typeof createEnv>;

  beforeEach(() => {
    env = createEnv();
  });

  function listRequest(params = "", apiKey = "test-admin-key") {
    return makeRequest(`/v1/events/list${params ? "?" + params : ""}`, {
      headers: { "X-API-Key": apiKey },
    });
  }

  // -- Prefix validation --

  it("rejects prefix not starting with events/", async () => {
    const res = await worker.fetch(listRequest("prefix=secrets/"), env);
    expect(res.status).toBe(400);
    const data = await res.json();
    expect(data.error).toContain("events/");
  });

  it("rejects directory traversal prefix", async () => {
    const res = await worker.fetch(listRequest("prefix=../etc/"), env);
    expect(res.status).toBe(400);
  });

  // -- Happy path --

  it("lists stored events under events/, passing R2 a limit of 1 to 1000", async () => {
    await worker.fetch(ingestRequest([validEvent()]), env);
    const listSpy = vi.spyOn(env.TELEMETRY_BUCKET, "list");
    // [query, the limit R2 is asked for]
    const table: [string, number][] = [
      ["", 1000],
      ["prefix=events/", 1000],
      ["limit=5", 5],
      ["limit=5000", 1000],
      ["limit=0", 1000],
      ["limit=-5", 1],
    ];
    for (const [query, limit] of table) {
      listSpy.mockClear();
      const res = await worker.fetch(listRequest(query), env);
      expect(res.status, query).toBe(200);
      expect(listSpy.mock.calls[0][0], query).toMatchObject({ prefix: "events/", limit });
      const data = await res.json();
      expect(data.truncated, query).toBe(false);
      expect(data.keys, query).toEqual([{ key: expect.stringMatching(/^events\//), size: expect.any(Number), uploaded: expect.any(String) }]);
    }
  });
});

describe("GET /v1/events/get (admin download)", () => {
  let env: ReturnType<typeof createEnv>;

  beforeEach(() => {
    env = createEnv();
  });

  function getRequest(params = "", apiKey = "test-admin-key") {
    return makeRequest(`/v1/events/get${params ? "?" + params : ""}`, {
      headers: { "X-API-Key": apiKey },
    });
  }

  // -- Key validation --

  it("refuses a key outside events/*.json", async () => {
    for (const query of ["", "key=secrets/data.json", "key=events/2026/01/data.txt", "key=events/2026/01/15/data"]) {
      const res = await worker.fetch(getRequest(query), env);
      expect(res.status, query).toBe(400);
      expect((await res.json()).error, query).toContain("Invalid key");
    }
  });

  // -- Happy path --

  it("returns a stored batch as JSON, and 404 for a key it does not have", async () => {
    await worker.fetch(ingestRequest([validEvent()]), env);
    const storedKey = Array.from(env.TELEMETRY_BUCKET._storage.keys())[0];
    const res = await worker.fetch(getRequest(`key=${storedKey}`), env);
    expect(res.status).toBe(200);
    expect(res.headers.get("Content-Type")).toBe("application/json");
    expect(res.headers.get("Access-Control-Allow-Origin")).toBe("*");
    expect(JSON.parse(await res.text())).toEqual([validEvent()]);

    const missing = await worker.fetch(getRequest("key=events/2026/01/15/nonexistent.json"), env);
    expect(missing.status).toBe(404);
    expect((await missing.json()).error).toBe("Not found");
  });
});

describe("GET /v1/symbols/:version", () => {
  let env: ReturnType<typeof createEnv>;

  beforeEach(() => {
    env = createEnv();
  });

  it("returns platforms for a valid version", async () => {
    // Pre-populate symbol files
    await env.TELEMETRY_BUCKET.put("symbols/v1.2.3/linux-arm.sym", "data");
    await env.TELEMETRY_BUCKET.put("symbols/v1.2.3/linux-x86_64.sym", "data");

    const res = await worker.fetch(makeRequest("/v1/symbols/1.2.3"), env);
    expect(res.status).toBe(200);
    const data = await res.json();
    expect(data.version).toBe("1.2.3");
    expect(data.platforms).toContain("linux-arm");
    expect(data.platforms).toContain("linux-x86_64");
  });

  it("returns empty platforms when no symbols exist", async () => {
    const res = await worker.fetch(makeRequest("/v1/symbols/9.9.9"), env);
    expect(res.status).toBe(200);
    const data = await res.json();
    expect(data.platforms).toEqual([]);
  });

  it("rejects invalid version format", async () => {
    // Use a version string that fails the regex but stays in the path
    const res = await worker.fetch(makeRequest("/v1/symbols/bad version!@#"), env);
    expect(res.status).toBe(400);
    const data = await res.json();
    expect(data.error).toContain("Invalid version");
  });

  it("rejects non-GET method", async () => {
    const res = await worker.fetch(
      makeRequest("/v1/symbols/1.0.0", { method: "POST" }),
      env,
    );
    expect(res.status).toBe(405);
  });
});

// ---------- Analytics Engine dual-write ----------

describe("Analytics Engine dual-write", () => {
  let env: ReturnType<typeof createEnv>;

  beforeEach(() => {
    env = createEnv();
  });

  it("caps one device's error events per day, keeping the raw batch in R2", async () => {
    const device = "c".repeat(64);
    const flood = Array.from({ length: 20 }, () =>
      validEvent({ event: "error_encountered", device_id: device, category: "websocket", code: "parse_error" }),
    );
    let capped = 0;
    for (let i = 0; i < ERROR_EVENTS_PER_DEVICE_PER_DAY / 20 + 1; i++) {
      const res = await worker.fetch(ingestRequest(flood), env);
      capped += ((await res.json()) as { capped?: number }).capped ?? 0;
    }
    expect(env.TELEMETRY_ANALYTICS.writeDataPoint).toHaveBeenCalledTimes(ERROR_EVENTS_PER_DEVICE_PER_DAY);
    expect(capped).toBe(20);
    const raw = Array.from(env.TELEMETRY_BUCKET._storage.keys()).filter((k) => k.startsWith("events/"));
    expect(raw).toHaveLength(ERROR_EVENTS_PER_DEVICE_PER_DAY / 20 + 1);
  });

  it("stores a pre-envelope error with the version and platform of its upload, R2 keeping it bare", async () => {
    const device = "d".repeat(64);
    const error = validEvent({ event: "error_encountered", schema_version: 2, device_id: device, category: "ui", code: "subject_type_mismatch" });
    const snapshot = validEvent({ event: "memory_snapshot", schema_version: 2, device_id: device, app_version: "0.99.118", app_platform: "creator5" });
    const res = await worker.fetch(ingestRequest([error, snapshot]), env);
    expect(res.status).toBe(200);
    const errorPoint = env.TELEMETRY_ANALYTICS._points.find((p) => p.indexes?.[0] === "error_encountered");
    // blob2 is app_version, blob3 app_platform.
    expect(errorPoint?.blobs?.slice(1, 3)).toEqual(["0.99.118", "creator5"]);
    const raw = Array.from(env.TELEMETRY_BUCKET._storage.values()).find((o) => o.key.startsWith("events/"));
    expect(JSON.parse(raw?.body ?? "[]")[0]).not.toHaveProperty("app_version");
  });

  it("still accepts a batch when Analytics Engine throws or is not bound", async () => {
    const throwing = createMockAnalyticsEngine();
    throwing.writeDataPoint = vi.fn(() => {
      throw new Error("Analytics Engine down");
    });
    const table: [string, unknown][] = [["throws", throwing], ["not bound", undefined]];
    for (const [name, binding] of table) {
      const res = await worker.fetch(ingestRequest([validEvent()]), createEnv({ TELEMETRY_ANALYTICS: binding as never }));
      expect(res.status, name).toBe(200);
      expect((await res.json()).status, name).toBe("ok");
    }
  });
});

// ---------- mapEventToDataPoints unit tests ----------

describe("mapEventToDataPoints", () => {
  /** The values an event's first data point holds in the columns of those fields. */
  function read(event: Record<string, unknown>, fields: string[]) {
    const dp = mapEventToDataPoints({ device_id: "dev", ...event } as never)[0];
    return Object.fromEntries(
      fields.map((f) => {
        const column = col(dp.indexes![0], f);
        const values = column.startsWith("blob") ? dp.blobs! : dp.doubles!;
        return [f, values[Number(column.replace(/\D+/, "")) - 1]];
      }),
    );
  }

  it("writes what a client sends into the columns of those fields", () => {
    const hang = { event: "error_encountered", category: "ui", code: "main_loop_hang" };
    // [case, event, field -> stored value]
    const table: [string, Record<string, unknown>, Record<string, unknown>][] = [
      [
        "session, flat",
        { event: "session", version: "0.9.19", platform: "linux-arm", printer_model: "Voron 2.4", kinematics: "corexy", ram_total_mb: 1024, cpu_cores: 4 },
        { device_id: "dev", app_version: "0.9.19", app_platform: "linux-arm", printer_model: "Voron 2.4", kinematics: "corexy", ram_total_mb: 1024, cpu_cores: 4 },
      ],
      [
        "session, nested app",
        { event: "session", app: { version: "1.1.0", platform: "mips", board: "creator5-pro", zip_tool: "python", gl_renderer: "llvmpipe", gl_software: true, gcode_render_mode: "3d", gpu_3d_blocked: false } },
        { app_version: "1.1.0", app_platform: "mips", app_board: "creator5-pro", zip_tool: "python", gl_renderer: "llvmpipe", gl_software: "1", gcode_render_mode: "3d", gpu_3d_blocked: "0" },
      ],
      [
        "crash, flat app_version",
        { event: "crash", app_version: "0.9.9", app_platform: "pi", app_board: "creator5-pro", signal_name: "SIGSEGV", fault_addr: "0x10", signal_number: 11, uptime_sec: 325, backtrace_depth: 15 },
        { app_version: "0.9.9", app_platform: "pi", app_board: "creator5-pro", signal_name: "SIGSEGV", fault_addr: "0x10", signal: 11, uptime_sec: 325, backtrace_depth: 15 },
      ],
      ["nested version over flat", { event: "crash", app: { version: "nested" }, app_version: "flat" }, { app_version: "nested" }],
      [
        "print outcome",
        { event: "print_outcome", outcome: "cancelled", filament_type: "PLA", app_version: "0.10.0", duration_sec: 3600, nozzle_temp: 210, bed_temp: 60, filament_used_mm: 15000, phases_completed: 8, cancel_origin: "in_app", failure_class: "thermal_runaway", progress_pct: 0, days_since_coach: 0, days_since_pa_tower: 31, days_since_calibration: 4 },
        { outcome: "cancelled", filament_type: "PLA", app_version: "0.10.0", duration_sec: 3600, nozzle_temp: 210, bed_temp: 60, filament_used_mm: 15000, phases_completed: 8, cancel_origin: "in_app", failure_class: "thermal_runaway", progress_pct: 1, days_since_coach: 1, days_since_pa_tower: 32, days_since_calibration: 5 },
      ],
      [
        "hang",
        { ...hang, active_panel: 3, active_overlay: "print_file_detail", gl_renderer: "llvmpipe", gl_software: true, pressure_level: "critical", mem_available_mb: 19, major_faults: 81234, main_state: "S", main_wchan: "futex" },
        { active_panel: 4, active_overlay: "print_file_detail", gl_renderer: "llvmpipe", gl_software: "1", pressure_level: "critical", mem_available_mb: 20, major_faults: 81235, main_state: "S", main_wchan: "futex" },
      ],
      ["hang on the home panel, nothing free", { ...hang, active_panel: 0, mem_available_mb: 0, major_faults: 0 }, { active_panel: 1, mem_available_mb: 1, major_faults: 1 }],
      ["hang before any panel", { ...hang, active_panel: -1 }, { active_panel: 0 }],
      [
        "memory warning",
        { event: "memory_warning", level: "critical", top_processes: [{ name: "python3", rss_mb: 210 }, { name: "helix-screen", rss_mb: 48 }] },
        { level: "critical", top_processes: "python3:210,helix-screen:48", top_process_rss_mb: 210 },
      ],
      [
        "hardware profile",
        { event: "hardware_profile", app: { version: "0.99.110", platform: "k1" }, printer: { detected_model: "Voron 2.4", kinematics: "corexy" }, mcus: { primary: "stm32f446" }, probe: { type: "beacon" }, ams: { type: "afc" }, macros: { total_count: 42 } },
        { app_version: "0.99.110", app_platform: "k1", printer_model: "Voron 2.4", kinematics: "corexy", mcu_chip: "stm32f446", probe_type: "beacon", ams_type: "afc", macro_count: 42 },
      ],
      [
        "update failed",
        { event: "update_failed", reason: "corrupt_download", version: "0.99.103", from_version: "0.99.100", platform: "ad5m", http_code: 200, file_size: 1048576, exit_code: 127 },
        // The running version, not the target: the version filter reads it (#993).
        { from_version: "0.99.100", app_platform: "ad5m", reason: "corrupt_download", version: "0.99.103", http_code: 200, file_size: 1048576, exit_code: 127 },
      ],
      [
        "update succeeded",
        { event: "update_success", version: "0.99.103", from_version: "0.99.100", platform: "pi" },
        { version: "0.99.103", app_platform: "pi", from_version: "0.99.100" },
      ],
    ];
    for (const [name, event, stored] of table) {
      expect(read(event, Object.keys(stored)), name).toEqual(stored);
    }
  });

  it("tells true, false and never sent apart", () => {
    const hardware = { event: "hardware_profile" };
    const outcome = { event: "print_outcome" };
    const session = (app: object) => ({ event: "session", app });
    // [field, event with true, with false, without it, what each stores]
    const table: [string, object, object, object, unknown[]][] = [
      ["has_helix_macros", { ...hardware, macros: { has_helix_macros: true } }, { ...hardware, macros: { has_helix_macros: false } }, { ...hardware, macros: {} }, ["1", "0", ""]],
      ["moonraker_is_local", { ...hardware, moonraker_is_local: true }, { ...hardware, moonraker_is_local: false }, hardware, ["1", "0", ""]],
      ["gl_software", session({ gl_software: true }), session({ gl_software: false }), session({}), ["1", "0", ""]],
      ["cancelled_first_layer", { ...outcome, cancelled_first_layer: true }, { ...outcome, cancelled_first_layer: false }, outcome, [2, 1, 0]],
    ];
    for (const [field, yes, no, absent, stored] of table) {
      expect([yes, no, absent].map((e) => read(e as Record<string, unknown>, [field])[field]), field).toEqual(stored);
    }
  });

  it("leaves a column empty for a client that does not send its field", () => {
    const table: [Record<string, unknown>, Record<string, unknown>][] = [
      [{ event: "session" }, { app_version: "", app_board: "", zip_tool: "", gl_renderer: "", gcode_render_mode: "", ram_total_mb: 0 }],
      [{ event: "crash" }, { app_board: "" }],
      [{ event: "print_outcome" }, { cancel_origin: "", failure_class: "", progress_pct: 0, days_since_coach: 0, days_since_pa_tower: 0, days_since_calibration: 0 }],
      [{ event: "error_encountered", category: "net", code: "timeout" }, { active_panel: 0, mem_available_mb: 0, major_faults: 0, main_state: "", main_wchan: "" }],
      [{ event: "memory_warning" }, { top_processes: "", top_process_rss_mb: 0 }],
    ];
    for (const [event, stored] of table) {
      expect(read(event, Object.keys(stored)), String(event.event)).toEqual(stored);
    }
  });

  it("stores a value outside a fixed list as unknown, so no free text gets in", () => {
    const table: [Record<string, unknown>, string[]][] = [
      [{ event: "session", app: { gcode_render_mode: "fancy" } }, ["gcode_render_mode"]],
      [{ event: "print_outcome", cancel_origin: "mainsail", failure_class: "Heater x" }, ["cancel_origin", "failure_class"]],
      [{ event: "filament_op", backend: "My Box", op: "Lane 3", outcome: "x", error_class: "AFC said no", duration_bucket: "42s" }, ["backend", "op", "outcome", "error_class", "duration_bucket"]],
      [{ event: "calibration_outcome", type: "My mesh", outcome: "ok" }, ["type", "outcome"]],
    ];
    for (const [event, fields] of table) {
      expect(read(event, fields), String(event.event)).toEqual(Object.fromEntries(fields.map((f) => [f, "unknown"])));
    }
    const listed = { backend: "afc", op: "tool_change", outcome: "failed", error_class: "hub", duration_bucket: "30-60s", count: 7 };
    expect(read({ event: "filament_op", ...listed }, Object.keys(listed))).toEqual(listed);
    const calibration = { type: "input_shaper", outcome: "failed", failure_class: "accelerometer", duration_bucket: "5-15min" };
    expect(read({ event: "calibration_outcome", ...calibration }, Object.keys(calibration))).toEqual(calibration);
  });

  it("keeps an unknown event's name", () => {
    const [dp] = mapEventToDataPoints({ event: "custom_thing", device_id: "dev-abc" });
    expect([dp.indexes![0], dp.blobs![0], dp.blobs![1]]).toEqual(["custom_thing", "dev-abc", "custom_thing"]);
  });
});

// ---------- parseRange unit tests ----------

describe("parseRange", () => {
  it("reads days, clamped to 1-90, and takes 30 for anything else", () => {
    const table: [string | null, number][] = [
      ["7d", 7], ["30d", 30], ["90d", 90], [null, 30], ["", 30], ["abc", 30], ["7h", 30], ["0d", 1], ["200d", 90],
    ];
    for (const [range, days] of table) expect(parseRange(range), String(range)).toBe(days);
  });
});

// ---------- Dashboard endpoint tests ----------

describe("Dashboard endpoints", () => {
  let env: ReturnType<typeof createEnv>;

  function dashboardRequest(path: string, apiKey = "test-admin-key") {
    return makeRequest(path, {
      headers: { "X-API-Key": apiKey },
    });
  }

  beforeEach(() => {
    env = createEnv();
    mockExecuteQuery.mockReset();
    // A query no test rules on answers with no rows.
    mockExecuteQuery.mockResolvedValue({ data: [] } as never);
  });

  it("answers 405, 503, 502 or 404 when it cannot serve", async () => {
    const noCreds = createEnv({
      CLOUDFLARE_ACCOUNT_ID: undefined as unknown as string,
      HELIX_ANALYTICS_READ_TOKEN: undefined as unknown as string,
    });
    const overview = "/v1/dashboard/overview";
    const post = makeRequest(overview, { method: "POST", headers: { "X-API-Key": "test-admin-key" } });
    // [case, request, env, query fails, status, what the error says]
    const table: [string, Request, unknown, boolean, number, string][] = [
      ["POST", post, env, false, 405, ""],
      ["no credentials", dashboardRequest(overview), noCreds, false, 503, "not configured"],
      ["query fails", dashboardRequest(overview), env, true, 502, "Analytics query failed"],
      ["unknown path", dashboardRequest("/v1/dashboard/nonexistent"), env, false, 404, ""],
    ];
    for (const [name, request, where, fails, status, says] of table) {
      if (fails) mockExecuteQuery.mockRejectedValue(new Error("SQL API down"));
      else mockExecuteQuery.mockResolvedValue({ data: [] } as never);
      const res = await worker.fetch(request, where as never);
      expect(res.status, name).toBe(status);
      expect((await res.json()).error, name).toContain(says);
    }
  });

  it("serves every endpoint on empty rows, within its query budget", async () => {
    // [endpoint, most queries it may make, its top-level keys, values that must read as no data]
    const table: [string, number, string, object?][] = [
      ["overview", 8, "active_devices total_events crash_rate print_success_rate events_over_time daily_active_devices cumulative_devices cumulative_basis cdn_fleet", { active_devices: 0, total_events: 0, crash_rate: 0, print_success_rate: null, events_over_time: [] }],
      ["adoption", 7, "platforms versions printer_models kinematics boards install_sources host_mods"],
      ["prints", 10, "success_rate_over_time by_filament not_applicable avg_duration_sec by_model by_version start_context"],
      ["crashes", 10, "by_version by_signal avg_uptime_sec by_platform trailing_14d"],
      ["crash-list", 1, "crashes", { crashes: [] }],
      ["memory", 3, "rss_over_time rss_by_platform vm_peak_trend"],
      ["memory-warnings", 6, "total_warnings affected_devices by_level over_time rss_at_warning by_platform recent_warnings"],
      ["hardware", 10, "printer_models kinematics mcu_chips capabilities avg_build_volume avg_counts ram_distribution ams_backends helix_macros moonraker_locality", { helix_macros: { installed: 0, not_installed: 0, reported: 0 }, moonraker_locality: { local: 0, remote: 0, reported: 0 } }],
      ["engagement", 11, "delta_era_devices filter_not_applicable avg_session_sec panel_time session_duration_trend themes dark_vs_light locales brightness widget_placement widget_interactions overlay_visits", { avg_session_sec: null }],
      ["reliability", 6, "delta_era_devices filter_not_applicable uptime_trend disconnect_trend max_disconnect_sec error_categories error_codes", { max_disconnect_sec: null }],
      ["stability", 15, "delta_era_devices filter_not_applicable not_applicable crash_rate_trend by_version by_signal avg_uptime_sec klippy_trend memory_warnings_trend error_categories error_codes crash_clusters errors_by_version recent_crashes display_anomalies"],
      ["releases", 1, "versions adoption not_applicable", { versions: [], adoption: [] }],
      ["releases/compare", 0, "index comparison source reason"],
      ["fleet/retention", 1, "cohorts"],
      ["performance", 9, "fleet_p50_ms fleet_drop_rate high_drop_devices total_devices worst_panel frame_time_trend drop_rate_by_platform drop_rate_by_version jankiest_panels by_platform_version jankiest_by_platform"],
      ["features", 6, "delta_era_devices filter_not_applicable features configured"],
      ["usage/features", 5, "delta_era_devices filter_not_applicable eligible features unused funnels modal_opens split"],
      ["usage/first-use", 2, "delta_era_devices filter_not_applicable features"],
      ["usage/time", 4, "delta_era_devices filter_not_applicable total_sec screens idle_share unattributed_share"],
      ["friction", 9, "delta_era_devices filter_not_applicable not_applicable days disabled_taps touch_misses bounces wizard first_layer alerts camera"],
      ["ux", 6, "delta_era_devices filter_not_applicable most_visited_panel least_visited_panel settings_change_rate_per_device_per_week panel_visits settings_changes settings_defaults"],
      ["health", 21, "fleet releases errors crash_clusters data_health not_applicable"],
      ["devices", 4, "total devices not_applicable"],
    ];
    for (const [endpoint, budget, keys, values] of table) {
      mockExecuteQuery.mockClear();
      const data = await dashboard(`/v1/dashboard/${endpoint}`);
      expect(Object.keys(data), endpoint).toEqual(keys.split(" "));
      expect(mockExecuteQuery.mock.calls.length, endpoint).toBeLessThanOrEqual(budget);
      if (values) expect(data, endpoint).toMatchObject(values);
    }
  });

  /** Answers each query by the first rule whose text the SQL contains; anything else is empty. */
  function mockBySql(rules: Array<[string, Array<Record<string, unknown>>]>) {
    mockExecuteQuery.mockImplementation(async (_config, sql) => {
      for (const [needle, data] of rules) if (sql.includes(needle)) return { data };
      return { data: [] };
    });
  }

  // `any`: each test reads its own endpoint's response shape.
  async function dashboard(path: string): Promise<any> {
    const res = await worker.fetch(dashboardRequest(path), env);
    expect(res.status).toBe(200);
    return res.json();
  }

  it("counts growth from the first-seen register unfiltered, and from the window when filtered", async () => {
    vi.useFakeTimers({ now: new Date("2026-12-08T12:00:00Z"), toFake: ["Date"] });
    try {
      mockBySql([["as new_devices", [{ first_seen: "2026-12-07", new_devices: 1 }]]]);
      const devices = { a: ["2026-05-01", "2026-12-07"], b: ["2026-12-07", "2026-12-07"] };
      await env.TELEMETRY_BUCKET.put("fleet/first_seen.json", JSON.stringify({ since: "2026-09-09", updated: "2026-12-08", devices }));
      const all = await dashboard("/v1/dashboard/overview?range=7d");
      expect(all.cumulative_basis).toEqual({ basis: "first_ever", since: "2026-09-09" });
      expect(all.cumulative_devices[0]).toEqual({ date: "2026-12-01", total: 1 });
      expect(all.cumulative_devices.at(-2)).toEqual({ date: "2026-12-07", total: 2 });
      const filtered = await dashboard("/v1/dashboard/overview?range=7d&platform=pi");
      expect(filtered.cumulative_basis).toEqual({ basis: "window" });
      expect(filtered.cumulative_devices).toEqual([{ date: "2026-12-07", total: 1 }]);
    } finally {
      vi.useRealTimers();
    }
  });

  it("names what a filter leaves unreported, and reads no rate from rows the filter excludes", async () => {
    const crashes: Parameters<typeof mockBySql>[0] = [
      ["as crash_count", [{ crash_count: 0, session_count: 10, active_devices: 1, total_events: 1, successes: 5, total: 10 }]],
      ["as session_count", [{ date: "2026-10-14", ver: "1.0.0", platform: "pi", session_count: 10, device_count: 2 }]],
    ];
    const health: Parameters<typeof mockBySql>[0] = [
      ["LIMIT 8", [{ ver: "1.0.4", devices: 10 }]],
      ["as update_successes", [{ ver: "1.0.4", sessions: 20, crashes: 0, update_failures: 0, update_successes: 0 }]],
      ["index1 as event", [{ ver: "1.0.4", event: "session", devices: 10 }]],
    ];
    const releases: Parameters<typeof mockBySql>[0] = [
      ["as update_successes", [{ ver: "1.0.4", sessions: 20, crashes: 0 }]],
      ["as active_devices", [{ ver: "1.0.4", active_devices: 10 }]],
    ];
    const prints: Parameters<typeof mockBySql>[0] = [["", [{ successes: 5, total: 10 }]]];
    const filtered = (name: string | null) => ({ filter_not_applicable: name });
    // [request, rows, what the response must hold]
    const table: [string, Parameters<typeof mockBySql>[0], object][] = [
      ["overview?model=Voron", crashes, { crash_rate: null }],
      ["overview?model=Voron", prints, { print_success_rate: null }],
      ["overview?platform=pi", crashes, { crash_rate: 0 }],
      ["crashes?model=Voron", crashes, { trailing_14d: { rate: null }, by_platform: [{ rate: null }, { rate: null }] }],
      ["stability?model=Voron", crashes, { crash_rate_trend: [{ rate: null }] }],
      ["health?model=Voron", health, { releases: [{ cur: { devices: 10, crash_rate: null, crash_free: null } }], not_applicable: { crashes: "model", errors: "model", prints: "model", updates: "model" } }],
      ["health?platform=pi", health, { releases: [{ cur: { crash_rate: 0, crash_free: 1 } }], not_applicable: { crashes: null } }],
      ["releases?versions=1.0.4&model=Voron", releases, { versions: [{ active_devices: 10, crash_rate: null, crash_free_devices: null }], not_applicable: { crashes: "model", prints: "model", updates: "model", performance: "model" } }],
      ["stability?model=Voron", [], { not_applicable: { crashes: "model", errors: "model" } }],
      ["stability?board=k1", [], { not_applicable: { crashes: null, errors: null } }],
      ["prints?model=Voron", [], { not_applicable: { prints: "model" } }],
      ["prints", [], { not_applicable: { prints: null } }],
      ["devices?model=Voron", [], { not_applicable: { crashes: "model", prints: "model" } }],
      ["devices?platform=pi", [], { not_applicable: { crashes: null, prints: null } }],
      // Usage kinds carry the model; the connection kinds do not; every delta kind carries the board.
      ["friction?model=Voron", [], { not_applicable: { prints: "model", wizard: "model" }, ...filtered(null) }],
      ...["reliability", "stability"].map((e): [string, [], object] => [`${e}?model=Voron`, [], filtered("model")]),
      ...["engagement", "ux", "features"].map((e): [string, [], object] => [`${e}?model=Voron`, [], filtered(null)]),
      ...["engagement", "ux", "features", "reliability", "stability"].flatMap((e): [string, [], object][] => [
        [e, [], filtered(null)],
        [`${e}?board=k1`, [], filtered(null)],
      ]),
    ];
    for (const [request, rows, holds] of table) {
      mockBySql(rows);
      expect(await dashboard(`/v1/dashboard/${request}`), request).toMatchObject(holds);
    }
  });

  it("refuses bad input before any query", async () => {
    const id = "ab".repeat(32);
    const twentyOne = Array.from({ length: 21 }, (_, i) => `1.0.${i}`).join(",");
    // [request, what the error says]
    const table: [string, string][] = [
      ["usage/features?split=board", ""],
      ["device/abc", "invalid device id"],
      [`device/${id.toUpperCase()}`, "invalid device id"],
      [`device/${id}a`, "invalid device id"],
      ["device/x'%20OR%201=1", "invalid device id"],
      ["releases?versions=", ""],
      [`releases?versions=${twentyOne}`, ""],
    ];
    for (const [request, says] of table) {
      const res = await worker.fetch(dashboardRequest(`/v1/dashboard/${request}`), env as never);
      expect(res.status, request).toBe(400);
      expect(((await res.json()) as { error: string }).error, request).toContain(says);
    }
    expect(mockExecuteQuery).not.toHaveBeenCalled();
  });

  it("asks for five times the crash-list limit, clamped to 1-200", async () => {
    // Deduplication needs the extra rows. 0 and a non-number take the default of 50.
    const table: [string, number][] = [["", 250], ["?limit=500", 1000], ["?limit=-5", 5], ["?limit=0", 250], ["?limit=abc", 250]];
    for (const [query, limit] of table) {
      mockExecuteQuery.mockClear();
      await dashboard(`/v1/dashboard/crash-list${query}`);
      expect(mockExecuteQuery.mock.calls[0][1], query).toMatch(new RegExp(`LIMIT ${limit}\\b`));
    }
  });

  // -- GET /v1/dashboard/devices and /device/<id> --

  describe("device endpoints", () => {
    const ID = "ab".repeat(32);

    it("device page 404s when the device has no rows", async () => {
      mockExecuteQuery.mockResolvedValue({ data: [] });
      const res = await worker.fetch(dashboardRequest(`/v1/dashboard/device/${ID}`), env as never);
      expect(res.status).toBe(404);
    });

    it("device page returns the page for canned rows", async () => {
      mockExecuteQuery
        .mockResolvedValueOnce({
          data: [{ timestamp: "2026-10-03 00:00:00", index1: "crash", blob1: ID, blob2: "1.0.0", blob3: "SIGSEGV", double1: 9 }],
        })
        .mockResolvedValueOnce({ data: [{ version: "1.0.0", first_seen: "2026-10-01 00:00:00", last_seen: "2026-10-03 00:00:00" }] });
      const res = await worker.fetch(dashboardRequest(`/v1/dashboard/device/${ID}`), env as never);
      expect(res.status).toBe(200);
      const page = (await res.json()) as any;
      expect(page.device_id).toBe(ID);
      expect(page.versions).toHaveLength(1);
      expect(page.timeline[0]).toEqual({
        timestamp: "2026-10-03 00:00:00",
        kind: "crash",
        fields: { app_version: "1.0.0", signal_name: "SIGSEGV", uptime_sec: 9 },
      });
      expect(mockExecuteQuery.mock.calls[0][1]).toContain(`blob1 = '${ID}'`);
    });

    it("device list joins counts and carries the filter into the session queries", async () => {
      mockExecuteQuery.mockImplementation(async (_c, sql) => {
        if (sql.includes("argMax")) return { data: [{ device_id: "d1", last_seen: "t", version: "1", platform: "pi", board: "", model: "m", sessions: 2 }] };
        if (sql.includes("count(DISTINCT")) return { data: [{ total: 12 }] };
        if (sql.includes("'crash'")) return { data: [{ device_id: "d1", crashes: 4 }] };
        return { data: [] };
      });
      const res = await worker.fetch(dashboardRequest("/v1/dashboard/devices?platform=pi"), env as never);
      expect(res.status).toBe(200);
      const body = (await res.json()) as any;
      expect(body.total).toBe(12);
      expect(body.devices).toEqual([
        { device_id: "d1", last_seen: "t", version: "1", platform: "pi", board: "", model: "m", sessions: 2, crashes: 4, prints: 0 },
      ]);
      const sessionSql = mockExecuteQuery.mock.calls[0][1] as string;
      expect(sessionSql).toContain(queries.filterFor("session", { platform: "pi" }));
    });
  });

  it("attributes prints without a version to each device's session version", async () => {
    mockBySql([
      ["as update_successes", [{ ver: "0.9.19", sessions: 10 }, { ver: "0.9.18", sessions: 10 }]],
      // Ahead of the print rule: the session query is told apart by its model column.
      ["as model", [{ device_id: "a", model: "K1", ver: "0.9.19" }, { device_id: "b", model: "K1", ver: "0.9.19" }]],
      ["as print_successes", [
        { device_id: "a", ver: "", print_successes: 3, print_total: 4 },
        { device_id: "b", ver: "0.9.18", print_successes: 1, print_total: 2 },
        { device_id: "z", ver: "", print_successes: 0, print_total: 9 },
      ]],
    ]);
    const data = await dashboard("/v1/dashboard/releases?versions=0.9.19,0.9.18");
    const rate = Object.fromEntries(data.versions.map((v: any) => [v.version, v.print_success_rate]));
    expect(rate["0.9.19"]).toBeCloseTo(0.75);
    expect(rate["0.9.18"]).toBeCloseTo(0.5);
  });
});

// ---------- AE per-kind counts ----------

describe("aeCountsQuery", () => {
  it.each(["2026-10-12'; --", "2026-10-1", "20261012", "", "2026-13-45", "2026-02-30"])(
    "rejects %j before building any SQL",
    (bad) => {
      expect(() => queries.aeCountsQuery(bad)).toThrow();
    },
  );
});

describe("GET /v1/admin/ae-counts", () => {
  it("returns the per-kind rows for the date, and 502 when the SQL API fails", async () => {
    const get = () =>
      worker.fetch(makeRequest("/v1/admin/ae-counts?date=2026-10-12", { headers: { "X-API-Key": "test-admin-key" } }), createEnv());
    mockExecuteQuery.mockReset();
    mockExecuteQuery.mockResolvedValue({ data: [{ kind: "session", row_count: 10, weighted: 12, devices: 7 }] } as never);
    const res = await get();
    expect(res.status).toBe(200);
    expect(await res.json()).toEqual({ date: "2026-10-12", kinds: [{ kind: "session", rows: 10, weighted: 12, devices: 7 }] });
    expect(mockExecuteQuery.mock.calls[0][1]).toBe(queries.aeCountsQuery("2026-10-12"));

    mockExecuteQuery.mockRejectedValue(new Error("SQL API down"));
    expect((await get()).status).toBe(502);
  });
});

// ---------- reconcile script ----------

describe("reconcile script", () => {
  it("counts a batch by the AE kind each point lands in", () => {
    const counts = countR2Points([
      [
        { event: "session", device_id: "d1" },
        { event: "settings_snapshot", device_id: "d1", home_widgets: ["temp", "temp", "fan"] },
        { event: "panel_usage", device_id: "d1", panel_time_sec: { home: 5, motion: 3 }, panel_visits: { home: 1, motion: 1, settings: 2 } },
        { event: "settings_changes", device_id: "d1", changes: [{ setting: "a" }, { setting: "b" }] },
      ],
      { events: [{ event: "session", device_id: "d2" }, null, 7] },
      "junk",
    ]);
    expect(counts).toEqual({ session: 2, settings_snapshot: 1, widget_placement: 2, panel_usage: 3, settings_change: 2 });
  });

  it("lists kinds R2 holds by name, then AE-only ones, with the share kept", () => {
    const ae = [
      { kind: "session", rows: 9, weighted: 10, devices: 5 },
      { kind: "panel_usage", rows: 1, weighted: 2, devices: 1 },
      { kind: "ae_only", rows: 3, weighted: 3, devices: 1 },
    ];
    const table = buildReconcileTable({ session: 10, panel_usage: 4, crash: 2 }, ae);
    expect(table.map((r) => [r.kind, r.r2_points, r.ae_rows, r.ae_weighted, r["kept%"]])).toEqual([
      ["crash", 2, 0, 0, "0.0"],
      ["panel_usage", 4, 1, 2, "50.0"],
      ["session", 10, 9, 10, "100.0"],
      ["ae_only", 0, 3, 3, "n/a"],
    ]);
  });

  it("reads a value from env file text, the last assignment winning", () => {
    const table: [string, string | undefined][] = [
      ["# comment\nOTHER=nope\nA=abc123\n", "abc123"],
      ['A=1\r\nexport A="two"\r\n', "two"],
      ["# A=1\nB=2", undefined],
    ];
    for (const [text, value] of table) expect(parseEnvValue(text, "A"), text).toBe(value);
  });
});

describe("compareVersions", () => {
  // The worker and the dashboard each carry their own comparator; every case
  // runs against both so the two cannot drift apart.
  const copies: Array<[string, (a: string, b: string) => number]> = [
    ["worker", compareVersions],
    ["dashboard", dashboardCompareVersions],
  ];
  // [a, b, sign of compare(a, b)]
  const cases: Array<[string, string, -1 | 0 | 1]> = [
    ["1.2.3", "1.2.3", 0],
    ["1.2", "1.2.0", 0],
    ["1.10.0", "1.9.0", 1],
    ["1.0.5", "1.1.0", -1],
    ["1.1.0-beta.9", "1.1.0-beta.10", -1],
    ["1.1.0-beta", "1.1.0-beta.1", -1],
    ["1.1.0-rc", "1.1.0-beta", 1],
    ["1.1.0-rc.1", "1.1.0-beta.9", 1],
    ["1.1.0-1", "1.1.0-alpha", -1],
    ["1.1.0-beta.1", "1.1.0-beta.alpha", -1],
    ["1.1.0-beta.2", "1.1.0", -1],
    ["1.0.9", "1.1.0-beta.1", -1],
    ["v1.2.0", "1.2.0", 0],
    ["v1.2.0-beta.1", "1.2.0-beta.1", 0],
    ["1.2.0+build5", "1.2.0", 0],
    ["1.2.0-beta.1+abc", "1.2.0-beta.1", 0],
    ["1.2.0-beta.1+abc", "1.2.0-beta.2+aaa", -1],
  ];

  for (const [name, cmp] of copies) {
    describe(name, () => {
      for (const [a, b, want] of cases) {
        it(`${a} vs ${b} is ${want}`, () => {
          expect(Math.sign(cmp(a, b))).toBe(want);
          expect(Math.sign(cmp(b, a))).toBe(-want || 0);
        });
      }

      it("sorts a mixed list", () => {
        const input = ["1.1.0", "1.1.0-beta.10", "1.0.5", "1.1.0-beta.9", "0.99.118"];
        expect([...input].sort(cmp)).toEqual(["0.99.118", "1.0.5", "1.1.0-beta.9", "1.1.0-beta.10", "1.1.0"]);
      });
    });
  }
});

describe("configuredFeature", () => {
  it("is the share of reporting devices with the flag on", () => {
    expect(configuredFeature("x", { data: [{ name: "1", count: 3 }, { name: "0", count: 1 }] })).toEqual({
      id: "x",
      devices: 3,
      reported: 4,
      adoption_rate: 0.75,
    });
  });
});

describe("deriveFeatureAdoption", () => {
  it("rates each id against the delta-era devices, highest first", () => {
    expect(
      deriveFeatureAdoption([{ id: "a_overlay", devices: 1 }], [{ id: "b", devices: 3 }], 4),
    ).toEqual([
      { id: "b", devices: 3, adoption_rate: 0.75 },
      { id: "a_overlay", devices: 1, adoption_rate: 0.25 },
    ]);
  });
});

// ---------- Feedback loop: cron dispatch, admin run, report endpoints ----------

describe("feedback loop wiring", () => {
  const TUESDAY = new Date("2026-10-20T13:00:00Z");
  const MONDAY = new Date("2026-10-19T13:00:00Z");

  /** Runs scheduled() and settles every promise it handed to waitUntil. */
  async function runScheduled(cron: string, at: Date, env: unknown) {
    const waits: Promise<unknown>[] = [];
    const ctx = { waitUntil: (p: Promise<unknown>) => void waits.push(p), passThroughOnException() {} };
    await worker.scheduled({ cron, scheduledTime: at.getTime(), noRetry() {} } as never, env as never, ctx as never);
    return Promise.allSettled(waits);
  }

  const reportKeys = (env: ReturnType<typeof createEnv>) =>
    [...env.TELEMETRY_BUCKET._storage.keys()].filter((k) => k.startsWith("reports/"));

  beforeEach(() => {
    vi.restoreAllMocks();
    mockExecuteQuery.mockReset();
    mockExecuteQuery.mockResolvedValue({ data: [] });
  });

  describe("scheduled", () => {
    const tomlCrons = (): string[] => {
      const toml = readFileSync(resolve(__dirname, "../../wrangler.toml"), "utf8");
      const line = toml.match(/^\s*crons\s*=\s*\[(.*)\]/m);
      expect(line).not.toBeNull();
      return [...line![1].matchAll(/"([^"]+)"/g)].map((m) => m[1]);
    };

    it("is scheduled by wrangler.toml for exactly the crons scheduled() dispatches", () => {
      expect(tomlCrons().sort()).toEqual([CDN_CRON, LOOP_CRON, WEEKLY_LOOP_CRON, RELEASE_CRON, ISSUE_SYNC_CRON].sort());
    });

    // Workers cron numbers weekdays from 1 = Sunday, so a weekday is named, never numbered.
    it("names the weekly loop's weekday as MON rather than numbering it", () => {
      const fields = WEEKLY_LOOP_CRON.split(/\s+/);
      expect(fields).toHaveLength(5);
      expect(fields[4]).toBe("MON");
      for (const cron of tomlCrons()) expect(cron.split(/\s+/)[4]).toMatch(/^(\*|[A-Z]{3}(-[A-Z]{3})?(,[A-Z]{3})*)$/);
    });

    const printed = (spy: { mock: { calls: unknown[][] } }) => spy.mock.calls.map((c) => c.join(" "));

    it("starts the run its cron names, and only that one", async () => {
      // [case, cron, at, runs logged, reports stored, Analytics Engine read]
      const table: [string, string, Date, string[], string[], boolean?][] = [
        ["a cron it does not know", "15 4 * * *", TUESDAY, [], [], false],
        ["daily", LOOP_CRON, TUESDAY, ["daily"], [], true],
        ["daily on a Monday", LOOP_CRON, MONDAY, ["daily"], [], true],
        ["weekly", WEEKLY_LOOP_CRON, new Date("2026-10-19T14:00:00Z"), ["weekly"], ["reports/2026-W42.json"]],
        ["release", RELEASE_CRON, new Date("2026-10-19T14:00:00Z"), ["release"], []],
      ];
      const fetchSpy = vi.spyOn(globalThis, "fetch");
      const log = vi.spyOn(console, "log").mockImplementation(() => {});
      const err = vi.spyOn(console, "error").mockImplementation(() => {});
      for (const [name, cron, at, runs, reports, read] of table) {
        const env = createEnv();
        mockExecuteQuery.mockClear();
        log.mockClear();
        err.mockClear();
        const settled = await runScheduled(cron, at, env);
        expect(settled.every((s) => s.status === "fulfilled"), name).toBe(true);
        const logged = [...printed(log), ...printed(err)];
        expect(logged.flatMap((l) => l.match(/\b(daily|weekly|release|sync)(?= run)/)?.[0] ?? []), name).toEqual(runs);
        expect(reportKeys(env), name).toEqual(reports);
        if (read !== undefined) expect(mockExecuteQuery.mock.calls.length > 0, name).toBe(read);
        if (!runs.length) expect(logged.join("\n"), name).toContain(`unknown cron "${cron}"`);
        if (name === "release") expect(logged.join("\n")).toContain("releases: no release index");
      }
      expect(fetchSpy).not.toHaveBeenCalled();

      // The issue sync reads the stored report only, so it runs without Analytics Engine.
      const env = createEnv();
      await runScheduled(WEEKLY_LOOP_CRON, new Date("2026-10-19T14:00:00Z"), env);
      const noAE = { ...env, HELIX_ANALYTICS_READ_TOKEN: "" };
      mockExecuteQuery.mockClear();
      log.mockClear();
      err.mockClear();
      await runScheduled(WEEKLY_LOOP_CRON, new Date("2026-10-26T14:00:00Z"), noAE);
      await runScheduled(ISSUE_SYNC_CRON, new Date("2026-10-19T14:30:00Z"), noAE);
      const logged = [...printed(log), ...printed(err)];
      expect(logged.filter((l) => l.includes("skipped: Analytics Engine not configured"))).toHaveLength(1);
      expect(logged.filter((l) => l.includes("sync run:"))).toEqual([expect.stringContaining("github: not configured")]);
      expect(mockExecuteQuery).not.toHaveBeenCalled();
    });

    it("logs skips and failures as errors, and never throws", async () => {
      const log = vi.spyOn(console, "log").mockImplementation(() => {});
      const err = vi.spyOn(console, "error").mockImplementation(() => {});
      await runScheduled(LOOP_CRON, TUESDAY, createEnv());
      expect(printed(log).join("\n")).toContain("alertsSent=[]");
      expect(err).not.toHaveBeenCalled();

      // No mailer and no GitHub App here: one line names each skip once.
      await runScheduled(WEEKLY_LOOP_CRON, MONDAY, createEnv());
      const weekly = printed(err).filter((l) => l.includes("weekly run"));
      expect(weekly).toHaveLength(1);
      expect(weekly[0]).toContain("email: not configured");
      expect(weekly[0].match(/github: not configured/g)).toHaveLength(1);

      err.mockClear();
      mockExecuteQuery.mockRejectedValue(new Error("analytics down"));
      const settled = await runScheduled(LOOP_CRON, TUESDAY, createEnv());
      expect(settled.every((s) => s.status === "fulfilled")).toBe(true);
      expect(printed(err)[0]).toContain("analytics down");
    });

    it("runs the CDN snapshot, not the loop, on the 02:10 cron", async () => {
      const env = createEnv();
      const log = vi.spyOn(console, "log").mockImplementation(() => {});
      vi.spyOn(console, "error").mockImplementation(() => {});
      const settled = await runScheduled(CDN_CRON, new Date("2026-10-20T02:10:00Z"), env);
      // The one Analytics Engine read is the first-seen register's; no loop query runs.
      expect(mockExecuteQuery.mock.calls.map((c) => String(c[1]))).toEqual([expect.stringContaining("as first_day")]);
      // The housekeeping purges fulfil; the snapshot's rejection is left visible to Cloudflare, not swallowed.
      expect(settled.map((r) => r.status)).toEqual(["fulfilled", "fulfilled", "fulfilled", "fulfilled", "rejected"]);
      expect(String((settled[4] as PromiseRejectedResult).reason)).toContain("CDN fleet snapshot not configured");
      // Without GitHub the release index is left alone, with one log line.
      expect(env.TELEMETRY_BUCKET._storage.has("releases/index.json")).toBe(false);
      expect(printed(log).filter((l) => l.includes("index not refreshed"))).toHaveLength(1);
    });
  });

  describe("POST /v1/admin/loop/run", () => {
    const post = (qs: string, key: string | null = "test-admin-key") =>
      makeRequest(`/v1/admin/loop/run${qs}`, { method: "POST", headers: key ? { "X-API-Key": key } : {} });

    it("rejects a mode that is not daily, weekly or release", async () => {
      const res = await worker.fetch(post("?mode=hourly"), createEnv() as never);
      expect(res.status).toBe(400);
    });

    it("treats an absent dry as a dry run and writes nothing", async () => {
      const env = createEnv();
      const res = await worker.fetch(post("?mode=weekly"), env as never);
      expect(res.status).toBe(200);
      const body = (await res.json()) as any;
      expect(body.mode).toBe("weekly");
      expect(body.week).toMatch(/^\d{4}-W\d{2}$/);
      expect(env.TELEMETRY_BUCKET._storage.size).toBe(0);
    });

    it("writes only when dry=0 is explicit", async () => {
      const env = createEnv();
      expect((await worker.fetch(post("?mode=weekly&dry=1"), env as never)).status).toBe(200);
      expect(env.TELEMETRY_BUCKET._storage.size).toBe(0);
      expect((await worker.fetch(post("?mode=weekly&dry=0"), env as never)).status).toBe(200);
      expect(reportKeys(env)).toHaveLength(1);
    });

    it("returns 502 with the reason when a read fails", async () => {
      mockExecuteQuery.mockRejectedValue(new Error("analytics down"));
      const res = await worker.fetch(post("?mode=daily"), createEnv() as never);
      expect(res.status).toBe(502);
      expect(((await res.json()) as any).error).toContain("analytics down");
    });

    it("is 503 when Analytics Engine is not configured", async () => {
      const env = createEnv({ HELIX_ANALYTICS_READ_TOKEN: "" });
      expect((await worker.fetch(post("?mode=daily"), env as never)).status).toBe(503);
    });
  });

  describe("the stored state the dashboard reads", () => {
    const get = async (path: string, env: ReturnType<typeof createEnv>) => {
      const res = await worker.fetch(makeRequest(`/v1/dashboard/${path}`, { headers: { "X-API-Key": "test-admin-key" } }), env as never);
      return [res.status, res.status === 200 ? await res.json() : null];
    };

    it("returns the release index, the sent mails and the stored reports, without a query", async () => {
      const env = createEnv();
      expect(await get("releases/index", env)).toEqual([200, { index: null }]);
      expect(await get("ops", env)).toEqual([200, { alerts: [], releaseMails: [] }]);
      expect(await get("reports", env)).toEqual([200, { weeks: [] }]);

      const index = { generated_at: "2026-12-08T02:10:00.000Z", releases: [{ version: "1.1.2", published_at: "2026-12-04T00:00:00Z", prerelease: false }] };
      const state = { alerts: { "crash:a": "2026-12-05" }, issueComments: {}, releaseMails: { "1.1.2": { "1d": "2026-12-05" } } };
      await env.TELEMETRY_BUCKET.put("releases/index.json", JSON.stringify(index));
      await env.TELEMETRY_BUCKET.put("loop/state.json", JSON.stringify(state));
      for (const week of ["2026-W41", "2026-W43", "2025-W52"]) {
        await env.TELEMETRY_BUCKET.put(`reports/${week}.json`, JSON.stringify({ week }));
      }
      await env.TELEMETRY_BUCKET.put("reports/notes.txt", "x");

      expect(await get("releases/index", env)).toEqual([200, { index }]);
      expect(await get("ops", env)).toEqual([200, {
        alerts: [{ fingerprint: "crash:a", date: "2026-12-05" }],
        releaseMails: [{ version: "1.1.2", email: "1d", date: "2026-12-05" }],
      }]);
      expect(await get("reports", env)).toEqual([200, { weeks: ["2026-W43", "2026-W41", "2025-W52"] }]);
      expect(await get("reports/2026-W41", env)).toEqual([200, { week: "2026-W41" }]);
      expect(await get("reports/2026-W42", env)).toEqual([404, null]);
      expect(mockExecuteQuery).not.toHaveBeenCalled();
    });

    it.each(["2026-W4", "latest", "2026-W42.json", "..%2Floop", "2026-w42"])("rejects the week %s with 400", async (week) => {
      expect(await get(`reports/${week}`, createEnv())).toEqual([400, null]);
    });
  });
});
