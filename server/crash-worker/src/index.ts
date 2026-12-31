// SPDX-License-Identifier: GPL-3.0-or-later
//
// Cloudflare Worker: helix-crash-worker
// Receives crash reports from HelixScreen devices and creates GitHub issues.
//
// Endpoints:
//   GET  /                      - Health check
//   POST /v1/report             - Submit a crash report (requires X-API-Key)
//   POST /v1/debug-bundle       - Upload debug bundle (requires X-API-Key)
//   GET  /v1/debug-bundle/:code - Retrieve debug bundle (requires X-Admin-Key)
//   PUT  /v1/debug-bundle/:code - Replace a stored bundle with a scrubbed copy
//                                 (requires X-Admin-Key; scripts/scrub-stored.ts)
//   GET  /v1/debug-bundle       - List debug bundles (requires X-Admin-Key)
//       ?limit=N                  Max results (1-100, default 20)
//       &since=YYYY-MM-DD         Uploaded on or after this date
//       &until=YYYY-MM-DD         Uploaded on or before this date
//       &match=STRING             Substring match on version/model/platform/code
//       &cursor=TOKEN             R2 pagination cursor from previous response
//   POST /v1/debug-bundle/delete - Delete one device's bundles (requires X-Admin-Key
//                                 and DELETIONS_ENABLED; scripts/telemetry-deletions.py)
//
// Secrets (configure via `wrangler secret put`):
//   INGEST_API_KEY          - API key baked into HelixScreen binaries
//   GITHUB_APP_PRIVATE_KEY  - GitHub App private key (PEM)
//   ADMIN_API_KEY           - Admin API key for retrieving debug bundles
//   RESEND_API_KEY          - Resend API key for email notifications

import { getInstallationToken } from "../../shared/github";
import { escapeHtml, sendEmail } from "../../shared/email";
import { scrubBundle, scrubNote } from "./bundle-scrub";
import { scrubStrings } from "./public-scrub";
import { deviceTag, isDeviceId } from "../../shared/device";
import {
  crashFingerprint,
  findExistingIssue,
  addDuplicateComment,
  isKnownRelease,
} from "./github-app";
import { appShareOfMemory, isAppOom, oomKill, oomKillSummary, oomPlatform, oomScopeSummary } from "./oom-kill";
import { resolveBacktrace, symbolMapName } from "./symbol-resolver";
import type { CrashReport, ResolvedBacktrace } from "./symbol-resolver";

/** Worker environment bindings. */
interface Env {
  // R2 buckets
  DEBUG_BUNDLES: R2Bucket;
  RELEASES_BUCKET: R2Bucket;

  // Rate limiters
  CRASH_LIMITER: RateLimit;
  DEBUG_BUNDLE_LIMITER: RateLimit;

  // Vars (wrangler.toml [vars])
  GITHUB_REPO: string;
  GITHUB_APP_ID: string;
  NOTIFICATION_EMAIL: string;
  EMAIL_FROM: string;
  /** Bundle deletion is refused unless this is exactly "true". */
  DELETIONS_ENABLED?: string;

  // Secrets (wrangler secret put)
  INGEST_API_KEY: string;
  GITHUB_APP_PRIVATE_KEY: string;
  ADMIN_API_KEY: string;
  RESEND_API_KEY: string;
}

/** GitHub issue creation result. */
interface IssueResult {
  number: number;
  html_url: string;
  is_duplicate: boolean;
  /** Set when the report was accepted but deliberately not filed. */
  ignored?: boolean;
}

/** Metadata extracted from a debug bundle's gzipped JSON body. */
interface BundleMetadata {
  version: string;
  printer_model: string;
  klipper_version: string;
  platform: string;
  timestamp: string;
  user_note: string;
}

/** Entry in the bundle listing response. */
interface BundleListEntry {
  share_code: string;
  size: number;
  uploaded: string;
  /** "pending" while the bundle may still hold credentials the server has not removed. */
  scrub?: string;
  /** Tag of the device the bundle came from; absent on bundles stored without one. */
  device_tag?: string;
  metadata: {
    version: string;
    printer_model: string;
    platform: string;
    klipper_version: string;
    user_note: string;
  };
}

export default {
  async fetch(request: Request, env: Env, ctx: ExecutionContext): Promise<Response> {
    // Handle CORS preflight
    if (request.method === "OPTIONS") {
      return new Response(null, {
        status: 204,
        headers: corsHeaders(),
      });
    }

    const url = new URL(request.url);

    // Health check
    if (url.pathname === "/" && request.method === "GET") {
      return jsonResponse(200, {
        service: "helix-crash-worker",
        status: "ok",
        timestamp: new Date().toISOString(),
      });
    }

    // Crash report ingestion
    if (url.pathname === "/v1/report" && request.method === "POST") {
      return handleCrashReport(request, env);
    }

    // Debug bundle upload
    if (url.pathname === "/v1/debug-bundle" && request.method === "POST") {
      return handleDebugBundleUpload(request, env, ctx);
    }

    if (url.pathname === "/v1/debug-bundle/delete" && request.method === "POST") {
      return handleDebugBundleDelete(request, env);
    }

    // Debug bundle listing (must check before retrieval since /v1/debug-bundle matches both)
    if (url.pathname === "/v1/debug-bundle" && request.method === "GET") {
      return handleDebugBundleList(request, env, url);
    }

    // Debug bundle retrieval
    if (url.pathname.startsWith("/v1/debug-bundle/") && request.method === "GET") {
      return handleDebugBundleRetrieve(request, env, url);
    }

    // Debug bundle replacement by its scrubbed copy
    if (url.pathname.startsWith("/v1/debug-bundle/") && request.method === "PUT") {
      return handleDebugBundleReplace(request, env, url);
    }

    return jsonResponse(404, { error: "Not found" });
  },
} satisfies ExportedHandler<Env>;

/**
 * Handle an incoming crash report.
 * Validates the API key and payload, then creates a GitHub issue.
 */
async function handleCrashReport(request: Request, env: Env): Promise<Response> {
  // --- Authentication ---
  const apiKey = request.headers.get("X-API-Key");
  if (!apiKey || apiKey !== env.INGEST_API_KEY) {
    return jsonResponse(401, { error: "Unauthorized: invalid or missing API key" });
  }

  // --- Rate limiting (per client IP) ---
  const clientIP = request.headers.get("CF-Connecting-IP") || "unknown";
  const { success } = await env.CRASH_LIMITER.limit({ key: clientIP });
  if (!success) {
    return jsonResponse(429, { error: "Rate limit exceeded — try again later" });
  }

  // --- Parse and validate body ---
  let body: CrashReport;
  try {
    body = await request.json();
  } catch {
    return jsonResponse(400, { error: "Invalid JSON body" });
  }

  const missing = validateRequiredFields(body, ["signal", "signal_name", "app_version"]);
  if (missing.length > 0) {
    return jsonResponse(400, {
      error: `Missing required fields: ${missing.join(", ")}`,
    });
  }

  // The version is the R2 symbol-file lookup key and goes straight into the
  // issue title, so anything that isn't semver-shaped is refused outright.
  if (!isVersionShapeValid(String(body.app_version))) {
    return jsonResponse(400, { error: "Invalid app_version" });
  }

  // A HelixScreen build can only ever report one of the platforms
  // UpdateChecker::get_platform_key() compiles in, so a value outside that set
  // means the binary is not one we produced. Its addresses resolve against no
  // symbol file we publish, so the issue it would file is unactionable by
  // construction. Absent is allowed: only a present-and-unrecognized value is
  // refused, so a client that omits the field is still heard.
  const reportedPlatform = String(body.platform ?? body.app_platform ?? "");
  if (reportedPlatform !== "" && !isKnownPlatform(reportedPlatform)) {
    console.warn(`Refusing crash report from unknown platform: ${reportedPlatform}`);
    return jsonResponse(202, {
      status: "ignored",
      reason: "platform is not one a published HelixScreen build reports",
    });
  }

  // --- Create GitHub issue (or add comment to existing) ---
  try {
    const issue = await createGitHubIssue(env, body);
    if (issue.ignored) {
      return jsonResponse(202, {
        status: "ignored",
        reason: "app_version does not match a published release",
      });
    }
    return jsonResponse(issue.is_duplicate ? 200 : 201, {
      status: issue.is_duplicate ? "duplicate" : "created",
      issue_number: issue.number,
      issue_url: issue.html_url,
      is_duplicate: issue.is_duplicate || false,
    });
  } catch (err) {
    console.error("Failed to create GitHub issue:", (err as Error).message);
    return jsonResponse(500, { error: "Failed to create GitHub issue" });
  }
}

/**
 * Check that all required fields are present and non-empty.
 * Returns an array of missing field names.
 */
function validateRequiredFields(body: Record<string, unknown>, fields: string[]): string[] {
  return fields.filter(
    (f) => body[f] === undefined || body[f] === null || body[f] === ""
  );
}

/**
 * Semver shape a HelixScreen build can actually stamp (HELIX_VERSION comes from
 * VERSION.txt at compile time). The bounded digit counts also keep a hostile
 * app_version from turning into a 4 kB issue title or an R2 key with newlines.
 */
const VERSION_SHAPE = /^\d{1,4}\.\d{1,4}\.\d{1,5}([-+][0-9A-Za-z.-]{1,32})?$/;

export function isVersionShapeValid(version: string): boolean {
  return VERSION_SHAPE.test(version);
}

/**
 * Every platform key a HelixScreen build can report.
 *
 * This mirrors the return values of UpdateChecker::get_platform_key() in
 * src/update/update_checker.cpp, plus the retired keys below, which stay for
 * as long as old binaries exist in the field: a deployed binary keeps sending
 * its compile-time key forever, and the worker refusing it silently drops
 * that platform's crash reports. Removing a retired key is a fleet decision
 * (telemetry: the key no longer appears in checkins), not a code cleanup.
 * tests/shell/test_update_platform_coverage.bats fails if the current keys
 * drift or a retired key loses its reason, which is what keeps this from
 * becoming a stale second copy.
 *
 * Adding a platform means deploying this worker as well as shipping the app,
 * or the new platform's first crash reports are refused.
 */
const KNOWN_PLATFORMS = new Set([
  // Current keys (get_platform_key()).
  "ad5m",
  "android",
  "armv7",
  "esp32",
  "ios",
  "k2",
  "mips",
  "pi",
  "pi32",
  "snapmaker-u1",
  "x86",
  "x86-desktop",
  // Retired keys, accepted while pre-unify binaries remain deployed.
  "k1", // k1 -> mips (unified MIPS package); k1-series builds report it
  "ad5x", // ad5x -> mips (unified MIPS package); AD5X builds report it
  "cc1", // cc1 -> armv7 (unified armv7 binary); Centauri Carbon builds report it
]);

export function isKnownPlatform(platform: string): boolean {
  return KNOWN_PLATFORMS.has(platform);
}

/** Trim and escape a client-supplied string destined for the issue title. */
function titleField(value: string): string {
  return mdEscape(value).slice(0, 48);
}

/** The public issue for a report, which not every client scrubs before it sends it. */
export function crashIssue(
  report: CrashReport,
  fingerprint: string,
  resolved: ResolvedBacktrace | null
): { title: string; body: string } {
  // Scrubbed once for both: it is most of the request's CPU time. The stack
  // words are not printed.
  const clean = scrubStrings({ ...report, stack_dump: undefined });
  return { title: crashIssueTitle(clean), body: formatIssueBody(clean, fingerprint, resolved) };
}

/**
 * Build the issue title. Everything interpolated here comes from the device, so
 * each field is escaped and length-capped; app_version has already passed
 * {@link isVersionShapeValid}. Personal data is removed by {@link crashIssue}.
 */
export function crashIssueTitle(report: CrashReport): string {
  const kill = oomKill(report);
  if (kill) {
    // Every field in the summary and the platform passed a shape check, and
    // app_version passed isVersionShapeValid().
    if (isAppOom(kill)) {
      const pct = Math.round(100 * (appShareOfMemory(kill) ?? 0));
      return `HelixScreen used ${pct}% of memory: ${oomKillSummary(kill)} in v${report.app_version} on ${oomPlatform(report)}`;
    }
    return `${oomKillSummary(kill)} on ${oomPlatform(report)}`;
  }
  const signal = titleField(report.signal_name || `SIG${report.signal}`);
  const version = titleField(report.app_version || "unknown");

  if (report.fault_code_name && report.fault_addr) {
    const code = titleField(report.fault_code_name);
    const addr = titleField(report.fault_addr);
    return `Crash: ${signal} (${code} at ${addr}) in v${version}`;
  }
  return `Crash: ${signal} in v${version}`;
}

/**
 * Build a markdown issue body from the crash report and create it via GitHub API.
 * Uses GitHub App authentication (issues appear as "HelixScreen Crash Reporter [bot]").
 * Deduplicates by fingerprint — adds a comment to existing issues instead of creating new ones.
 */
async function createGitHubIssue(env: Env, report: CrashReport): Promise<IssueResult> {
  const [owner, repo] = env.GITHUB_REPO.split("/");

  // Get installation token from GitHub App
  const token = await getInstallationToken(
    env.GITHUB_APP_ID,
    env.GITHUB_APP_PRIVATE_KEY,
    owner,
    repo
  );

  // Reports from builds we never published can't be symbolicated — no symbol
  // file for them exists in R2 or on a release, and none ever will (#1240 came
  // from a v0.1.4 binary; VERSION.txt has never held that value). Accept the
  // POST so the device stops retrying, but don't file an issue.
  if (!(await isKnownRelease(token, owner, repo, report.app_version ?? ""))) {
    console.warn(
      `Ignoring crash from unpublished build: v${report.app_version} ` +
        `(${report.signal_name}, platform ${report.platform || "unknown"})`
    );
    return { number: 0, html_url: "", is_duplicate: false, ignored: true };
  }

  // Resolve backtrace symbols from R2 (best-effort, never throws). This runs
  // before the dedup search because the fingerprint keys on the resolved crash
  // symbol: the raw PC differs per architecture, so fingerprinting on it filed
  // one defect as four issues (#1347, #1356, #1357, #1361). The cost is that a
  // duplicate report now pays for a symbol fetch and parse too; the same
  // resolution is reused for the issue body below when one gets created.
  let resolved: ResolvedBacktrace | null = null;
  if (env.RELEASES_BUCKET) {
    try {
      resolved = await resolveBacktrace(env.RELEASES_BUCKET, report);
    } catch (err) {
      console.error("Symbol resolution failed:", (err as Error).message);
    }
  }

  const fingerprint = crashFingerprint(report, resolved);

  // Check for existing open issue with same fingerprint
  const existing = await findExistingIssue(token, owner, repo, fingerprint);
  if (existing) {
    await addDuplicateComment(token, owner, repo, existing.number, report, fingerprint);
    return { number: existing.number, html_url: existing.html_url, is_duplicate: true };
  }

  // The title includes the fault type when available (e.g., "SEGV_MAPERR at 0x00000000")
  const { title, body } = crashIssue(report, fingerprint, resolved);

  const response = await fetch(
    `https://api.github.com/repos/${env.GITHUB_REPO}/issues`,
    {
      method: "POST",
      headers: {
        Authorization: `Bearer ${token}`,
        Accept: "application/vnd.github+json",
        "User-Agent": "HelixScreen-Crash-Reporter",
        "Content-Type": "application/json",
      },
      body: JSON.stringify({
        title,
        body,
        labels: ["crash", "auto-reported"],
      }),
    }
  );

  if (!response.ok) {
    const text = await response.text();
    throw new Error(`GitHub API ${response.status}: ${text}`);
  }

  const issue = (await response.json()) as { number: number; html_url: string };
  return { number: issue.number, html_url: issue.html_url, is_duplicate: false };
}

/**
 * Escape characters that break Markdown table cells ({@code |}, newlines).
 */
export function mdEscape(s: string): string {
  return s.replace(/\|/g, "\\|").replace(/[\r\n]+/g, " ");
}

/**
 * lv_event_code_t names for crashes from builds on LVGL 9.5, i.e. reports that carry no
 * lvgl_version (only 9.6 builds record it). Frozen: it is v9.5.0's enum with the four
 * SYNC codes lvgl_display_sync_cb.patch inserted, which every 9.5-based release ships.
 * A patch that changes the enum on a 9.5 maintenance branch must change this table too.
 */
const LVGL_9_5_EVENT_NAMES: Record<number, string> = {
     0: "ALL",
     1: "PRESSED",
     2: "PRESSING",
     3: "PRESS_LOST",
     4: "SHORT_CLICKED",
     5: "SINGLE_CLICKED",
     6: "DOUBLE_CLICKED",
     7: "TRIPLE_CLICKED",
     8: "LONG_PRESSED",
     9: "LONG_PRESSED_REPEAT",
    10: "CLICKED",
    11: "RELEASED",
    12: "SCROLL_BEGIN",
    13: "SCROLL_THROW_BEGIN",
    14: "SCROLL_END",
    15: "SCROLL",
    16: "GESTURE",
    17: "KEY",
    18: "ROTARY",
    19: "FOCUSED",
    20: "DEFOCUSED",
    21: "LEAVE",
    22: "HIT_TEST",
    23: "INDEV_RESET",
    24: "HOVER_OVER",
    25: "HOVER_LEAVE",
    26: "COVER_CHECK",
    27: "REFR_EXT_DRAW_SIZE",
    28: "DRAW_MAIN_BEGIN",
    29: "DRAW_MAIN",
    30: "DRAW_MAIN_END",
    31: "DRAW_POST_BEGIN",
    32: "DRAW_POST",
    33: "DRAW_POST_END",
    34: "DRAW_TASK_ADDED",
    35: "VALUE_CHANGED",
    36: "INSERT",
    37: "REFRESH",
    38: "READY",
    39: "CANCEL",
    40: "STATE_CHANGED",
    41: "CREATE",
    42: "DELETE",
    43: "CHILD_CHANGED",
    44: "CHILD_CREATED",
    45: "CHILD_DELETED",
    46: "SCREEN_UNLOAD_START",
    47: "SCREEN_LOAD_START",
    48: "SCREEN_LOADED",
    49: "SCREEN_UNLOADED",
    50: "SIZE_CHANGED",
    51: "STYLE_CHANGED",
    52: "LAYOUT_CHANGED",
    53: "GET_SELF_SIZE",
    54: "INVALIDATE_AREA",
    55: "RESOLUTION_CHANGED",
    56: "COLOR_FORMAT_CHANGED",
    57: "REFR_REQUEST",
    58: "REFR_START",
    59: "REFR_READY",
    60: "RENDER_START",
    61: "RENDER_READY",
    62: "FLUSH_START",
    63: "FLUSH_FINISH",
    64: "FLUSH_WAIT_START",
    65: "FLUSH_WAIT_FINISH",
    66: "SYNC_START",
    67: "SYNC_FINISH",
    68: "SYNC_WAIT_START",
    69: "SYNC_WAIT_FINISH",
    70: "UPDATE_LAYOUT_COMPLETED",
    71: "VSYNC",
    72: "VSYNC_REQUEST",
    73: "TRANSLATION_LANGUAGE_CHANGED",
};

/**
 * Pick the lv_event_code_t table for the LVGL a report's binary was built on. The device
 * sends "<major>.<minor>" as lvgl_version; a report without it comes from a 9.5 build.
 */
function eventNamesFor(lvglVersion: string | undefined): Record<number, string> {
  const m = /^(\d+)\.(\d+)/.exec(lvglVersion ?? "");
  if (!m) return LVGL_9_5_EVENT_NAMES;
  const major = Number(m[1]);
  const minor = Number(m[2]);
  return major > 9 || (major === 9 && minor >= 6) ? CURRENT_LVGL_EVENT_NAMES : LVGL_9_5_EVENT_NAMES;
}

/**
 * Map an lv_event_code_t value to its symbolic name so crash issues show
 * "code=48 (DELETE)" instead of a bare integer. Unknown codes fall through to "".
 */
export function lvglEventCodeName(code: number | undefined, lvglVersion?: string): string {
  if (code == null) return "";
  // The device records e->code raw, and a preprocess dispatch carries
  // LV_EVENT_PREPROCESS (0x8000) in it. Mask it exactly the way
  // lv_event_get_code() does (lib/lvgl/src/misc/lv_event.c#lv_event_get_code) so those
  // resolve instead of falling through to "".
  return eventNamesFor(lvglVersion)[code & ~0x8000] || "";
}

/**
 * lv_event_code_t names for the LVGL in lib/lvgl, GENERATED from its lv_event.h by
 * scripts/gen_lvgl_event_codes.py -- do not edit by hand. quality-checks.sh fails on
 * drift; `make regen-lvgl-event-codes` repairs it.
 */
const CURRENT_LVGL_EVENT_NAMES: Record<number, string> = {
  /* BEGIN GENERATED lv_event_code_t (scripts/gen_lvgl_event_codes.py) */
        0: "ALL",
        1: "PRESSED",
        2: "PRESSING",
        3: "PRESS_LOST",
        4: "SHORT_CLICKED",
        5: "SINGLE_CLICKED",
        6: "DOUBLE_CLICKED",
        7: "TRIPLE_CLICKED",
        8: "LONG_PRESSED",
        9: "LONG_PRESSED_REPEAT",
       10: "CLICKED",
       11: "RELEASED",
       12: "SCROLL_BEGIN",
       13: "SCROLL_THROW_BEGIN",
       14: "SCROLL_END",
       15: "SCROLL",
       16: "GESTURE",
       17: "GESTURE_UP",
       18: "GESTURE_DOWN",
       19: "GESTURE_LEFT",
       20: "GESTURE_RIGHT",
       21: "KEY",
       22: "ROTARY",
       23: "FOCUSED",
       24: "DEFOCUSED",
       25: "LEAVE",
       26: "HIT_TEST",
       27: "INDEV_RESET",
       28: "HOVER_OVER",
       29: "HOVER_LEAVE",
       30: "COVER_CHECK",
       31: "REFR_EXT_DRAW_SIZE",
       32: "DRAW_MAIN_BEGIN",
       33: "DRAW_MAIN",
       34: "DRAW_MAIN_END",
       35: "DRAW_POST_BEGIN",
       36: "DRAW_POST",
       37: "DRAW_POST_END",
       38: "DRAW_TASK_ADDED",
       39: "VALUE_CHANGED",
       40: "INSERT",
       41: "REFRESH",
       42: "READY",
       43: "CANCEL",
       44: "STATE_CHANGED",
       45: "CHECKED",
       46: "UNCHECKED",
       47: "CREATE",
       48: "DELETE",
       49: "CHILD_CHANGED",
       50: "CHILD_CREATED",
       51: "CHILD_DELETED",
       52: "SCREEN_UNLOAD_START",
       53: "SCREEN_LOAD_START",
       54: "SCREEN_LOADED",
       55: "SCREEN_UNLOADED",
       56: "SIZE_CHANGED",
       57: "STYLE_CHANGED",
       58: "LAYOUT_CHANGED",
       59: "GET_SELF_SIZE",
       60: "INVALIDATE_AREA",
       61: "RESOLUTION_CHANGED",
       62: "COLOR_FORMAT_CHANGED",
       63: "REFR_REQUEST",
       64: "REFR_START",
       65: "REFR_READY",
       66: "RENDER_START",
       67: "RENDER_READY",
       68: "FLUSH_START",
       69: "FLUSH_FINISH",
       70: "FLUSH_WAIT_START",
       71: "FLUSH_WAIT_FINISH",
       72: "SYNC_START",
       73: "SYNC_FINISH",
       74: "SYNC_WAIT_START",
       75: "SYNC_WAIT_FINISH",
       76: "UPDATE_LAYOUT_COMPLETED",
       77: "VSYNC",
       78: "VSYNC_REQUEST",
       79: "TRANSLATION_LANGUAGE_CHANGED",
    32767: "LAST_CUSTOM",
  /* END GENERATED lv_event_code_t */
};

/**
 * Format the crash report into a structured markdown issue body, as it stands:
 * personal data is removed by {@link crashIssue}.
 */
export function formatIssueBody(r: CrashReport, fingerprint: string, resolved: ResolvedBacktrace | null): string {
  const timestamp = r.timestamp || new Date().toISOString();
  const uptime = r.uptime_seconds != null ? `${r.uptime_seconds}s` : "unknown";

  let md = `## Crash Summary

| Field | Value |
|-------|-------|
| **Signal** | ${r.signal} (${r.signal_name}) |
| **Version** | ${r.app_version} |
| **Uptime** | ${uptime} |
| **Timestamp** | ${timestamp} |
`;

  const kill = oomKill(r);
  if (kill) {
    md += `| **Cause** | ${oomKillSummary(kill)} |\n`;
    const scope = oomScopeSummary(kill);
    if (scope) md += `| **OOM scope** | ${scope} |\n`;
    if (kill.peakRssKb !== undefined && kill.memTotalKb) {
      const share = ((100 * kill.peakRssKb) / kill.memTotalKb).toFixed(1);
      md += `| **Peak RSS** | ${kill.peakRssKb} kB of ${kill.memTotalKb} kB (${share}%) |\n`;
    }
    if (kill.memAvailableKb !== undefined) {
      md += `| **Available after the kill** | ${kill.memAvailableKb} kB |\n`;
    }
    if (kill.cmaFreeKb !== undefined && kill.cmaTotalKb) {
      md += `| **CMA free after the kill** | ${kill.cmaFreeKb} kB of ${kill.cmaTotalKb} kB |\n`;
    }
    const after = [
      kill.memFreeKb !== undefined ? `free ${kill.memFreeKb} kB` : "",
      kill.shmemKb !== undefined ? `shmem ${kill.shmemKb} kB` : "",
      kill.anonKb !== undefined ? `anon ${kill.anonKb} kB` : "",
    ].filter(Boolean);
    if (after.length) {
      md += `| **Memory after the kill** | ${after.join(", ")} |\n`;
    }
    if (kill.gpuDrivers) {
      const mem =
        kill.gpuMemKb !== undefined
          ? `${kill.gpuMemKb} kB at the last sample, peak ${kill.gpuMemPeakKb ?? kill.gpuMemKb} kB`
          : "memory not reported by the driver";
      md += `| **GPU (${kill.gpuDrivers})** | ${mem} |\n`;
    }
  }

  // Fault info (Phase 2)
  if (r.fault_code_name && r.fault_addr) {
    md += `| **Fault** | ${mdEscape(r.fault_code_name)} at ${mdEscape(r.fault_addr)} |\n`;
  }

  if (r.exception) {
    md += `| **Exception** | ${mdEscape(r.exception)} |\n`;
  }

  if (typeof r.thread === "string" && r.thread) {
    md += `| **Thread** | \`${mdEscape(r.thread)}\` |\n`;
  }

  if (r.queue_callback) {
    md += `| **Queue Callback** | \`${mdEscape(r.queue_callback)}\` |\n`;
  }

  // LVGL event under dispatch at crash time (set by event_send_core hook).
  if (r.event_target) {
    const codeName = lvglEventCodeName(r.event_code, r.lvgl_version);
    const codePart = r.event_code != null ? ` code=${r.event_code}${codeName ? ` (${codeName})` : ""}` : "";
    const origPart = r.event_original_target && r.event_original_target !== r.event_target
      ? ` original=\`${mdEscape(r.event_original_target)}\``
      : "";
    md += `| **LVGL Event** | target=\`${mdEscape(r.event_target)}\`${origPart}${codePart} |\n`;
  }

  if (r.debug_bundle_share_code) {
    const code = mdEscape(r.debug_bundle_share_code);
    md += `| **Debug Bundle** | \`${code}\` (use \`./scripts/debug-bundle.sh ${code}\`) |\n`;
  }

  // Heap snapshot (cached on-device every ~10s; tells us memory pressure state at crash time).
  // The device writes glibc fields (arena/used/free) and LVGL fields (lv_*) as groups — if the
  // group's lead key is set, the rest are guaranteed present.
  if (r.heap) {
    const h = r.heap;
    const parts: string[] = [];
    if (h.rss_kb != null) parts.push(`RSS ${h.rss_kb}kB`);
    if (h.arena_kb != null) parts.push(`arena ${h.arena_kb}kB (${h.used_kb} used / ${h.free_kb} free)`);
    if (h.lv_total_kb != null) {
      parts.push(`LVGL ${h.lv_used_pct}% used, ${h.lv_frag_pct}% frag, biggest-free ${h.lv_free_biggest_kb}kB`);
    }
    if (h.age_ms != null) parts.push(`snapshot age ${h.age_ms}ms`);
    if (parts.length > 0) {
      md += `| **Heap** | ${parts.join(" · ")} |\n`;
    }
  }

  // Register state (Phase 2) — with resolved symbols when available
  if (r.registers) {
    md += `\n## Registers

| Register | Value |
|----------|-------|
`;
    const regs = resolved?.resolvedRegisters || {};
    for (const [reg, val] of Object.entries(r.registers)) {
      if (!val) continue;
      const label = reg.toUpperCase();
      const sym = regs[reg];
      if (sym) {
        md += `| **${label}** | \`${val}\` → \`${sym}\` |\n`;
      } else {
        md += `| **${label}** | \`${val}\` |\n`;
      }
    }
  }

  // Extra registers (ARM32: r0-r12, fp, ip)
  if (r.extra_registers && Object.keys(r.extra_registers).length > 0) {
    md += `\n### All Registers\n\n`;
    md += `| Register | Value |\n|----------|-------|\n`;
    for (const [reg, val] of Object.entries(r.extra_registers)) {
      md += `| **${reg}** | \`${val}\` |\n`;
    }
  }

  // System info section (all fields optional)
  if (
    r.platform ||
    r.display_backend ||
    r.ram_mb ||
    r.cpu_cores ||
    r.printer_model ||
    r.klipper_version ||
    r.mod_flavor ||
    r.config_dir ||
    r.cache_dir
  ) {
    md += `\n## System Info

| Field | Value |
|-------|-------|
`;
    if (r.platform) md += `| **Platform** | ${mdEscape(r.platform)} |\n`;
    if (r.mod_flavor) md += `| **Mod flavor** | ${mdEscape(r.mod_flavor)} |\n`;
    if (r.display_backend) md += `| **Display** | ${mdEscape(r.display_backend)} |\n`;
    if (r.ram_mb) md += `| **RAM** | ${r.ram_mb} MB |\n`;
    if (r.cpu_cores) md += `| **CPU** | ${r.cpu_cores} cores |\n`;
    if (r.printer_model) md += `| **Printer** | ${mdEscape(r.printer_model)} |\n`;
    if (r.klipper_version) md += `| **Klipper** | ${mdEscape(r.klipper_version)} |\n`;
    if (r.config_dir) md += `| **Config dir** | \`${mdEscape(r.config_dir)}\` |\n`;
    if (r.cache_dir) {
      const tier = r.cache_tier ? ` (${mdEscape(r.cache_tier)})` : "";
      md += `| **Cache** | \`${mdEscape(r.cache_dir)}\`${tier} |\n`;
    }
  }

  // Backtrace section — with resolved symbols when available
  if (r.backtrace && r.backtrace.length > 0) {
    md += `\n## Backtrace\n\n`;

    if (resolved?.frames?.some((f) => f.symbol)) {
      // Resolved backtrace: show as table
      md += `| # | Address | Symbol |\n|---|---------|--------|\n`;
      for (let i = 0; i < resolved.frames.length; i++) {
        const f = resolved.frames[i];
        const sym = f.symbol ? `\`${f.symbol}\`` : "(unknown)";
        md += `| ${i} | \`${f.raw}\` | ${sym} |\n`;
      }

      // Add metadata about resolution
      const parts: string[] = [];
      if (resolved.loadBase) {
        parts.push(
          resolved.autoDetectedBase
            ? `load_base: ${resolved.loadBase} (auto-detected)`
            : `load_base: ${resolved.loadBase}`
        );
      }
      parts.push(`symbol file: v${r.app_version}/${symbolMapName(r)}.sym`);
      if (r.bt_source === "stack_scan") {
        parts.push("frames below crash_signal_handler are stack-scanned, not live (may be stale)");
      }
      md += `\n<sub>${parts.join(" · ")}</sub>\n`;
    } else {
      // Unresolved: raw addresses in code block (original format)
      md += `\`\`\`\n${r.backtrace.join("\n")}\n\`\`\`\n`;
      if (resolved?.symbolFileFound === false) {
        md += `\n<sub>No symbol file found for v${r.app_version}/${symbolMapName(r) ?? "unknown"}</sub>\n`;
      }
    }
  }

  // Stack scan results (ARM32: return addresses found in stack dump)
  if (resolved?.stackScan && resolved.stackScan.length > 0) {
    md += `\n## Stack Scan (likely call chain)\n\n`;
    md += `Addresses found on the stack within the binary's .text range:\n\n`;
    md += `| SP+offset | Address | Symbol |\n|-----------|---------|--------|\n`;
    for (const entry of resolved.stackScan) {
      md += `| SP+0x${entry.offset.toString(16)} | \`${entry.raw}\` | \`${entry.symbol}\` |\n`;
    }
  }

  // Activity breadcrumbs from the in-process ring buffer. The tail is the most
  // recent activity — whichever panel/modal/tick was active just before the crash.
  if (r.breadcrumbs && r.breadcrumbs.length > 0) {
    md += `\n## Breadcrumbs (recent activity)\n\n`;
    md += `\`\`\`\n${r.breadcrumbs.join("\n")}\n\`\`\`\n`;
  }

  // Memory map (collapsed — helps identify what's at crash addresses)
  if (r.memory_map && r.memory_map.length > 0) {
    md += `\n<details>\n<summary>Memory Map (${r.memory_map.length} regions)</summary>\n\n`;
    md += `\`\`\`\n${r.memory_map.join("\n")}\n\`\`\`\n\n</details>\n`;
  }

  // Log tail in a collapsed section
  if (r.log_tail && r.log_tail.length > 0) {
    md += `
<details>
<summary>Log Tail (last ${r.log_tail.length} lines)</summary>

\`\`\`
${r.log_tail.join("\n")}
\`\`\`

</details>
`;
  }

  md += `\n---\n*Auto-reported by HelixScreen Crash Reporter*\n`;
  if (fingerprint) {
    md += `<sub>Fingerprint: \`${fingerprint}\`</sub>\n`;
  }

  return md;
}

/**
 * Generate a random share code using an unambiguous character set.
 * Excludes I, O, 0, 1 to avoid confusion when reading codes aloud.
 */
function generateShareCode(length = 8): string {
  const charset = "ABCDEFGHJKLMNPQRSTUVWXYZ23456789";
  const values = crypto.getRandomValues(new Uint8Array(length));
  return Array.from(values, (v) => charset[v % charset.length]).join("");
}

/**
 * Handle an incoming debug bundle upload.
 * Validates the API key and payload, stores in R2, returns a share code.
 *
 * Every bundle is stored as it came, marked `scrub: "pending"`, and checked for
 * credentials only once the response is out: a Workers Free request is killed at
 * its CPU limit, which no catch sees, and that must cost neither the bundle nor
 * its share code. A mark that stays is cleared by
 * `scripts/scrub-stored.ts --pending`.
 */
async function handleDebugBundleUpload(
  request: Request,
  env: Env,
  ctx: ExecutionContext
): Promise<Response> {
  // --- Authentication ---
  const apiKey = request.headers.get("X-API-Key");
  if (!apiKey || apiKey !== env.INGEST_API_KEY) {
    return jsonResponse(401, { error: "Unauthorized: invalid or missing API key" });
  }

  // --- Rate limiting (per client IP) ---
  const clientIP = request.headers.get("CF-Connecting-IP") || "unknown";
  const { success } = await env.DEBUG_BUNDLE_LIMITER.limit({ key: clientIP });
  if (!success) {
    return jsonResponse(429, { error: "Rate limit exceeded — try again later" });
  }

  // --- Read and validate body ---
  const body = await request.arrayBuffer();
  if (!body || body.byteLength === 0) {
    return jsonResponse(400, { error: "Empty body" });
  }

  const maxSize = 500 * 1024; // 500KB
  if (body.byteLength > maxSize) {
    return jsonResponse(413, { error: "Payload too large (max 500KB)" });
  }

  // --- Extract metadata and store in R2 with a share code ---
  // Metadata is decompressed from the gzipped body and stored as R2 custom
  // metadata so the list endpoint can filter/display without decompressing
  // every bundle. Bundles uploaded before this change lack custom metadata
  // and show empty fields in listings.
  const shareCode = generateShareCode();
  const text = await gunzipText(body);
  // A deletion request finds a bundle by the device_id inside it, so one that
  // cannot be read is not stored.
  const bundle = extractBundleMetadata(text);
  if (!bundle) {
    return jsonResponse(400, { error: "Body must be a gzipped JSON object" });
  }
  const { metadata, deviceId } = bundle;

  const customMetadata = {
    // What a deletion request finds this bundle by.
    // Always set: the deletion job opens every bundle that has no tag.
    device_tag: isDeviceId(deviceId) ? await deviceTag(deviceId) : "none",
    version: metadata.version,
    printer_model: metadata.printer_model,
    platform: metadata.platform,
    klipper_version: metadata.klipper_version,
    user_note: metadata.user_note.slice(0, 100),
    uploaded: new Date().toISOString(),
  };
  await env.DEBUG_BUNDLES.put(shareCode, body, {
    httpMetadata: {
      contentType: "application/json",
      contentEncoding: "gzip",
    },
    customMetadata: { ...customMetadata, scrub: "pending" },
  });

  // --- Send email notification (best-effort, don't fail the upload) ---
  try {
    await sendBundleNotification(env, shareCode, metadata);
  } catch (err) {
    console.error("Failed to send bundle notification:", (err as Error).message);
  }

  // Nothing may be awaited between this and the return: the scrub's timer then
  // cannot fire before the runtime has the response.
  ctx.waitUntil(scrubAfterResponse(env, shareCode, body, text, customMetadata));
  return jsonResponse(201, { share_code: shareCode });
}

/** Time for a response already handed to the runtime to be sent. Waiting costs no CPU. */
const RESPONSE_SEND_MS = 100;

/**
 * Settle a just-stored bundle's pending mark: overwrite it with its scrubbed
 * copy, or with the same bytes when there is nothing to redact. A scrubbed copy
 * is stored as plain JSON, since compressing it again costs more CPU than the
 * rest of the request.
 */
async function scrubAfterResponse(
  env: Env,
  shareCode: string,
  body: ArrayBuffer,
  text: string,
  customMetadata: Record<string, string>
): Promise<void> {
  await new Promise((resolve) => setTimeout(resolve, RESPONSE_SEND_MS));
  try {
    const { text: clean, redacted } = scrubBundle(text);
    const unchanged = redacted.length === 0;
    await env.DEBUG_BUNDLES.put(shareCode, unchanged ? body : clean, {
      httpMetadata: {
        contentType: "application/json",
        ...(unchanged ? { contentEncoding: "gzip" } : {}),
      },
      customMetadata,
    });
    if (!unchanged) console.log(`Scrubbed bundle ${shareCode}: ${redacted.join(", ")}`);
  } catch (err) {
    console.error(`Bundle ${shareCode} stays scrub-pending:`, (err as Error).message);
  }
}

/** Whether the request carries the admin key. The comparison's time says nothing about the key. */
async function isAdmin(request: Request, env: Env): Promise<boolean> {
  const given = request.headers.get("X-Admin-Key");
  if (!given || !env.ADMIN_API_KEY) return false;
  const digest = async (key: string) =>
    new Uint8Array(await crypto.subtle.digest("SHA-256", new TextEncoder().encode(key)));
  const [a, b] = await Promise.all([digest(given), digest(env.ADMIN_API_KEY)]);
  let difference = 0;
  for (let i = 0; i < a.length; i++) difference |= a[i] ^ b[i];
  return difference === 0;
}

/**
 * Replace a stored bundle's body with its scrubbed copy (gzipped JSON).
 * Requires the admin API key, and the X-Bundle-Etag that GET returned, so the
 * copy can only replace the object it was made from. Metadata is kept, and the
 * original upload time is pinned in it: R2's own `uploaded` moves on overwrite.
 * `X-Bundle-Scrub: pending` marks the body as one that still needs scrubbing.
 */
async function handleDebugBundleReplace(request: Request, env: Env, url: URL): Promise<Response> {
  if (!(await isAdmin(request, env))) {
    return jsonResponse(401, { error: "Unauthorized: invalid or missing admin key" });
  }

  const code = url.pathname.split("/").pop() || "";
  const existing = await env.DEBUG_BUNDLES.head(code);
  if (!existing) {
    return jsonResponse(404, { error: "Debug bundle not found" });
  }
  const etag = request.headers.get("X-Bundle-Etag");
  if (etag !== existing.etag) {
    return jsonResponse(412, { error: "X-Bundle-Etag does not match the stored bundle" });
  }

  const body = await request.arrayBuffer();
  if (body.byteLength > 1024 * 1024) {
    return jsonResponse(413, { error: "Payload too large (max 1MB)" });
  }
  try {
    JSON.parse(await gunzipText(body));
  } catch {
    return jsonResponse(400, { error: "Body must be gzipped JSON" });
  }

  const { scrub: _mark, ...kept } = existing.customMetadata ?? {};
  const pending = request.headers.get("X-Bundle-Scrub") === "pending";
  const stored = await env.DEBUG_BUNDLES.put(code, body, {
    onlyIf: { etagMatches: etag },
    httpMetadata: { contentType: "application/json", contentEncoding: "gzip" },
    customMetadata: {
      ...kept,
      uploaded: kept.uploaded || existing.uploaded.toISOString(),
      ...(pending ? { scrub: "pending" } : {}),
    },
  });
  if (!stored) {
    return jsonResponse(412, { error: "The stored bundle changed meanwhile" });
  }
  return jsonResponse(200, { share_code: code });
}

/** Bundles one delete call may name. */
const MAX_DELETE_CODES = 100;

/**
 * Delete bundles of one device. A bundle tagged as another device's refuses the whole
 * call. One stored without a tag is deleted on the caller's word: the deletion job reads
 * its device_id first.
 */
async function handleDebugBundleDelete(request: Request, env: Env): Promise<Response> {
  if (!(await isAdmin(request, env))) {
    return jsonResponse(401, { error: "Unauthorized: invalid or missing admin key" });
  }
  if (env.DELETIONS_ENABLED !== "true") {
    return jsonResponse(503, { error: "Deletion is switched off" });
  }

  let body: { device_tag?: unknown; codes?: unknown } | null;
  try {
    body = await request.json();
  } catch {
    body = null;
  }
  const tag = body?.device_tag;
  const codes = body?.codes;
  if (
    typeof tag !== "string" ||
    !/^[0-9a-f]{16}$/.test(tag) ||
    !Array.isArray(codes) ||
    codes.length === 0 ||
    codes.length > MAX_DELETE_CODES ||
    !codes.every((c) => typeof c === "string" && /^[A-Z0-9]{4,32}$/.test(c))
  ) {
    return jsonResponse(400, { error: `Body must be device_tag and 1-${MAX_DELETE_CODES} share codes` });
  }

  for (const code of codes as string[]) {
    const stored = (await env.DEBUG_BUNDLES.head(code))?.customMetadata?.device_tag;
    if (stored && stored !== tag) {
      return jsonResponse(400, { error: "A bundle belongs to another device", code });
    }
  }
  await env.DEBUG_BUNDLES.delete(codes as string[]);
  console.log(`${new Date().toISOString()} [deletions] deleted ${codes.length} debug bundles for ${tag.slice(0, 8)}`);
  return jsonResponse(200, { deleted: codes.length });
}

/**
 * Retrieve a debug bundle by share code.
 * Requires admin API key for access.
 */
async function handleDebugBundleRetrieve(request: Request, env: Env, url: URL): Promise<Response> {
  // --- Authentication (admin key) ---
  if (!(await isAdmin(request, env))) {
    return jsonResponse(401, { error: "Unauthorized: invalid or missing admin key" });
  }

  // --- Extract share code from URL ---
  const code = url.pathname.split("/").pop();
  if (!code) {
    return jsonResponse(400, { error: "Missing share code" });
  }

  // --- Retrieve from R2 ---
  const object = await env.DEBUG_BUNDLES.get(code);
  if (!object) {
    return jsonResponse(404, { error: "Debug bundle not found" });
  }

  return new Response(object.body, {
    status: 200,
    headers: {
      "Content-Type": "application/json",
      ...(object.httpMetadata?.contentEncoding === "gzip" ? { "Content-Encoding": "gzip" } : {}),
      "X-Bundle-Etag": object.etag,
      "X-Bundle-Uploaded": object.customMetadata?.uploaded || object.uploaded.toISOString(),
      ...corsHeaders(),
    },
  });
}

/**
 * List debug bundles with optional filtering.
 * Requires admin API key (X-Admin-Key header).
 *
 * Query params:
 *   limit  - Max results, 1-100 (default 20)
 *   since  - ISO date (YYYY-MM-DD); only bundles uploaded on or after
 *   until  - ISO date (YYYY-MM-DD); only bundles uploaded on or before (inclusive)
 *   match  - Case-insensitive substring matched against version, printer_model,
 *            platform, klipper_version, and share_code
 *   cursor - R2 pagination token from a previous truncated response, for a
 *            request without since, until or match; those read the whole bucket
 *
 * Returns { bundles: BundleListEntry[], truncated: boolean, cursor?: string }.
 * Bundles uploaded before custom metadata was added will have empty metadata fields.
 */
async function handleDebugBundleList(request: Request, env: Env, url: URL): Promise<Response> {
  // --- Authentication (admin key) ---
  if (!(await isAdmin(request, env))) {
    return jsonResponse(401, { error: "Unauthorized: invalid or missing admin key" });
  }

  // --- Parse query parameters ---
  const limitParam = parseInt(url.searchParams.get("limit") || "20", 10);
  const limit = Math.min(Math.max(1, limitParam), 100);
  const since = url.searchParams.get("since") || null;
  const until = url.searchParams.get("until") || null;
  const match = url.searchParams.get("match")?.toLowerCase() || null;
  const cursor = url.searchParams.get("cursor") || undefined;

  // --- List objects from R2 ---
  // R2 lists by key, and a share code says nothing about age, so a filtered
  // answer needs every page before it can be sorted and cut to the limit. An
  // unfiltered request walks the bucket one page per cursor.
  const filtered = Boolean(match || since || until);
  const objects: R2Object[] = [];
  let next = cursor;
  do {
    const page = await env.DEBUG_BUNDLES.list({
      limit: filtered ? 1000 : limit,
      cursor: next,
      include: ["httpMetadata", "customMetadata"],
    });
    objects.push(...page.objects);
    next = page.truncated ? page.cursor : undefined;
  } while (filtered && next);

  // --- Build result array with filtering ---
  const bundles: BundleListEntry[] = [];

  for (const obj of objects) {
    const custom = obj.customMetadata || {};
    const uploaded = custom.uploaded || obj.uploaded?.toISOString() || "";

    // Date range filtering
    if (since && uploaded < since) continue;
    if (until) {
      // "until" is inclusive of the full day
      const untilEnd = until.length === 10 ? until + "T23:59:59Z" : until;
      if (uploaded > untilEnd) continue;
    }

    // Pattern matching against metadata values
    if (match) {
      const searchable = [
        custom.version || "",
        custom.printer_model || "",
        custom.platform || "",
        custom.klipper_version || "",
        custom.user_note || "",
        obj.key,
      ]
        .join(" ")
        .toLowerCase();
      if (!searchable.includes(match)) continue;
    }

    bundles.push({
      share_code: obj.key,
      size: obj.size,
      uploaded,
      ...(custom.scrub ? { scrub: custom.scrub } : {}),
      ...(custom.device_tag ? { device_tag: custom.device_tag } : {}),
      metadata: {
        version: custom.version || "",
        printer_model: custom.printer_model || "",
        platform: custom.platform || "",
        klipper_version: custom.klipper_version || "",
        user_note: custom.user_note || "",
      },
    });
  }

  // Sort newest-first by uploaded timestamp
  bundles.sort((a, b) => b.uploaded.localeCompare(a.uploaded));

  return jsonResponse(200, {
    bundles: bundles.slice(0, limit),
    truncated: Boolean(next) || bundles.length > limit,
    cursor: next,
  });
}

// A bundle's JSON is a few MB. The cap keeps a crafted upload from expanding
// past the isolate's memory.
const MAX_BUNDLE_TEXT = 16 * 1024 * 1024;

/** The text of a gzipped body, or "" when it is not gzip or expands too far. */
async function gunzipText(gzippedBody: ArrayBuffer): Promise<string> {
  try {
    const stream = new Blob([gzippedBody]).stream().pipeThrough(new DecompressionStream("gzip"));
    const reader = stream.getReader();
    const chunks: Uint8Array[] = [];
    let size = 0;
    for (;;) {
      const { done, value } = await reader.read();
      if (done) break;
      size += value.byteLength;
      if (size > MAX_BUNDLE_TEXT) return "";
      chunks.push(value);
    }
    return await new Blob(chunks).text();
  } catch {
    return "";
  }
}

/**
 * Extract version, printer_model, timestamp, etc. from a bundle's JSON.
 * Null when the text is not a JSON object.
 */
function extractBundleMetadata(text: string): { metadata: BundleMetadata; deviceId: string } | null {
  let parsed: unknown;
  try {
    parsed = JSON.parse(text);
  } catch {
    return null;
  }
  if (typeof parsed !== "object" || parsed === null || Array.isArray(parsed)) return null;
  const json = parsed as Record<string, unknown>;
  const printerInfo = (json.printer ?? json.printer_info) as Record<string, string> | undefined;
  const systemInfo = (json.system ?? json.system_info) as Record<string, string> | undefined;
  const rawNote = typeof json.user_note === "string" ? scrubNote(json.user_note) : "";
  // The uploader chooses every value: only a string is taken.
  const stringOr = (value: unknown, fallback = "unknown"): string =>
    typeof value === "string" && value ? value : fallback;
  const metadata = {
    version: stringOr(json.version),
    printer_model: stringOr(printerInfo?.model),
    klipper_version: stringOr(printerInfo?.klipper_version),
    platform: stringOr(systemInfo?.platform),
    timestamp: stringOr(json.timestamp, new Date().toISOString()),
    user_note: rawNote.slice(0, 500),
  };
  return { metadata, deviceId: typeof json.device_id === "string" ? json.device_id : "" };
}

/**
 * Send a notification email via Resend when a debug bundle is uploaded.
 */
async function sendBundleNotification(
  env: Env,
  shareCode: string,
  metadata: BundleMetadata
): Promise<void> {
  if (!env.RESEND_API_KEY) {
    console.warn("RESEND_API_KEY not set, skipping notification");
    return;
  }

  const from = env.EMAIL_FROM || "HelixScreen <noreply@helixscreen.org>";
  const to = env.NOTIFICATION_EMAIL;
  if (!to) {
    console.warn("NOTIFICATION_EMAIL not set, skipping notification");
    return;
  }

  const subject = `Debug Bundle: ${shareCode} — ${metadata.printer_model} v${metadata.version}`;

  const html = `
    <h2>New Debug Bundle Uploaded</h2>
    <table style="border-collapse: collapse; font-family: monospace;">
      <tr><td style="padding: 4px 12px 4px 0; font-weight: bold;">Share Code</td><td>${shareCode}</td></tr>
      <tr><td style="padding: 4px 12px 4px 0; font-weight: bold;">Version</td><td>${escapeHtml(metadata.version)}</td></tr>
      <tr><td style="padding: 4px 12px 4px 0; font-weight: bold;">Printer</td><td>${escapeHtml(metadata.printer_model)}</td></tr>
      <tr><td style="padding: 4px 12px 4px 0; font-weight: bold;">Klipper</td><td>${escapeHtml(metadata.klipper_version)}</td></tr>
      <tr><td style="padding: 4px 12px 4px 0; font-weight: bold;">Platform</td><td>${escapeHtml(metadata.platform)}</td></tr>
      <tr><td style="padding: 4px 12px 4px 0; font-weight: bold;">Time</td><td>${escapeHtml(metadata.timestamp)}</td></tr>${metadata.user_note ? `
      <tr><td style="padding: 4px 12px 4px 0; font-weight: bold;">User Note</td><td>${escapeHtml(metadata.user_note)}</td></tr>` : ""}
    </table>
    <p style="margin-top: 16px;">Retrieve with:</p>
    <pre style="background: #f4f4f4; padding: 8px; border-radius: 4px;">curl --compressed -H "X-Admin-Key: \$HELIX_ADMIN_KEY" https://crash.helixscreen.org/v1/debug-bundle/${shareCode}</pre>
  `;

  const text = `New Debug Bundle: ${shareCode}
Version: ${metadata.version}
Printer: ${metadata.printer_model}
Klipper: ${metadata.klipper_version}
Platform: ${metadata.platform}
Time: ${metadata.timestamp}${metadata.user_note ? `\nUser Note: ${metadata.user_note}` : ""}

Retrieve: curl --compressed -H "X-Admin-Key: $HELIX_ADMIN_KEY" https://crash.helixscreen.org/v1/debug-bundle/${shareCode}`;

  await sendEmail({ apiKey: env.RESEND_API_KEY, from, to }, { subject, html, text });
}

/**
 * Build a JSON response with CORS headers.
 */
function jsonResponse(status: number, data: Record<string, unknown>): Response {
  return new Response(JSON.stringify(data), {
    status,
    headers: {
      "Content-Type": "application/json",
      ...corsHeaders(),
    },
  });
}

/**
 * Standard CORS headers.
 * Not strictly needed for device-to-worker traffic, but included for
 * completeness if a web dashboard ever hits this endpoint.
 */
function corsHeaders(): Record<string, string> {
  return {
    "Access-Control-Allow-Origin": "*",
    "Access-Control-Allow-Methods": "GET, POST, OPTIONS",
    "Access-Control-Allow-Headers": "Content-Type, X-API-Key, X-Admin-Key",
  };
}
