// SPDX-License-Identifier: GPL-3.0-or-later
// HelixScreen telemetry ingestion worker — stores batched events in R2.

import { mapEventToDataPoints } from "./analytics";
import { applyErrorCap, purgeOldTallies, r2TallyStore } from "./flood_cap";
import {
  executeQuery,
  excludedBy,
  filterNotApplicable,
  ENDPOINT_DELTA_KINDS,
  aeCountsQuery,
  isIsoDate,
  parseRange,
  overviewQueries,
  adoptionQueries,
  printsQueries,
  crashesQueries,
  crashListQuery,
  releaseScorecardQueries,
  retentionQuery,
  topVersionsQuery,
  memoryQueries,
  memoryWarningQueries,
  hardwareQueries,
  engagementQueries,
  reliabilityQueries,
  stabilityQueries,
  printStartQueries,
  performanceQueries,
  featuresQueries,
  CONFIGURED_FEATURE_FLAGS,
  uxInsightsQueries,
  devicesQueries,
  deviceQueries,
  notApplicableFor,
  type QueryConfig,
  type FilterParams,
  usageFeatureQueries,
  AE_RETENTION_DAYS,
  usageTimeQueries,
  USAGE_SPLITS,
  type UsageSplit,
} from "./queries";
import { buildDeviceList, buildDevicePage, isDeviceId, type DeviceCountColumn } from "./devices";
import { releaseRates } from "./health";
import { fetchHealth } from "./health_source";
import { loopDeps, queryConfigOf, refreshReleaseIndexScheduled, updateFirstSeenScheduled, runScheduledLoop } from "./loop/wiring";
import { loadReleaseIndex } from "./release_index";
import { cumulativeGrowth, loadFirstSeen } from "./first_seen";
import { loadState, loopHistory } from "./loop/state";
import { featureReport, splitReport, timeReport, type EligibleRow, type ScreenRow, type UseRow } from "./usage";
import { CompareRequestError, compareView } from "./release_sample";
import { runLoop } from "./loop/run";
import { r2Store, type LoopEnv } from "./loop/ports";
import { reportKey, reportWeeks, REPORT_PREFIX, WEEK_PATTERN } from "./loop/report";
import { num, rowsOf, str, type EventRecord } from "./schema";
import { attributePrints, printsByVersion } from "./prints";
import { buildRetention } from "./retention";
import {
  snapshotDay,
  snapshotToDataPoints,
  snapshotR2Key,
  previousUtcDay,
  utcDay,
  type FleetDaySnapshot,
} from "./cdn_fleet";

// Rate limiting binding type (added in @cloudflare/workers-types after our pinned version)
interface RateLimiter {
  limit(options: { key: string }): Promise<{ success: boolean }>;
}

// Analytics Engine dataset binding type
interface AnalyticsEngineDataset {
  writeDataPoint(point: {
    blobs?: string[];
    doubles?: number[];
    indexes?: string[];
  }): void;
}

interface Env extends LoopEnv {
  TELEMETRY_BUCKET: R2Bucket;
  INGEST_API_KEY: string; // Cloudflare secret: wrangler secret put INGEST_API_KEY
  ADMIN_API_KEY: string; // Cloudflare secret: wrangler secret put ADMIN_API_KEY (for analytics)
  INGEST_LIMITER: RateLimiter; // Rate limiting binding (see wrangler.toml)
  TELEMETRY_ANALYTICS?: AnalyticsEngineDataset; // Analytics Engine (see wrangler.toml)
  CLOUDFLARE_ACCOUNT_ID: string; // Set in wrangler.toml [vars]
  HELIX_ANALYTICS_READ_TOKEN?: string; // Cloudflare secret: wrangler secret put HELIX_ANALYTICS_READ_TOKEN
  CDN_ZONE_ID?: string; // Set in wrangler.toml [vars]
  GIT_SHA?: string; // Set at deploy: wrangler deploy --var GIT_SHA:$(git rev-parse --short HEAD)
  CF_ZONE_ANALYTICS_TOKEN?: string; // Cloudflare secret: needs Zone Analytics:Read on helixscreen.org
  // The feedback loop's settings are LoopEnv: [vars] in wrangler.toml, plus the secrets
  // RESEND_API_KEY and GITHUB_APP_PRIVATE_KEY.
}

/**
 * Collapse a "1"/"0" tri-state column into a labelled yes/no split.
 * Rows with an empty name never reach here (the query filters them), so
 * `reported` counts only devices that actually answered. Analytics Engine
 * returns the name as a number or a string depending on the column type.
 */
export function toYesNo(res: unknown, yesKey: string, noKey: string) {
  const d = res as { data?: Array<{ name: string | number; count: number }> };
  const rows = d.data ?? [];
  const yes = rows.find((r) => String(r.name) === "1")?.count ?? 0;
  const no = rows.find((r) => String(r.name) === "0")?.count ?? 0;
  return { [yesKey]: yes, [noKey]: no, reported: yes + no };
}

/**
 * The fields every delta-era endpoint returns beside its values: how many
 * devices on a delta-era client reported, and the filter, if any, that the
 * endpoint's delta kinds cannot be filtered by (their values then read "not
 * reported per <filter>" rather than "waiting").
 */
function deltaEraFields(endpoint: keyof typeof ENDPOINT_DELTA_KINDS, deltaEraDevices: number, filters: FilterParams) {
  return {
    delta_era_devices: deltaEraDevices,
    filter_not_applicable: filterNotApplicable([...ENDPOINT_DELTA_KINDS[endpoint]], filters),
  };
}

/** The `delta_era_devices` count a query returned; no row means none. */
function deltaEraCount(res: unknown): number {
  const d = res as { data?: Array<{ delta_era_devices?: number }> };
  return Number(d.data?.[0]?.delta_era_devices ?? 0);
}

/**
 * A value aggregated from delta rows. Before any device on a delta-era client
 * has reported there is nothing to aggregate, and 0 would read as a
 * measurement, so it is null.
 */
function deltaValue(deltaEraDevices: number, value: number | undefined): number | null {
  return deltaEraDevices > 0 ? Number(value ?? 0) : null;
}

/**
 * crashes / sessions, or null when the filters exclude every crash or every
 * session row: a model filter matches no crash, so 0% would read as a
 * measurement.
 */
function crashRate(crashes: number, sessions: number, applies: boolean): number | null {
  if (!applies) return null;
  return sessions > 0 ? crashes / sessions : 0;
}

/** The scorecard blocks a filter can leave unreported. */
const RELEASE_BLOCKS = ["crashes", "prints", "updates", "performance"] as const;

/** Device list count columns a filter can leave unreported. */
const DEVICE_LIST_BLOCKS = ["crashes", "prints"] as const satisfies readonly DeviceCountColumn[];

/** Devices that used one overlay or widget id in the window. */
export interface FeatureUse {
  id: string;
  devices: number;
}

/**
 * Adoption per feature id, highest first: devices that used it over the
 * delta-era device count. Empty until a delta-era device has reported. An id
 * reported as both an overlay and a widget appears once; the larger device
 * count is the closest lower bound of their union available without the
 * device lists.
 */
export function deriveFeatureAdoption(
  overlays: FeatureUse[],
  widgets: FeatureUse[],
  deltaEraDevices: number,
): Array<FeatureUse & { adoption_rate: number }> {
  if (deltaEraDevices <= 0) return [];
  const devices = new Map<string, number>();
  for (const row of [...overlays, ...widgets]) {
    const id = String(row.id ?? "");
    if (!id) continue;
    devices.set(id, Math.max(devices.get(id) ?? 0, Number(row.devices ?? 0)));
  }
  return [...devices]
    .map(([id, n]) => ({ id, devices: n, adoption_rate: n / deltaEraDevices }))
    .sort((a, b) => b.adoption_rate - a.adoption_rate || a.id.localeCompare(b.id));
}

/**
 * One configured-feature flag: devices whose settings snapshots reported it
 * on in the window, over devices that reported it on or off (a device that
 * changed it in the window counts on both sides, as in toYesNo). The rate is
 * null until a device has reported, since 0% would read as a measurement.
 */
export function configuredFeature(id: string, res: unknown) {
  const { devices, reported } = toYesNo(res, "devices", "off");
  return { id, devices, reported, adoption_rate: reported > 0 ? Number(devices) / reported : null };
}

const CORS_HEADERS: Record<string, string> = {
  "Access-Control-Allow-Origin": "*",
  "Access-Control-Allow-Methods": "GET, POST, OPTIONS",
  "Access-Control-Allow-Headers": "Content-Type, X-API-Key",
};

function json(body: unknown, status = 200): Response {
  return new Response(JSON.stringify(body), {
    status,
    headers: { "Content-Type": "application/json", ...CORS_HEADERS },
  });
}

interface RawCrashRow {
  timestamp: string;
  device_id: string;
  ver: string;
  sig: string;
  platform: string;
  uptime_sec: number;
}

interface DedupedCrashRow extends RawCrashRow {
  occurrences: number;
}

/**
 * De-duplicate raw crash rows in TypeScript. Devices re-report the same crash
 * on every reboot, so we group by (device_id, signal, uptime bucket rounded
 * to 60s) and keep the most recent timestamp + occurrence count.
 */
function deduplicateCrashes(rows: RawCrashRow[]): DedupedCrashRow[] {
  const groups = new Map<string, { row: RawCrashRow; count: number }>();
  for (const row of rows) {
    const uptimeBucket = Math.floor(row.uptime_sec / 60);
    const key = `${row.device_id}:${row.sig}:${uptimeBucket}`;
    const existing = groups.get(key);
    if (existing) {
      existing.count++;
      if (row.timestamp > existing.row.timestamp) {
        existing.row = row;
      }
    } else {
      groups.set(key, { row, count: 1 });
    }
  }
  return [...groups.values()]
    .map(({ row, count }) => ({ ...row, occurrences: count }))
    .sort((a, b) => b.timestamp.localeCompare(a.timestamp));
}

function randomHex(bytes: number): string {
  const buf = new Uint8Array(bytes);
  crypto.getRandomValues(buf);
  return Array.from(buf, (b) => b.toString(16).padStart(2, "0")).join("");
}

function validateEvent(evt: unknown, index: number): string | null {
  if (typeof evt !== "object" || evt === null || Array.isArray(evt)) {
    return `event[${index}]: must be an object`;
  }
  const e = evt as Record<string, unknown>;
  if (typeof e.schema_version !== "number") {
    return `event[${index}]: schema_version must be a number`;
  }
  if (typeof e.event !== "string" || e.event.length === 0) {
    return `event[${index}]: event must be a non-empty string`;
  }
  if (typeof e.device_id !== "string" || e.device_id.length === 0) {
    return `event[${index}]: device_id must be a non-empty string`;
  }
  if (typeof e.timestamp !== "string" || e.timestamp.length === 0) {
    return `event[${index}]: timestamp must be a non-empty string`;
  }
  return null;
}

function parseFilters(searchParams: URLSearchParams): FilterParams {
  const filters: FilterParams = {};
  const platform = searchParams.get("platform");
  const version = searchParams.get("version");
  const model = searchParams.get("model");
  const board = searchParams.get("board");
  if (platform) filters.platform = platform;
  if (version) filters.version = version;
  if (model) filters.model = model;
  if (board) filters.board = board;
  return filters;
}

/**
 * Snapshot one UTC day of CDN manifest polls and persist it both ways: R2 for
 * permanence, Analytics Engine so the dashboard can read it alongside the
 * telemetry metrics.
 *
 * R2 is written first and is the durable copy - an Analytics Engine failure
 * must not lose the day, because zone analytics will not still have it
 * tomorrow.
 */
async function captureCdnFleetDay(env: Env, date: string): Promise<FleetDaySnapshot> {
  // Zone analytics needs Zone Analytics:Read, which is a different permission
  // from the Account Analytics:Read that the dashboard's SQL token carries. If
  // one token happens to hold both, the fallback means no new secret is needed;
  // otherwise set CF_ZONE_ANALYTICS_TOKEN and it takes precedence.
  const token = env.CF_ZONE_ANALYTICS_TOKEN || env.HELIX_ANALYTICS_READ_TOKEN;
  if (!env.CDN_ZONE_ID || !token) {
    throw new Error("CDN fleet snapshot not configured (CDN_ZONE_ID / CF_ZONE_ANALYTICS_TOKEN)");
  }

  const snap = await snapshotDay(token, env.CDN_ZONE_ID, date);

  await env.TELEMETRY_BUCKET.put(snapshotR2Key(date), JSON.stringify(snap), {
    httpMetadata: { contentType: "application/json" },
  });

  if (env.TELEMETRY_ANALYTICS) {
    try {
      for (const point of snapshotToDataPoints(snap)) {
        env.TELEMETRY_ANALYTICS.writeDataPoint(point);
      }
    } catch {
      // R2 already holds the day; re-running the snapshot appends rows for the day
      // that the queries collapse with max().
    }
  }

  return snap;
}

/**
 * The schedules in wrangler.toml [triggers]: scheduled() runs the CDN snapshot on CDN_CRON,
 * the daily loop on LOOP_CRON, the weekly loop on WEEKLY_LOOP_CRON and the release run on
 * RELEASE_CRON. Workers cron numbers
 * weekdays from 1 = Sunday, so a weekday is written by name.
 */
export const CDN_CRON = "10 2 * * *";
export const LOOP_CRON = "0 13 * * *";
export const WEEKLY_LOOP_CRON = "30 13 * * MON";
export const RELEASE_CRON = "0 14 * * *";

export default {
  async fetch(request: Request, env: Env): Promise<Response> {
    const url = new URL(request.url);

    // CORS preflight
    if (request.method === "OPTIONS") {
      return new Response(null, { status: 204, headers: CORS_HEADERS });
    }

    // Health check
    if (url.pathname === "/health" && request.method === "GET") {
      return json({ status: "healthy", git_sha: env.GIT_SHA ?? "unknown" });
    }

    // Event ingestion
    if (url.pathname === "/v1/events") {
      if (request.method !== "POST") {
        return json({ error: "Method not allowed" }, 405);
      }

      // Verify API key
      const apiKey = request.headers.get("x-api-key") ?? "";
      if (!env.INGEST_API_KEY || apiKey !== env.INGEST_API_KEY) {
        return json({ error: "Unauthorized" }, 401);
      }

      // Rate limiting (per client IP)
      const clientIP = request.headers.get("CF-Connecting-IP") || "unknown";
      const { success } = await env.INGEST_LIMITER.limit({ key: clientIP });
      if (!success) {
        return json({ error: "Rate limit exceeded" }, 429);
      }

      const contentType = request.headers.get("content-type") ?? "";
      if (!contentType.includes("application/json")) {
        return json({ error: "Content-Type must be application/json" }, 400);
      }

      let body: unknown;
      try {
        body = await request.json();
      } catch {
        return json({ error: "Invalid JSON body" }, 400);
      }

      if (!Array.isArray(body)) {
        return json({ error: "Body must be a JSON array of events" }, 400);
      }
      if (body.length === 0 || body.length > 20) {
        return json({ error: "Batch must contain 1-20 events" }, 400);
      }

      for (let i = 0; i < body.length; i++) {
        const err = validateEvent(body[i], i);
        if (err) return json({ error: err }, 400);
      }

      // Build R2 key: events/YYYY/MM/DD/{epochMs}-{random6hex}.json
      const now = new Date();
      const yyyy = now.getUTCFullYear();
      const mm = String(now.getUTCMonth() + 1).padStart(2, "0");
      const dd = String(now.getUTCDate()).padStart(2, "0");
      const key = `events/${yyyy}/${mm}/${dd}/${now.getTime()}-${randomHex(3)}.json`;

      try {
        await env.TELEMETRY_BUCKET.put(key, JSON.stringify(body), {
          httpMetadata: { contentType: "application/json" },
        });
      } catch {
        return json({ error: "Failed to store events" }, 500);
      }

      // One device cannot add more than its daily share of error events to the dashboards' copy.
      const capped = await applyErrorCap(body as EventRecord[], utcDay(now), r2TallyStore(env.TELEMETRY_BUCKET));
      if (capped.dropped > 0) {
        console.log(`${now.toISOString()} ingest: dropped ${capped.dropped} error events over the per-device daily cap`);
      }

      // Dual-write to Analytics Engine (fire-and-forget, never blocks response)
      if (env.TELEMETRY_ANALYTICS) {
        for (const evt of capped.keep) {
          try {
            const points = mapEventToDataPoints(evt as Record<string, unknown>);
            for (const point of points) {
              env.TELEMETRY_ANALYTICS.writeDataPoint(point);
            }
          } catch {
            // Analytics Engine failure must not affect ingestion
          }
        }
      }

      return json({ status: "ok", stored: body.length, ...(capped.dropped > 0 ? { capped: capped.dropped } : {}) });
    }

    // Event listing — returns keys for a given date prefix (for analytics pull)
    // GET /v1/events/list?prefix=events/2026/01/15/&cursor=...
    // Requires ADMIN_API_KEY (NOT the ingest key baked into client binaries)
    if (url.pathname === "/v1/events/list" && request.method === "GET") {
      const apiKey = request.headers.get("x-api-key") ?? "";
      if (!env.ADMIN_API_KEY || apiKey !== env.ADMIN_API_KEY) {
        return json({ error: "Unauthorized" }, 401);
      }

      const prefix = url.searchParams.get("prefix") ?? "events/";
      if (!prefix.startsWith("events/")) {
        return json({ error: "Prefix must start with events/" }, 400);
      }
      const cursor = url.searchParams.get("cursor") ?? undefined;
      const limit = Math.max(1, Math.min(
        parseInt(url.searchParams.get("limit") ?? "1000", 10) || 1000,
        1000,
      ));

      const listed = await env.TELEMETRY_BUCKET.list({ prefix, cursor, limit });
      return json({
        keys: listed.objects.map((obj) => ({
          key: obj.key,
          size: obj.size,
          uploaded: obj.uploaded.toISOString(),
        })),
        truncated: listed.truncated,
        cursor: listed.truncated ? listed.cursor : undefined,
      });
    }

    // Event download — stream a specific event file
    // GET /v1/events/get?key=events/2026/01/15/1234567890-abc123.json
    // Requires ADMIN_API_KEY (NOT the ingest key baked into client binaries)
    if (url.pathname === "/v1/events/get" && request.method === "GET") {
      const apiKey = request.headers.get("x-api-key") ?? "";
      if (!env.ADMIN_API_KEY || apiKey !== env.ADMIN_API_KEY) {
        return json({ error: "Unauthorized" }, 401);
      }

      const key = url.searchParams.get("key");
      if (!key || !key.startsWith("events/") || !key.endsWith(".json")) {
        return json({ error: "Invalid key" }, 400);
      }

      const obj = await env.TELEMETRY_BUCKET.get(key);
      if (!obj) {
        return json({ error: "Not found" }, 404);
      }

      return new Response(obj.body, {
        headers: {
          "Content-Type": "application/json",
          ...CORS_HEADERS,
        },
      });
    }

    // ---------- Dashboard endpoints (all require ADMIN_API_KEY) ----------

    if (url.pathname.startsWith("/v1/dashboard/")) {
      if (request.method !== "GET") {
        return json({ error: "Method not allowed" }, 405);
      }

      const apiKey = request.headers.get("x-api-key") ?? "";
      if (!env.ADMIN_API_KEY || apiKey !== env.ADMIN_API_KEY) {
        return json({ error: "Unauthorized" }, 401);
      }

      if (!env.CLOUDFLARE_ACCOUNT_ID || !env.HELIX_ANALYTICS_READ_TOKEN) {
        return json({ error: "Analytics Engine not configured" }, 503);
      }

      const queryConfig: QueryConfig = {
        accountId: env.CLOUDFLARE_ACCOUNT_ID,
        apiToken: env.HELIX_ANALYTICS_READ_TOKEN,
      };

      const range = url.searchParams.get("range");
      const days = parseRange(range);
      const filters = parseFilters(url.searchParams);
      const crashRateApplies = !excludedBy("crash", filters) && !excludedBy("session", filters);

      try {
        // GET /v1/dashboard/overview
        if (url.pathname === "/v1/dashboard/overview") {
          const queries = overviewQueries(days, filters);
          const [
            devicesRes, totalRes, rateRes, printRes, timeRes, dailyActiveRes, firstSeenRes,
            cdnFleetRes,
          ] = await Promise.all(queries.map((q) => executeQuery(queryConfig, q)));

          const devicesData = devicesRes as { data: Array<{ active_devices: number }> };
          const totalData = totalRes as { data: Array<{ total_events: number }> };
          const rateData = rateRes as { data: Array<{ crash_count: number; session_count: number }> };
          const printData = printRes as { data: Array<{ successes: number; total: number }> };
          const timeData = timeRes as { data: Array<{ date: string; count: number }> };
          const dailyActiveData = dailyActiveRes as { data: Array<{ date: string; devices: number }> };
          const firstSeenData = firstSeenRes as { data: Array<{ first_seen: string; new_devices: number }> };
          const cdnFleetData = cdnFleetRes as {
            data: Array<{ date: string; sources: number; polls: number; errors: number }>;
          };

          const crashRow = rateData.data?.[0] ?? { crash_count: 0, session_count: 0 };
          const printRow = printData.data?.[0] ?? { successes: 0, total: 0 };

          // Build cumulative growth: count new devices per first-seen date, then accumulate
          // Each row = one device (GROUP BY blob1), so increment by 1 per row
          const newPerDay = new Map<string, number>();
          for (const row of firstSeenData.data ?? []) {
            const d = row.first_seen;
            newPerDay.set(d, (newPerDay.get(d) ?? 0) + 1);
          }
          const sortedDates = [...newPerDay.keys()].sort();
          let cumulative = 0;
          let growth = sortedDates.map((date) => {
            cumulative += newPerDay.get(date)!;
            return { date, total: cumulative };
          });
          // Unfiltered, the first-seen register counts devices new to the fleet; the window's
          // own first sessions count devices new to the window. The register has no
          // platform, version, model or board, so a filtered view keeps the window count.
          let growthBasis: { basis: "first_ever"; since: string } | { basis: "window" } = { basis: "window" };
          if (Object.keys(filters).length === 0) {
            const register = await loadFirstSeen(r2Store(env.TELEMETRY_BUCKET));
            if (register) {
              const today = new Date().toISOString().slice(0, 10);
              const from = new Date(Date.parse(today) - days * 86_400_000).toISOString().slice(0, 10);
              growth = cumulativeGrowth(register, from, today);
              growthBasis = { basis: "first_ever", since: register.since };
            }
          }

          return json({
            active_devices: devicesData.data?.[0]?.active_devices ?? 0,
            total_events: totalData.data?.[0]?.total_events ?? 0,
            crash_rate: crashRate(crashRow.crash_count, crashRow.session_count, crashRateApplies),
            print_success_rate:
              printRow.total > 0 && !excludedBy("print_outcome", filters)
                ? printRow.successes / printRow.total
                : null,
            events_over_time: (timeData.data ?? []).map((r) => ({
              date: r.date,
              count: r.count,
            })),
            daily_active_devices: (dailyActiveData.data ?? []).map((r) => ({
              date: r.date,
              devices: r.devices,
            })),
            cumulative_devices: growth,
            cumulative_basis: growthBasis,
            // Fleet estimate from CDN update-manifest polls. Independent of the
            // opt-in telemetry above, so it sees installs `active_devices`
            // never will. Latest closed day is the headline; the series backs
            // the trend line.
            cdn_fleet: (cdnFleetData.data ?? []).map((r) => ({
              date: r.date,
              sources: r.sources,
              polls: r.polls,
              errors: r.errors,
            })),
          });
        }

        // GET /v1/dashboard/adoption
        if (url.pathname === "/v1/dashboard/adoption") {
          const queries = adoptionQueries(days, filters);
          const [platformsRes, versionsRes, modelsRes, kinematicsRes, boardsRes, installSourcesRes, hostModsRes] =
            await Promise.all(queries.map((q) => executeQuery(queryConfig, q)));

          const toList = (res: unknown) => {
            const d = res as { data: Array<{ name: string; count: number }> };
            return (d.data ?? []).map((r) => ({ name: r.name, count: r.count }));
          };

          return json({
            platforms: toList(platformsRes),
            versions: toList(versionsRes),
            printer_models: toList(modelsRes),
            kinematics: toList(kinematicsRes),
            boards: toList(boardsRes),
            install_sources: toList(installSourcesRes),
            host_mods: toList(hostModsRes),
          });
        }

        // GET /v1/dashboard/prints
        if (url.pathname === "/v1/dashboard/prints") {
          const queries = printsQueries(days, filters);
          const startQueries = printStartQueries(days, filters);
          const allResults = await Promise.all(
            [...queries, ...startQueries].map((q) => executeQuery(queryConfig, q)),
          );

          const [rateTimeRes, filamentRes, avgDurRes, devicePrintsRes, deviceSessionsRes,
                 slicerRes, fileSizeRes, thumbRes, amsRes, sourceRes] = allResults;

          const rateTimeData = rateTimeRes as { data: Array<{ date: string; rate: number; total: number }> };
          const filamentData = filamentRes as { data: Array<{ type: string; success_rate: number; count: number }> };
          const avgDurData = avgDurRes as { data: Array<{ avg_duration_sec: number }> };
          const devicePrints = rowsOf(devicePrintsRes);
          const deviceSessions = rowsOf(deviceSessionsRes);
          const slicerData = slicerRes as { data: Array<{ name: string; count: number }> };
          const fileSizeData = fileSizeRes as { data: Array<{ name: string; count: number }> };
          const thumbData = thumbRes as { data: Array<{ thumbnail_rate: number }> };
          const amsData = amsRes as { data: Array<{ ams_rate: number }> };
          const sourceData = sourceRes as { data: Array<{ name: string; count: number }> };

          return json({
            success_rate_over_time: (rateTimeData.data ?? []).map((r) => ({
              date: r.date,
              rate: r.rate,
              total: r.total,
            })),
            by_filament: (() => {
              // Multi-filament prints store types as JSON arrays like '["PLA","ABS","PLA"]'.
              // Parse these, extract unique types, and aggregate counts + weighted success rates.
              const typeMap = new Map<string, { successes: number; total: number }>();
              for (const r of filamentData.data ?? []) {
                const rawType = String(r.type).trim();
                const count = Number(r.count);
                const successRate = Number(r.success_rate);
                const successes = Math.round(successRate * count);
                // Parse JSON array strings into individual types
                let types: string[];
                if (rawType.startsWith("[")) {
                  try {
                    const parsed = JSON.parse(rawType) as string[];
                    types = [...new Set(parsed.filter(Boolean))];
                  } catch {
                    types = [rawType];
                  }
                } else {
                  types = [rawType];
                }
                for (const t of types) {
                  const existing = typeMap.get(t) ?? { successes: 0, total: 0 };
                  existing.successes += successes;
                  existing.total += count;
                  typeMap.set(t, existing);
                }
              }
              return [...typeMap.entries()]
                .map(([type, { successes, total }]) => ({
                  type,
                  success_rate: total > 0 ? successes / total : 0,
                  count: total,
                }))
                .sort((a, b) => b.count - a.count);
            })(),
            not_applicable: notApplicableFor(["prints"], filters),
            avg_duration_sec: avgDurData.data?.[0]?.avg_duration_sec ?? 0,
            by_model: [...attributePrints(devicePrints, deviceSessions, "model", "Unknown")]
              .map(([model, { successes, total }]) => ({ model, successes, total, rate: total > 0 ? successes / total : null }))
              .sort((a, b) => b.total - a.total),
            by_version: printsByVersion(devicePrints, deviceSessions).map((r) => ({
              version: str(r.ver),
              successes: num(r.print_successes),
              total: num(r.print_total),
              rate: num(r.print_total) > 0 ? num(r.print_successes) / num(r.print_total) : null,
            })),
            start_context: {
              slicers: (slicerData.data ?? []).map((r) => ({ name: r.name, count: r.count })),
              file_size_buckets: (fileSizeData.data ?? []).map((r) => ({ name: r.name, count: r.count })),
              thumbnail_rate: thumbData.data?.[0]?.thumbnail_rate ?? 0,
              ams_rate: amsData.data?.[0]?.ams_rate ?? 0,
              sources: (sourceData.data ?? []).map((r) => ({ name: r.name, count: r.count })),
            },
          });
        }

        // GET /v1/dashboard/crashes
        if (url.pathname === "/v1/dashboard/crashes") {
          const queries = crashesQueries(days, filters);
          const [
            crashByVerRes,
            sessionByVerRes,
            signalRes,
            uptimeRes,
            crashByPlatRes,
            sessionByPlatRes,
            trailing14CrashRes,
            trailing14SessionRes,
            trailing14CrashByPlatRes,
            trailing14SessionByPlatRes,
          ] = await Promise.all(queries.map((q) => executeQuery(queryConfig, q)));

          const crashByVer = crashByVerRes as { data: Array<{ ver: string; crash_count: number }> };
          const sessionByVer = sessionByVerRes as { data: Array<{ ver: string; session_count: number }> };
          const signalData = signalRes as { data: Array<{ signal: string; count: number }> };
          const uptimeData = uptimeRes as { data: Array<{ avg_uptime_sec: number }> };
          const crashByPlat = crashByPlatRes as {
            data: Array<{ platform: string; crash_count: number; device_count: number }>;
          };
          const sessionByPlat = sessionByPlatRes as {
            data: Array<{ platform: string; session_count: number; device_count: number }>;
          };
          const trailing14Crash = trailing14CrashRes as { data: Array<{ crash_count: number }> };
          const trailing14Session = trailing14SessionRes as { data: Array<{ session_count: number }> };
          const trailing14CrashByPlat = trailing14CrashByPlatRes as {
            data: Array<{ platform: string; crash_count: number }>;
          };
          const trailing14SessionByPlat = trailing14SessionByPlatRes as {
            data: Array<{ platform: string; session_count: number }>;
          };

          // Build session count lookup
          const sessionMap = new Map<string, number>();
          for (const row of sessionByVer.data ?? []) {
            sessionMap.set(row.ver, row.session_count);
          }

          // Merge crash and session counts per platform for the headline cards.
          // Platforms that had sessions but no crashes still appear (rate=0).
          const platMap = new Map<
            string,
            {
              platform: string;
              crash_count: number;
              session_count: number;
              crashing_devices: number;
              session_devices: number;
            }
          >();
          for (const row of sessionByPlat.data ?? []) {
            platMap.set(row.platform, {
              platform: row.platform,
              crash_count: 0,
              session_count: row.session_count,
              crashing_devices: 0,
              session_devices: row.device_count,
            });
          }
          for (const row of crashByPlat.data ?? []) {
            const entry = platMap.get(row.platform) ?? {
              platform: row.platform,
              crash_count: 0,
              session_count: 0,
              crashing_devices: 0,
              session_devices: 0,
            };
            entry.crash_count = row.crash_count;
            entry.crashing_devices = row.device_count;
            platMap.set(row.platform, entry);
          }

          // Same merge for the trailing-14d window. Separate from the
          // range-scoped breakdown above so the UI can show both.
          const platMap14 = new Map<string, { crash_count: number; session_count: number }>();
          for (const row of trailing14SessionByPlat.data ?? []) {
            platMap14.set(row.platform, { crash_count: 0, session_count: row.session_count });
          }
          for (const row of trailing14CrashByPlat.data ?? []) {
            const entry = platMap14.get(row.platform) ?? { crash_count: 0, session_count: 0 };
            entry.crash_count = row.crash_count;
            platMap14.set(row.platform, entry);
          }

          const overall14Crash = trailing14Crash.data?.[0]?.crash_count ?? 0;
          const overall14Session = trailing14Session.data?.[0]?.session_count ?? 0;

          return json({
            by_version: (crashByVer.data ?? []).map((r) => {
              const sessionCount = sessionMap.get(r.ver) ?? 0;
              return {
                version: r.ver,
                crash_count: r.crash_count,
                session_count: sessionCount,
                rate: crashRate(r.crash_count, sessionCount, crashRateApplies),
              };
            }),
            by_signal: (signalData.data ?? []).map((r) => ({
              signal: r.signal,
              count: r.count,
            })),
            avg_uptime_sec: uptimeData.data?.[0]?.avg_uptime_sec ?? 0,
            by_platform: Array.from(platMap.values())
              .map((p) => ({
                ...p,
                rate: crashRate(p.crash_count, p.session_count, crashRateApplies),
              }))
              .sort((a, b) => b.session_count - a.session_count),
            trailing_14d: {
              crash_count: overall14Crash,
              session_count: overall14Session,
              rate: crashRate(overall14Crash, overall14Session, crashRateApplies),
              by_platform: Array.from(platMap14.entries())
                .map(([platform, v]) => ({
                  platform,
                  crash_count: v.crash_count,
                  session_count: v.session_count,
                  rate: crashRate(v.crash_count, v.session_count, crashRateApplies),
                }))
                .sort((a, b) => b.session_count - a.session_count),
            },
          });
        }

        // GET /v1/dashboard/crash-list?range=30d&limit=50
        if (url.pathname === "/v1/dashboard/crash-list") {
          const limit = Math.max(1, Math.min(
            parseInt(url.searchParams.get("limit") ?? "50", 10) || 50,
            200,
          ));
          // Fetch more raw rows than needed so dedup still yields enough results
          const sql = crashListQuery(days, limit * 5, filters);
          const result = await executeQuery(queryConfig, sql);
          const data = result as {
            data: Array<{
              timestamp: string;
              device_id: string;
              ver: string;
              sig: string;
              platform: string;
              uptime_sec: number;
            }>;
          };

          const deduped = deduplicateCrashes(data.data ?? []);

          return json({
            crashes: deduped.slice(0, limit).map((r) => ({
              timestamp: r.timestamp,
              device_id: r.device_id,
              version: r.ver,
              signal: r.sig,
              platform: r.platform,
              uptime_sec: r.uptime_sec,
              occurrences: r.occurrences,
            })),
          });
        }

        // GET /v1/dashboard/memory
        if (url.pathname === "/v1/dashboard/memory") {
          const queries = memoryQueries(days, filters);
          const [rssTimeRes, rssPlatformRes, vmPeakRes] =
            await Promise.all(queries.map((q) => executeQuery(queryConfig, q)));

          const rssTimeData = rssTimeRes as { data: Array<{ date: string; avg_rss_kb: number; p95_rss_kb: number; max_rss_kb: number }> };
          const rssPlatformData = rssPlatformRes as { data: Array<{ platform: string; avg_rss_kb: number }> };
          const vmPeakData = vmPeakRes as { data: Array<{ date: string; avg_vm_peak_kb: number }> };

          return json({
            rss_over_time: (rssTimeData.data ?? []).map((r) => ({
              date: r.date,
              avg_rss_kb: r.avg_rss_kb,
              p95_rss_kb: r.p95_rss_kb,
              max_rss_kb: r.max_rss_kb,
            })),
            rss_by_platform: (rssPlatformData.data ?? []).map((r) => ({
              platform: r.platform,
              avg_rss_kb: r.avg_rss_kb,
            })),
            vm_peak_trend: (vmPeakData.data ?? []).map((r) => ({
              date: r.date,
              avg_vm_peak_kb: r.avg_vm_peak_kb,
            })),
          });
        }

        // GET /v1/dashboard/memory-warnings
        if (url.pathname === "/v1/dashboard/memory-warnings") {
          const queries = memoryWarningQueries(days, filters);
          const [byLevelRes, overTimeRes, rssAtWarningRes, byPlatformRes, affectedRes, recentRes] =
            await Promise.all(queries.map((q) => executeQuery(queryConfig, q)));

          const byLevelData = byLevelRes as { data: Array<{ level: string; count: number }> };
          const overTimeData = overTimeRes as { data: Array<{ date: string; level: string; count: number }> };
          const rssAtWarningData = rssAtWarningRes as { data: Array<{ date: string; avg_rss_kb: number; max_rss_kb: number }> };
          const byPlatformData = byPlatformRes as { data: Array<{ platform: string; count: number; avg_rss_kb: number }> };
          const affectedData = affectedRes as { data: Array<{ affected_devices: number }> };
          const recentData = recentRes as {
            data: Array<{
              timestamp: string;
              device_id: string;
              version: string;
              platform: string;
              level: string;
              reason: string;
              uptime_sec: number;
              rss_kb: number;
              system_available_mb: number;
              growth_5min_kb: number;
              private_dirty_kb: number;
              pss_kb: number;
            }>;
          };

          const totalWarnings = (byLevelData.data ?? []).reduce((sum, r) => sum + r.count, 0);

          return json({
            total_warnings: totalWarnings,
            affected_devices: affectedData.data?.[0]?.affected_devices ?? 0,
            by_level: (byLevelData.data ?? []).map((r) => ({
              level: r.level,
              count: r.count,
            })),
            over_time: (overTimeData.data ?? []).map((r) => ({
              date: r.date,
              level: r.level,
              count: r.count,
            })),
            rss_at_warning: (rssAtWarningData.data ?? []).map((r) => ({
              date: r.date,
              avg_rss_kb: r.avg_rss_kb,
              max_rss_kb: r.max_rss_kb,
            })),
            by_platform: (byPlatformData.data ?? []).map((r) => ({
              platform: r.platform,
              count: r.count,
              avg_rss_kb: r.avg_rss_kb,
            })),
            recent_warnings: (recentData.data ?? []).map((r) => ({
              timestamp: r.timestamp,
              device_id: r.device_id,
              version: r.version,
              platform: r.platform,
              level: r.level,
              reason: r.reason,
              uptime_sec: r.uptime_sec,
              rss_kb: r.rss_kb,
              system_available_mb: r.system_available_mb,
              growth_5min_kb: r.growth_5min_kb,
              private_dirty_kb: r.private_dirty_kb,
              pss_kb: r.pss_kb,
            })),
          });
        }

        // GET /v1/dashboard/hardware
        if (url.pathname === "/v1/dashboard/hardware") {
          const queries = hardwareQueries(days, filters);
          const [modelsRes, kinematicsRes, mcuRes, capsRes, volRes, countsRes, ramRes, amsRes, helixMacrosRes, moonrakerLocalityRes] =
            await Promise.all(queries.map((q) => executeQuery(queryConfig, q)));

          const toList = (res: unknown) => {
            const d = res as { data: Array<{ name: string; count: number }> };
            return (d.data ?? []).map((r) => ({ name: r.name, count: r.count }));
          };

          const capsData = capsRes as { data: Array<Record<string, number>> };
          const capsRow = capsData.data?.[0] ?? {};
          const volData = volRes as { data: Array<{ avg_vol_x: number; avg_vol_y: number; avg_vol_z: number }> };
          const volRow = volData.data?.[0] ?? { avg_vol_x: 0, avg_vol_y: 0, avg_vol_z: 0 };
          const countsData = countsRes as { data: Array<{ avg_fan_count: number; avg_sensor_count: number; avg_macro_count: number }> };
          const countsRow = countsData.data?.[0] ?? { avg_fan_count: 0, avg_sensor_count: 0, avg_macro_count: 0 };

          // Bucket RAM values into human-readable ranges
          const ramRaw = ramRes as { data: Array<{ ram_mb: number; count: number }> };
          const ramBuckets = new Map<string, number>();
          for (const r of ramRaw.data ?? []) {
            const mb = r.ram_mb;
            let bucket: string;
            if (mb <= 384) bucket = "256 MB";
            else if (mb <= 768) bucket = "512 MB";
            else if (mb <= 1536) bucket = "1 GB";
            else if (mb <= 3072) bucket = "2 GB";
            else if (mb <= 6144) bucket = "4 GB";
            else if (mb <= 12288) bucket = "8 GB";
            else bucket = "16+ GB";
            ramBuckets.set(bucket, (ramBuckets.get(bucket) ?? 0) + r.count);
          }
          const ramOrder = ["256 MB", "512 MB", "1 GB", "2 GB", "4 GB", "8 GB", "16+ GB"];
          const ram_distribution = ramOrder
            .filter((b) => ramBuckets.has(b))
            .map((name) => ({ name, count: ramBuckets.get(name)! }));

          return json({
            printer_models: toList(modelsRes),
            kinematics: toList(kinematicsRes),
            mcu_chips: toList(mcuRes),
            capabilities: {
              total: capsRow.total ?? 0,
              bits: [
                capsRow.cap_0 ?? 0,
                capsRow.cap_1 ?? 0,
                capsRow.cap_2 ?? 0,
                capsRow.cap_3 ?? 0,
                capsRow.cap_4 ?? 0,
                capsRow.cap_5 ?? 0,
                capsRow.cap_6 ?? 0,
                capsRow.cap_7 ?? 0,
                capsRow.cap_8 ?? 0,
                capsRow.cap_9 ?? 0,
                capsRow.cap_10 ?? 0,
                capsRow.cap_11 ?? 0,
                capsRow.cap_12 ?? 0,
              ],
            },
            avg_build_volume: {
              x: volRow.avg_vol_x,
              y: volRow.avg_vol_y,
              z: volRow.avg_vol_z,
            },
            avg_counts: {
              fans: countsRow.avg_fan_count,
              sensors: countsRow.avg_sensor_count,
              macros: countsRow.avg_macro_count,
            },
            ram_distribution,
            ams_backends: toList(amsRes).map((r) => {
              const AMS_NAMES: Record<string, string> = {
                afc: "AFC",
                happy_hare: "Happy Hare",
                valgace: "ValgACE",
                tool_changer: "Tool Changer",
                cfs: "CFS",
                ifs: "IFS",
              };
              return { name: AMS_NAMES[r.name] ?? r.name, count: r.count };
            }),
            // Both are yes/no splits over the devices that reported the field.
            // `reported` is the denominator: it excludes clients too old to
            // send it, so a small number here means "not enough data yet"
            // rather than "nobody has it".
            helix_macros: toYesNo(helixMacrosRes, "installed", "not_installed"),
            moonraker_locality: toYesNo(moonrakerLocalityRes, "local", "remote"),
          });
        }

        // GET /v1/dashboard/engagement
        if (url.pathname === "/v1/dashboard/engagement") {
          const queries = engagementQueries(days, filters);
          const [panelTimeRes, panelVisitsRes, sessionTrendRes, themeRes, localeRes, brightnessRes, darkLightRes, widgetPlacementRes, widgetInteractionRes, overlayVisitsRes, avgSessionRes, deltaEraRes, panelAwakeRes, overlayOnTopRes, idleRes, modalOpensRes, featureActionsRes] =
            await Promise.all(queries.map((q) => executeQuery(queryConfig, q)));
          const deltaEraDevices = deltaEraCount(deltaEraRes);
          const avgSession = avgSessionRes as { data: Array<{ avg_session_sec: number }> };

          const toList = (res: unknown) => {
            const d = res as { data: Array<{ name: string; count: number }> };
            return (d.data ?? []).map((r) => ({ name: r.name, count: r.count }));
          };

          const panelTimeData = panelTimeRes as { data: Array<{ panel: string; total_time_sec: number }> };
          const panelVisitsData = panelVisitsRes as { data: Array<{ panel: string; total_visits: number }> };
          const sessionTrendData = sessionTrendRes as { data: Array<{ date: string; avg_session_sec: number }> };
          const brightnessData = brightnessRes as { data: Array<{ p25: number; p50: number; p75: number }> };
          const brightnessRow = brightnessData.data?.[0] ?? { p25: 0, p50: 0, p75: 0 };

          // Aggregate themes by base name: strip " (Dark)"/" (Light)" suffix,
          // rename "Copy" themes to "(Custom)"
          const rawThemes = toList(themeRes);
          const themeMap = new Map<string, number>();
          for (const t of rawThemes) {
            let base = t.name
              .replace(/ \(Dark\)$/i, "")
              .replace(/ \(Light\)$/i, "")
              .replace(/ Copy$/i, " (Custom)");
            themeMap.set(base, (themeMap.get(base) ?? 0) + t.count);
          }
          const themes = [...themeMap.entries()]
            .map(([name, count]) => ({ name, count }))
            .sort((a, b) => b.count - a.count);

          const widgetPlacementData = widgetPlacementRes as { data: Array<{ widget: string; devices: number }> };
          const widgetInteractionData = widgetInteractionRes as { data: Array<{ widget: string; interactions: number }> };
          const overlayVisitsData = overlayVisitsRes as { data: Array<{ overlay: string; total_visits: number }> };

          return json({
            ...deltaEraFields("engagement", deltaEraDevices, filters),
            avg_session_sec: deltaValue(deltaEraDevices, avgSession.data?.[0]?.avg_session_sec),
            panel_time: (panelTimeData.data ?? []).map((r) => ({
              panel: r.panel,
              total_time_sec: r.total_time_sec,
            })),
            panel_visits: (panelVisitsData.data ?? []).map((r) => ({
              panel: r.panel,
              total_visits: r.total_visits,
            })),
            session_duration_trend: (sessionTrendData.data ?? []).map((r) => ({
              date: r.date,
              avg_session_sec: r.avg_session_sec,
            })),
            themes,
            dark_vs_light: toList(darkLightRes),
            locales: toList(localeRes),
            brightness: {
              p25: brightnessRow.p25,
              p50: brightnessRow.p50,
              p75: brightnessRow.p75,
            },
            widget_placement: (widgetPlacementData.data ?? []).map((r) => ({
              widget: r.widget,
              devices: r.devices,
            })),
            widget_interactions: (widgetInteractionData.data ?? []).map((r) => ({
              widget: r.widget,
              interactions: r.interactions,
            })),
            overlay_visits: (overlayVisitsData.data ?? []).map((r) => ({
              overlay: r.overlay,
              total_visits: r.total_visits,
            })),
            screen_time: {
              panels: rowsOf<{ panel: string; awake_sec: number }>(panelAwakeRes).map((r) => ({
                panel: r.panel,
                awake_sec: num(r.awake_sec),
              })),
              overlays: rowsOf<{ overlay: string; on_top_sec: number }>(overlayOnTopRes).map((r) => ({
                overlay: r.overlay,
                on_top_sec: num(r.on_top_sec),
              })),
              idle_sec: num(rowsOf<{ idle_sec: number }>(idleRes)[0]?.idle_sec),
              window_sec: num(rowsOf<{ window_sec: number }>(idleRes)[0]?.window_sec),
            },
            modal_opens: rowsOf<{ modal: string; opens: number; devices: number }>(modalOpensRes).map((r) => ({
              modal: r.modal,
              opens: num(r.opens),
              devices: num(r.devices),
            })),
            feature_actions: rowsOf<{ action: string; uses: number; devices: number }>(featureActionsRes).map(
              (r) => ({ action: r.action, uses: num(r.uses), devices: num(r.devices) }),
            ),
          });
        }

        // GET /v1/dashboard/reliability
        if (url.pathname === "/v1/dashboard/reliability") {
          const queries = reliabilityQueries(days, filters);
          const [uptimeRes, disconnectRes, longestRes, errorCatsRes, errorCodesRes, deltaEraRes] =
            await Promise.all(queries.map((q) => executeQuery(queryConfig, q)));
          const deltaEraDevices = deltaEraCount(deltaEraRes);

          const uptimeData = uptimeRes as { data: Array<{ date: string; avg_uptime_pct: number }> };
          const disconnectData = disconnectRes as { data: Array<{ date: string; avg_disconnects: number }> };
          const longestData = longestRes as { data: Array<{ max_disconnect_sec: number }> };
          const errorCatsData = errorCatsRes as { data: Array<{ category: string; count: number }> };
          const errorCodesData = errorCodesRes as { data: Array<{ category: string; code: string; count: number }> };

          return json({
            ...deltaEraFields("reliability", deltaEraDevices, filters),
            uptime_trend: (uptimeData.data ?? []).map((r) => ({
              date: r.date,
              avg_uptime_pct: r.avg_uptime_pct,
            })),
            disconnect_trend: (disconnectData.data ?? []).map((r) => ({
              date: r.date,
              avg_disconnects: r.avg_disconnects,
            })),
            max_disconnect_sec: deltaValue(deltaEraDevices, longestData.data?.[0]?.max_disconnect_sec),
            error_categories: (errorCatsData.data ?? []).map((r) => ({
              category: r.category,
              count: r.count,
            })),
            error_codes: (errorCodesData.data ?? []).map((r) => ({
              category: r.category,
              code: r.code,
              count: r.count,
            })),
          });
        }

        // GET /v1/dashboard/stability
        if (url.pathname === "/v1/dashboard/stability") {
          const queries = stabilityQueries(days, filters);
          const displayLimit = Math.max(1, Math.min(
            parseInt(url.searchParams.get("limit") ?? "50", 10) || 50,
            200,
          ));
          // Fetch all unique crash incidents (deduped via GROUP BY in SQL)
          // with a high limit so we can compute accurate aggregates in TS.
          const crashListSql = crashListQuery(days, 10000, filters);

          const allResults = await Promise.all([
            // Skip queries 0,2,4,5 (crash aggregates) — we compute those from the deduped list
            executeQuery(queryConfig, queries[1]),  // session count over time
            executeQuery(queryConfig, queries[3]),  // session count by version
            executeQuery(queryConfig, queries[6]),  // klippy
            executeQuery(queryConfig, queries[7]),  // memory warnings
            executeQuery(queryConfig, queries[8]),  // error categories
            executeQuery(queryConfig, queries[9]),  // error codes
            executeQuery(queryConfig, crashListSql),
            executeQuery(queryConfig, queries[10]), // display anomaly trend
            executeQuery(queryConfig, queries[11]), // display anomaly codes
            executeQuery(queryConfig, queries[12]), // display anomaly by version
            executeQuery(queryConfig, queries[13]), // recent display anomalies
            executeQuery(queryConfig, queries[14]), // display affected devices
            executeQuery(queryConfig, queries[15]), // delta-era devices
            executeQuery(queryConfig, queries[16]), // crash clusters
            executeQuery(queryConfig, queries[17]), // error codes per version
          ]);
          const deltaEraDevices = deltaEraCount(allResults[12]);

          const sessionTimeRes = allResults[0] as { data: Array<{ date: string; session_count: number }> };
          const sessionByVerRes = allResults[1] as { data: Array<{ ver: string; session_count: number }> };
          const klippyRes = allResults[2] as { data: Array<{ date: string; errors: number; shutdowns: number }> };
          const memWarnRes = allResults[3] as { data: Array<{ date: string; count: number }> };
          const errorCatsRes = allResults[4] as { data: Array<{ category: string; count: number }> };
          const errorCodesRes = allResults[5] as { data: Array<{ category: string; code: string; count: number }> };
          const displayTrendRes = allResults[7] as { data: Array<{ date: string; count: number }> };
          const displayCodesRes = allResults[8] as { data: Array<{ code: string; count: number }> };
          const displayByVerRes = allResults[9] as { data: Array<{ version: string; count: number }> };
          const displayRecentRes = allResults[10] as {
            data: Array<{
              timestamp: string;
              device_id: string;
              version: string;
              platform: string;
              code: string;
              context: string;
              uptime_sec: number;
            }>;
          };
          const displayDevicesRes = allResults[11] as { data: Array<{ affected_devices: number }> };
          const crashListRes = allResults[6] as {
            data: Array<{
              timestamp: string;
              device_id: string;
              ver: string;
              sig: string;
              platform: string;
              uptime_sec: number;
            }>;
          };

          const dedupedCrashes = deduplicateCrashes(crashListRes.data ?? []);
          const clusterRes = allResults[13] as {
            data?: Array<{ sig: string; fault: string; ver: string; board: string; count: number; devices: number }>;
          };
          const errorsByVerRes = allResults[14] as {
            data?: Array<{ category: string; code: string; version: string; count: number; devices: number }>;
          };

          // Compute crash aggregates from the deduplicated crash list
          // Crash count by date (from deduped crash timestamps)
          const crashByDate = new Map<string, number>();
          for (const row of dedupedCrashes) {
            const date = row.timestamp.slice(0, 10); // "2026-04-03T..." → "2026-04-03"
            crashByDate.set(date, (crashByDate.get(date) ?? 0) + 1);
          }

          // Merge with session dates for crash rate trend
          const sessionByDate = new Map<string, number>();
          for (const row of sessionTimeRes.data ?? []) {
            sessionByDate.set(row.date, row.session_count);
          }
          const allDates = new Set([...crashByDate.keys(), ...sessionByDate.keys()]);
          const crash_rate_trend = [...allDates].sort().map((date) => {
            const crashes = crashByDate.get(date) ?? 0;
            const sessions = sessionByDate.get(date) ?? 0;
            return { date, crashes, sessions, rate: crashRate(crashes, sessions, crashRateApplies) };
          });

          // Crash count by version (from deduped list)
          const crashByVer = new Map<string, number>();
          for (const row of dedupedCrashes) {
            if (row.ver) crashByVer.set(row.ver, (crashByVer.get(row.ver) ?? 0) + 1);
          }
          const sessionVerMap = new Map<string, number>();
          for (const row of sessionByVerRes.data ?? []) {
            sessionVerMap.set(row.ver, row.session_count);
          }
          const by_version = [...crashByVer.entries()]
            .sort((a, b) => b[1] - a[1])
            .map(([ver, crashes]) => {
              const sessionCount = sessionVerMap.get(ver) ?? 0;
              return {
                version: ver,
                crash_count: crashes,
                session_count: sessionCount,
                rate: crashRate(crashes, sessionCount, crashRateApplies),
              };
            });

          // Crashes by signal (from deduped list)
          const crashBySignal = new Map<string, number>();
          for (const row of dedupedCrashes) {
            if (row.sig) crashBySignal.set(row.sig, (crashBySignal.get(row.sig) ?? 0) + 1);
          }
          const by_signal = [...crashBySignal.entries()]
            .sort((a, b) => b[1] - a[1])
            .map(([signal, count]) => ({ signal, count }));

          // Average uptime (from deduped list)
          const avg_uptime_sec = dedupedCrashes.length > 0
            ? dedupedCrashes.reduce((sum, r) => sum + r.uptime_sec, 0) / dedupedCrashes.length
            : 0;

          return json({
            ...deltaEraFields("stability", deltaEraDevices, filters),
            not_applicable: notApplicableFor(["crashes", "errors"], filters),
            crash_rate_trend,
            by_version,
            by_signal,
            avg_uptime_sec,
            klippy_trend: (klippyRes.data ?? []).map((r) => ({
              date: r.date,
              errors: r.errors,
              shutdowns: r.shutdowns,
            })),
            memory_warnings_trend: (memWarnRes.data ?? []).map((r) => ({
              date: r.date,
              count: r.count,
            })),
            error_categories: (errorCatsRes.data ?? []).map((r) => ({
              category: r.category,
              count: r.count,
            })),
            error_codes: (errorCodesRes.data ?? []).map((r) => ({
              category: r.category,
              code: r.code,
              count: r.count,
            })),
            crash_clusters: (clusterRes.data ?? [])
              .map((r) => ({
                signal: String(r.sig ?? ""),
                fault_code: String(r.fault ?? ""),
                version: String(r.ver ?? ""),
                board: String(r.board ?? ""),
                count: Number(r.count),
                devices: Number(r.devices),
              }))
              .filter((c) => c.count > 0)
              .sort((a, b) => b.count - a.count),
            errors_by_version: (errorsByVerRes.data ?? [])
              .map((r) => ({
                category: String(r.category ?? ""),
                code: String(r.code ?? ""),
                version: String(r.version ?? ""),
                count: Number(r.count),
                devices: Number(r.devices),
              }))
              .sort((a, b) => b.count - a.count),
            recent_crashes: dedupedCrashes.slice(0, displayLimit).map((r) => ({
              timestamp: r.timestamp,
              device_id: r.device_id,
              version: r.ver,
              signal: r.sig,
              platform: r.platform,
              uptime_sec: r.uptime_sec,
              occurrences: r.occurrences,
            })),
            display_anomalies: {
              affected_devices: displayDevicesRes.data?.[0]?.affected_devices ?? 0,
              trend: (displayTrendRes.data ?? []).map((r) => ({
                date: r.date,
                count: r.count,
              })),
              by_code: (displayCodesRes.data ?? []).map((r) => ({
                code: r.code,
                count: r.count,
              })),
              by_version: (displayByVerRes.data ?? []).map((r) => ({
                version: r.version,
                count: r.count,
              })),
              recent: (displayRecentRes.data ?? []).map((r) => ({
                timestamp: r.timestamp,
                device_id: r.device_id,
                version: r.version,
                platform: r.platform,
                code: r.code,
                context: r.context,
                uptime_sec: r.uptime_sec,
              })),
            },
          });
        }

        // GET /v1/dashboard/releases[?versions=v0.9.18,v0.9.19]
        if (url.pathname === "/v1/dashboard/releases") {
          const versionsParam = url.searchParams.get("versions");
          let versions: string[];
          if (versionsParam === null) {
            const topRes = (await executeQuery(queryConfig, topVersionsQuery(days, filters))) as {
              data?: Array<{ ver: string }>;
            };
            versions = (topRes.data ?? []).map((r) => String(r.ver));
            if (versions.length === 0) {
              return json({ versions: [], adoption: [], not_applicable: notApplicableFor(RELEASE_BLOCKS, filters) });
            }
          } else {
            versions = versionsParam.split(",").map((v) => v.trim()).filter(Boolean);
            if (versions.length === 0 || versions.length > 20) {
              return json({ error: "Provide 1-20 comma-separated versions" }, 400);
            }
          }

          const [statsRes, devicesRes, devicePrintsRes, crashingRes, frameRes, rssRes, adoptionRes, deviceSessionsRes] =
            await Promise.all(releaseScorecardQueries(versions, days, filters).map((q) => executeQuery(queryConfig, q)));

          const not_applicable = notApplicableFor(RELEASE_BLOCKS, filters);
          const byVersion = (res: unknown) => new Map(rowsOf(res).map((r) => [String(r.ver), r]));
          const deviceMap = byVersion(devicesRes);
          const printMap = byVersion({ data: printsByVersion(rowsOf(devicePrintsRes), rowsOf(deviceSessionsRes)) });
          const crashingMap = byVersion(crashingRes);
          const frameMap = byVersion(frameRes);
          const rssMap = byVersion(rssRes);
          const nullable = (v: unknown): number | null => (v === undefined || v === null ? null : num(v));

          return json({
            versions: rowsOf(statsRes).map((r) => {
              const ver = String(r.ver);
              const prints = printMap.get(ver);
              const active = num(deviceMap.get(ver)?.active_devices);
              const counts = {
                sessions: num(r.sessions),
                crashes: num(r.crashes),
                session_devices: active,
                crash_devices: num(crashingMap.get(ver)?.crashing_devices),
                update_failures: num(r.update_failures),
                update_successes: num(r.update_successes),
                print_successes: num(prints?.print_successes),
                print_total: num(prints?.print_total),
              };
              const rates = releaseRates(counts, not_applicable.crashes === null);
              return {
                version: ver,
                active_devices: active,
                crash_rate: rates.crash_rate,
                crash_free_devices: rates.crash_free,
                p95_frame_ms: nullable(frameMap.get(ver)?.p95_frame_ms),
                p95_rss_kb: nullable(rssMap.get(ver)?.p95_rss_kb),
                print_success_rate: rates.print_success,
                total_sessions: counts.sessions,
                total_crashes: counts.crashes,
                // Self-update health for devices RUNNING this version. A version
                // whose update_failure_rate climbs is one that cannot upgrade
                // itself (prestonbrown/helixscreen#993).
                update_failures: counts.update_failures,
                update_successes: counts.update_successes,
                update_failure_rate: rates.update_failure_rate,
              };
            }),
            adoption: rowsOf(adoptionRes).map((r) => ({
              date: r.date,
              version: r.ver,
              devices: r.devices,
            })),
            not_applicable,
          });
        }

        // GET /v1/dashboard/fleet/retention
        if (url.pathname === "/v1/dashboard/fleet/retention") {
          const res = (await executeQuery(queryConfig, retentionQuery(filters))) as {
            data?: Array<{ first_day: string; last_day: string }>;
          };
          return json({ cohorts: buildRetention(res.data ?? [], new Date().toISOString().slice(0, 10)) });
        }

        // GET /v1/dashboard/performance
        if (url.pathname === "/v1/dashboard/performance") {
          const queries = performanceQueries(days, filters);
          const [timeRes, platRes, verRes, worstRes, fleetRes, highDropRes, platVerRes, panelByPlatRes, rssByPlatVerRes] =
            await Promise.all(queries.map((q) => executeQuery(queryConfig, q)));

          const timeData = timeRes as { data: Array<{ date: string; avg_p50: number; avg_p95: number; avg_p99: number }> };
          const platData = platRes as { data: Array<{ platform: string; dropped: number; total: number }> };
          const verData = verRes as { data: Array<{ date: string; version: string; dropped: number; total: number }> };
          const worstData = worstRes as { data: Array<{ panel: string; times_worst: number; avg_p95_ms: number }> };
          const fleetData = fleetRes as { data: Array<{ fleet_p50: number; total_dropped: number; total_frames: number; total_devices: number }> };
          const highDropData = highDropRes as { data: Array<{ high_drop_devices: number }> };
          const platVerData = platVerRes as { data: Array<{ platform: string; version: string; p95_frame_ms: number; devices: number }> };
          const panelByPlatData = panelByPlatRes as { data: Array<{ platform: string; panel: string; times_worst: number; avg_p95_ms: number }> };
          const rssByPlatVerData = rssByPlatVerRes as { data: Array<{ platform: string; version: string; avg_rss_kb: number }> };
          const rssOf = new Map((rssByPlatVerData.data ?? []).map((r) => [`${r.platform}\u0000${r.version}`, r.avg_rss_kb]));

          const fleet = fleetData.data?.[0] ?? { fleet_p50: 0, total_dropped: 0, total_frames: 0, total_devices: 0 };

          return json({
            fleet_p50_ms: Math.round(fleet.fleet_p50),
            fleet_drop_rate: fleet.total_frames > 0 ? fleet.total_dropped / fleet.total_frames : 0,
            high_drop_devices: highDropData.data?.[0]?.high_drop_devices ?? 0,
            total_devices: fleet.total_devices,
            worst_panel: worstData.data?.[0]?.panel ?? "",
            frame_time_trend: (timeData.data ?? []).map(r => ({
              date: r.date, p50: Math.round(r.avg_p50), p95: Math.round(r.avg_p95), p99: Math.round(r.avg_p99),
            })),
            drop_rate_by_platform: (platData.data ?? []).map(r => ({
              platform: r.platform, rate: r.total > 0 ? r.dropped / r.total : 0, dropped: r.dropped, total: r.total,
            })),
            drop_rate_by_version: (verData.data ?? []).map(r => ({
              date: r.date, version: r.version, rate: r.total > 0 ? r.dropped / r.total : 0,
            })),
            jankiest_panels: (worstData.data ?? []).map(r => ({
              panel: r.panel, times_worst: r.times_worst, avg_p95_ms: Math.round(r.avg_p95_ms),
            })),
            by_platform_version: (platVerData.data ?? []).map(r => ({
              platform: r.platform,
              version: r.version,
              p95_frame_ms: r.p95_frame_ms,
              avg_rss_kb: rssOf.get(`${r.platform}\u0000${r.version}`) ?? null,
              devices: r.devices,
            })),
            jankiest_by_platform: (panelByPlatData.data ?? []).map(r => ({
              platform: r.platform, panel: r.panel, times_worst: r.times_worst, avg_p95_ms: Math.round(r.avg_p95_ms),
            })),
          });
        }

        // GET /v1/dashboard/features
        if (url.pathname === "/v1/dashboard/features") {
          const queries = featuresQueries(days, filters);
          const [overlayRes, widgetRes, deltaEraRes, ...flagRes] =
            await Promise.all(queries.map((q) => executeQuery(queryConfig, q)));
          const deltaEraDevices = deltaEraCount(deltaEraRes);
          const uses = (res: unknown) => ((res as { data?: FeatureUse[] }).data ?? []);

          return json({
            ...deltaEraFields("features", deltaEraDevices, filters),
            features: deriveFeatureAdoption(uses(overlayRes), uses(widgetRes), deltaEraDevices),
            configured: CONFIGURED_FEATURE_FLAGS.map((id, i) => configuredFeature(id, flagRes[i])),
          });
        }

        // GET /v1/dashboard/usage/features?split=platform|model: feature reach among the
        // devices that could use each, against the period before; funnels; dialog opens
        if (url.pathname === "/v1/dashboard/usage/features") {
          const raw = url.searchParams.get("split");
          if (raw !== null && !(raw in USAGE_SPLITS)) return json({ error: `split must be one of ${Object.keys(USAGE_SPLITS).join(", ")}` }, 400);
          const split = (raw ?? undefined) as UsageSplit | undefined;
          const [curRes, prevRes, eligCurRes, eligPrevRes, modalRes, splitUseRes, splitEligRes] = await Promise.all(
            usageFeatureQueries(days, filters, split).map((q) => executeQuery(queryConfig, q)),
          );
          const uses = (res: unknown): UseRow[] =>
            rowsOf<UseRow>(res).map((r) => ({ action: String(r.action), devices: num(r.devices), uses: num(r.uses), grp: r.grp === undefined ? undefined : String(r.grp) }));
          const eligible = (res: unknown): EligibleRow[] =>
            rowsOf<EligibleRow>(res).map((r) => ({ version: String(r.version), devices: num(r.devices), grp: r.grp === undefined ? undefined : String(r.grp) }));
          // The period before the range must sit inside the data kept to be compared.
          const covered = days * 2 <= AE_RETENTION_DAYS;
          const report = featureReport(uses(curRes), eligible(eligCurRes), covered ? { use: uses(prevRes), eligible: eligible(eligPrevRes) } : null);
          return json({
            ...deltaEraFields("usage", report.eligible, filters),
            ...report,
            modal_opens: rowsOf<{ modal: string; opens: number; devices: number }>(modalRes).map((r) => ({ modal: String(r.modal), opens: num(r.opens), devices: num(r.devices) })),
            split: split ? { by: split, ...splitReport(uses(splitUseRes), eligible(splitEligRes)) } : null,
          });
        }

        // GET /v1/dashboard/usage/time: shares of reported time by screen, idle and unattributed
        if (url.pathname === "/v1/dashboard/usage/time") {
          const [panelRes, overlayRes, idleRes, deltaEraRes] = await Promise.all(
            usageTimeQueries(days, filters).map((q) => executeQuery(queryConfig, q)),
          );
          const screens = (res: unknown): ScreenRow[] =>
            rowsOf<ScreenRow>(res).map((r) => ({ screen: String(r.screen), awake_sec: num(r.awake_sec), devices: num(r.devices) }));
          const idle = rowsOf<{ idle_sec: number; window_sec: number }>(idleRes)[0];
          return json({
            ...deltaEraFields("usage", deltaEraCount(deltaEraRes), filters),
            ...timeReport(screens(panelRes), screens(overlayRes), num(idle?.idle_sec), num(idle?.window_sec)),
          });
        }

        // GET /v1/dashboard/ux
        if (url.pathname === "/v1/dashboard/ux") {
          const queries = uxInsightsQueries(days, filters);
          const [panelTimeRes, panelVisitRes, settingsFreqRes, settingsDefaultsRes,
                 totalDevicesRes, avgSessionRes, changeRateRes, deltaEraRes] =
            await Promise.all(queries.map((q) => executeQuery(queryConfig, q)));
          const deltaEraDevices = deltaEraCount(deltaEraRes);

          const panelTime = panelTimeRes as { data: Array<{ panel: string; total_time_sec: number }> };
          const panelVisits = panelVisitRes as { data: Array<{ panel: string; total_visits: number; devices: number }> };
          const settingsFreq = settingsFreqRes as { data: Array<{ setting: string; change_count: number }> };
          const settingsDefaults = settingsDefaultsRes as { data: Array<{ setting: string; devices_changed: number }> };
          const totalDevices = totalDevicesRes as { data: Array<{ total_devices: number }> };
          const avgSession = avgSessionRes as { data: Array<{ avg_session_sec: number }> };
          const changeRate = changeRateRes as { data: Array<{ total_changes: number; devices: number }> };

          const total = totalDevices.data?.[0]?.total_devices ?? 0;
          const cr = changeRate.data?.[0] ?? { total_changes: 0, devices: 0 };
          // Most and least visited by visits; the time ranking answers a different question.
          const byVisits = [...(panelVisits.data ?? [])].sort((a, b) => b.total_visits - a.total_visits);
          const mostVisited = byVisits[0]?.panel ?? "";
          const leastVisited = byVisits[byVisits.length - 1]?.panel ?? "";

          return json({
            ...deltaEraFields("ux", deltaEraDevices, filters),
            avg_session_sec: deltaValue(deltaEraDevices, avgSession.data?.[0]?.avg_session_sec),
            most_visited_panel: mostVisited,
            least_visited_panel: leastVisited,
            settings_change_rate_per_device_per_week:
              cr.devices > 0 ? (cr.total_changes / cr.devices) * (7 / Math.max(days, 1)) : 0,
            panel_time: (panelTime.data ?? []).map(r => ({ panel: r.panel, total_time_sec: r.total_time_sec })),
            panel_visits: (panelVisits.data ?? []).map(r => ({
              panel: r.panel, total_visits: r.total_visits, visits_per_device: r.devices > 0 ? r.total_visits / r.devices : 0,
            })),
            settings_changes: (settingsFreq.data ?? []).map(r => ({ setting: r.setting, change_count: r.change_count })),
            settings_defaults: (settingsDefaults.data ?? []).map(r => ({
              setting: r.setting,
              pct_changed: total > 0 ? r.devices_changed / total : 0,
              devices_changed: r.devices_changed,
            })),
          });
        }

        // GET /v1/dashboard/health
        if (url.pathname === "/v1/dashboard/health") {
          return json(await fetchHealth(queryConfig, new Date().toISOString().slice(0, 10), filters));
        }

        // GET /v1/dashboard/releases/index: the stored release index, or none yet
        if (url.pathname === "/v1/dashboard/releases/index") {
          return json({ index: await loadReleaseIndex(r2Store(env.TELEMETRY_BUCKET)) });
        }

        // GET /v1/dashboard/releases/compare?a=<version>&b=<version>&age=<days>: one release
        // against another at the same age since release, from a snapshot when one exists
        if (url.pathname === "/v1/dashboard/releases/compare") {
          const q = url.searchParams;
          try {
            return json(await compareView(r2Store(env.TELEMETRY_BUCKET), queryConfig, { a: q.get("a"), b: q.get("b"), age: q.get("age") }, new Date()));
          } catch (err) {
            if (err instanceof CompareRequestError) return json({ error: err.message }, 400);
            throw err;
          }
        }

        // GET /v1/dashboard/ops: the alerts and release emails the loop has sent, newest first
        if (url.pathname === "/v1/dashboard/ops") {
          return json(loopHistory(await loadState(r2Store(env.TELEMETRY_BUCKET))));
        }

        // GET /v1/dashboard/reports
        if (url.pathname === "/v1/dashboard/reports") {
          return json({ weeks: reportWeeks(await r2Store(env.TELEMETRY_BUCKET).list(REPORT_PREFIX)) });
        }

        // GET /v1/dashboard/reports/<YYYY-Www>
        if (url.pathname.startsWith("/v1/dashboard/reports/")) {
          const week = url.pathname.slice("/v1/dashboard/reports/".length);
          if (!WEEK_PATTERN.test(week)) return json({ error: "week must be YYYY-Www" }, 400);
          const stored = await r2Store(env.TELEMETRY_BUCKET).get(reportKey(week));
          if (stored === null) return json({ error: "Not found" }, 404);
          return new Response(stored, { headers: { "Content-Type": "application/json", ...CORS_HEADERS } });
        }

        // GET /v1/dashboard/devices
        if (url.pathname === "/v1/dashboard/devices") {
          const [sessionsRes, totalRes, crashesRes, printsRes] = await Promise.all(
            devicesQueries(days, filters).map((q) => executeQuery(queryConfig, q)),
          );
          return json(
            buildDeviceList(sessionsRes, crashesRes, printsRes, totalRes, notApplicableFor(DEVICE_LIST_BLOCKS, filters)),
          );
        }

        // GET /v1/dashboard/device/<64 hex id>
        if (url.pathname.startsWith("/v1/dashboard/device/")) {
          const id = url.pathname.slice("/v1/dashboard/device/".length);
          if (!isDeviceId(id)) return json({ error: "invalid device id" }, 400);
          const [rowsRes, versionsRes] = await Promise.all(
            deviceQueries(id).map((q) => executeQuery(queryConfig, q)),
          );
          const page = buildDevicePage(id, rowsRes, versionsRes);
          return page ? json(page) : json({ error: "device not found" }, 404);
        }

        return json({ error: "Not found" }, 404);
      } catch (err) {
        const message = err instanceof Error ? err.message : "Unknown error";
        return json({ error: `Analytics query failed: ${message}` }, 502);
      }
    }

    // Runs the feedback loop with real reads. Nothing is sent, filed or written unless
    // dry=0 is explicit.
    // POST /v1/admin/loop/run?mode=daily|weekly|release[&dry=0]
    if (url.pathname === "/v1/admin/loop/run" && request.method === "POST") {
      const apiKey = request.headers.get("x-api-key") ?? "";
      if (!env.ADMIN_API_KEY || apiKey !== env.ADMIN_API_KEY) {
        return json({ error: "Unauthorized" }, 401);
      }

      const mode = url.searchParams.get("mode");
      if (mode !== "daily" && mode !== "weekly" && mode !== "release") {
        return json({ error: "mode must be daily, weekly or release" }, 400);
      }

      const config = queryConfigOf(env);
      if (!config) return json({ error: "Analytics Engine not configured" }, 503);

      try {
        const dryRun = url.searchParams.get("dry") !== "0";
        return json(await runLoop(mode, loopDeps(env, config, new Date()), dryRun));
      } catch (err) {
        const message = err instanceof Error ? err.message : "Unknown error";
        return json({ error: `Loop run failed: ${message}` }, 502);
      }
    }

    // Per-kind Analytics Engine row counts for one UTC day, for reconciling
    // against R2 (scripts/reconcile.ts).
    // GET /v1/admin/ae-counts?date=YYYY-MM-DD
    if (url.pathname === "/v1/admin/ae-counts" && request.method === "GET") {
      const apiKey = request.headers.get("x-api-key") ?? "";
      if (!env.ADMIN_API_KEY || apiKey !== env.ADMIN_API_KEY) {
        return json({ error: "Unauthorized" }, 401);
      }

      const date = url.searchParams.get("date") ?? "";
      if (!isIsoDate(date)) {
        return json({ error: "date must be YYYY-MM-DD" }, 400);
      }

      if (!env.CLOUDFLARE_ACCOUNT_ID || !env.HELIX_ANALYTICS_READ_TOKEN) {
        return json({ error: "Analytics Engine not configured" }, 503);
      }

      try {
        const res = (await executeQuery(
          { accountId: env.CLOUDFLARE_ACCOUNT_ID, apiToken: env.HELIX_ANALYTICS_READ_TOKEN },
          aeCountsQuery(date),
        )) as { data?: Array<{ kind: string; row_count: number; weighted: number; devices: number }> };
        return json({
          date,
          kinds: (res.data ?? []).map((r) => ({
            kind: r.kind,
            rows: r.row_count,
            weighted: r.weighted,
            devices: r.devices,
          })),
        });
      } catch (err) {
        const message = err instanceof Error ? err.message : "Unknown error";
        return json({ error: `Analytics query failed: ${message}` }, 502);
      }
    }

    // Symbol map listing — returns available platforms for a version
    if (url.pathname.startsWith("/v1/symbols/")) {
      if (request.method !== "GET") {
        return json({ error: "Method not allowed" }, 405);
      }

      const version = url.pathname.replace("/v1/symbols/", "").replace(/\/+$/, "");
      if (!version || !/^[\d.]+[-\w.]*$/.test(version)) {
        return json({ error: "Invalid version format" }, 400);
      }

      const prefix = `symbols/v${version}/`;
      const listed = await env.TELEMETRY_BUCKET.list({ prefix });
      const platforms = listed.objects
        .map((obj) => obj.key.replace(prefix, "").replace(/\.sym$/, ""))
        .filter((p) => p.length > 0);

      return json({ version, platforms });
    }

    // CDN fleet snapshot - manual run or backfill within the retention window.
    // POST /v1/admin/cdn-snapshot?date=YYYY-MM-DD   (one specific UTC day)
    // POST /v1/admin/cdn-snapshot?days=3            (the last N closed days, max 3)
    // Requires ADMIN_API_KEY. Re-running a day is safe: reads aggregate with
    // max(), so duplicate rows collapse rather than double-count.
    if (url.pathname === "/v1/admin/cdn-snapshot" && request.method === "POST") {
      const apiKey = request.headers.get("x-api-key") ?? "";
      if (!env.ADMIN_API_KEY || apiKey !== env.ADMIN_API_KEY) {
        return json({ error: "Unauthorized" }, 401);
      }

      const dateParam = url.searchParams.get("date");
      const dates: string[] = [];

      if (dateParam) {
        if (!/^\d{4}-\d{2}-\d{2}$/.test(dateParam)) {
          return json({ error: "date must be YYYY-MM-DD" }, 400);
        }
        dates.push(dateParam);
      } else {
        // Clamped to 3 days, not the ~8 the retention window allows.
        //
        // Analytics Engine silently drops writeDataPoint calls past a ceiling
        // within a single invocation. Measured 2026-08-15: a days=8 backfill
        // (8 days x 3 channels = 24 points) persisted only the first four days
        // and reported all eight as captured, because the R2 write and the
        // snapshot both succeeded - only the AE write was dropped, and that one
        // is deliberately fire-and-forget. Re-running the missing days one
        // request at a time persisted them fine.
        //
        // 3 days x 3 channels = 9 points stays well inside the ceiling. For a
        // longer backfill, call this repeatedly rather than raising the clamp.
        const n = Math.min(Math.max(parseInt(url.searchParams.get("days") ?? "1", 10) || 1, 1), 3);
        const now = new Date();
        for (let i = 1; i <= n; i++) {
          dates.push(utcDay(new Date(Date.UTC(
            now.getUTCFullYear(), now.getUTCMonth(), now.getUTCDate() - i))));
        }
      }

      const captured: FleetDaySnapshot[] = [];
      const failed: Array<{ date: string; error: string }> = [];
      for (const d of dates) {
        try {
          captured.push(await captureCdnFleetDay(env, d));
        } catch (e) {
          failed.push({ date: d, error: e instanceof Error ? e.message : String(e) });
        }
      }

      return json({ status: "ok", captured, failed }, failed.length && !captured.length ? 500 : 200);
    }

    // Everything else
    return json({ error: "Not found" }, 404);
  },

  /**
   * Cron dispatch (see wrangler.toml [triggers]). The 13:00 UTC cron runs the daily loop,
   * 13:30 on Mondays the weekly one, 14:00 the release run; the 02:10 one is the daily CDN
   * fleet snapshot.
   *
   * The CDN snapshot snapshots the UTC day that just closed. Zone analytics retain
   * roughly 8 days, so a missed run is recoverable via POST /v1/admin/cdn-snapshot for
   * a few days and unrecoverable after that.
   *
   * Its failures are deliberately NOT caught. An expired or re-scoped token would
   * otherwise stop the metric silently and the tile would simply stop advancing
   * with nothing to explain why - which is the exact failure mode this whole
   * metric exists to avoid. Letting it reject marks the cron invocation as
   * errored in Cloudflare's observability, where it can be seen. The loop is the
   * opposite: it logs its own failures and never rejects.
   */
  async scheduled(event: ScheduledController, env: Env, ctx: ExecutionContext): Promise<void> {
    if (event.cron === LOOP_CRON || event.cron === WEEKLY_LOOP_CRON || event.cron === RELEASE_CRON) {
      const mode = event.cron === LOOP_CRON ? "daily" : event.cron === WEEKLY_LOOP_CRON ? "weekly" : "release";
      ctx.waitUntil(runScheduledLoop(env, new Date(event.scheduledTime), mode));
      return;
    }
    if (event.cron !== CDN_CRON) {
      console.error(`${new Date().toISOString()} [cron] unknown cron "${event.cron}": nothing run`);
      return;
    }
    // Housekeeping must never fail the snapshot, so it is a separate task that logs and swallows.
    ctx.waitUntil(
      purgeOldTallies(env.TELEMETRY_BUCKET, env.TELEMETRY_ANALYTICS, utcDay(new Date(event.scheduledTime))).catch((e) =>
        console.log(`${new Date().toISOString()} [caps] purge failed: ${e instanceof Error ? e.message : String(e)}`),
      ),
    );
    ctx.waitUntil(refreshReleaseIndexScheduled(env, new Date(event.scheduledTime)));
    ctx.waitUntil(updateFirstSeenScheduled(env, new Date(event.scheduledTime)));
    const date = previousUtcDay(new Date());
    ctx.waitUntil(captureCdnFleetDay(env, date));
  },
} satisfies ExportedHandler<Env>;
