// SPDX-License-Identifier: GPL-3.0-or-later
// Builds the loop's dependencies from the Worker environment and runs it. Reads come
// from Analytics Engine, state and reports live in R2.

import { fetchHealth } from "../health_source";
import { fetchUsageDigest } from "../usage";
import { fetchFrictionDigest } from "../friction";
import { USAGE_DIGEST_DAYS } from "./thresholds";
import { executeQuery, updateFailureGroupsQuery, HEALTH_WINDOWS, type QueryConfig } from "../queries";
import { num, rowsOf, str } from "../schema";
import type { UpdateFailureGroup } from "./findings";
import { githubConfigured, githubIssueTracker, githubReleaseList, githubReleasedVersions, githubToken, r2Store, resendMailer, type LoopEnv } from "./ports";
import { indexedReleasedVersions, loadReleaseIndex, refreshReleaseIndex } from "../release_index";
import { compareRelease } from "../release_sample";
import { updateFirstSeen } from "../first_seen";
import { stuckDeletions } from "../deletions";
import { runLoop, type LoopDeps, type LoopMode } from "./run";

export interface LoopWorkerEnv extends LoopEnv {
  TELEMETRY_BUCKET: R2Bucket;
  CLOUDFLARE_ACCOUNT_ID: string;
  HELIX_ANALYTICS_READ_TOKEN?: string;
}

/** Null when the Analytics Engine credentials are missing. */
export function queryConfigOf(env: LoopWorkerEnv): QueryConfig | null {
  if (!env.CLOUDFLARE_ACCOUNT_ID || !env.HELIX_ANALYTICS_READ_TOKEN) return null;
  return { accountId: env.CLOUDFLARE_ACCOUNT_ID, apiToken: env.HELIX_ANALYTICS_READ_TOKEN };
}

/** Why a loop read of Analytics Engine fails when its credentials are missing. */
const NO_ANALYTICS = "Analytics Engine not configured";

/**
 * The loop's ports. With `config` null every Analytics Engine read rejects with NO_ANALYTICS,
 * which leaves the issue sync, reading only R2 and GitHub, able to run.
 */
export function loopDeps(env: LoopWorkerEnv, config: QueryConfig | null, now: Date): LoopDeps {
  const ae = (): QueryConfig => {
    if (!config) throw new Error(NO_ANALYTICS);
    return config;
  };
  const github = githubConfigured(env) ? { getToken: githubToken(env) } : null;
  // One read of the release index per run, shared by the released versions and the comparisons.
  let index: ReturnType<typeof loadReleaseIndex> | null = null;
  const loadIndex = () => (index ??= loadReleaseIndex(r2Store(env.TELEMETRY_BUCKET)));
  return {
    health: async () => fetchHealth(ae(), now.toISOString().slice(0, 10)),
    async updateGroups(): Promise<UpdateFailureGroup[]> {
      const res = await executeQuery(ae(), updateFailureGroupsQuery(HEALTH_WINDOWS.cur));
      return rowsOf(res).map((r) => ({
        platform: str(r.platform),
        reason: str(r.reason),
        from: str(r.from_ver),
        to: str(r.to_ver),
        failures: num(r.failures),
        devices: num(r.devices),
      }));
    },
    releasedVersions: github ? indexedReleasedVersions(loadIndex, githubReleasedVersions(env, github), now) : null,
    releases: {
      index: loadIndex,
      async compare(release, ageDays) {
        const idx = await loadIndex();
        return idx ? compareRelease(ae(), idx, release, now, ageDays) : null;
      },
    },
    usage: async () => fetchUsageDigest(ae(), USAGE_DIGEST_DAYS),
    friction: async () => fetchFrictionDigest(ae(), USAGE_DIGEST_DAYS),
    stuckDeletions: () => stuckDeletions(env.TELEMETRY_BUCKET, now),
    tracker: github ? githubIssueTracker(env, github) : null,
    mailer: env.RESEND_API_KEY ? resendMailer(env) : null,
    store: r2Store(env.TELEMETRY_BUCKET),
    now,
    dashboardUrl: env.DASHBOARD_URL ?? "",
  };
}

/** How many outcomes of each action an issue sync had, e.g. {"created":2,"held":1}. */
function issueCounts(issues: readonly { action: string }[]): string {
  const counts: Record<string, number> = {};
  for (const o of issues) counts[o.action] = (counts[o.action] ?? 0) + 1;
  return JSON.stringify(counts);
}

/**
 * One scheduled loop run: the daily one at 13:00 UTC, the release one at 14:00 UTC, the weekly
 * one at 14:00 UTC on Mondays and its issue sync at 14:30. Each runs in its own invocation, the
 * two at 14:00 included, because together they send more subrequests than one invocation may.
 * Every run but the issue sync needs Analytics Engine. A failure is logged and never rejects.
 */
export async function runScheduledLoop(env: LoopWorkerEnv, now: Date, mode: LoopMode): Promise<void> {
  const config = queryConfigOf(env);
  if (!config && mode !== "sync") {
    console.error(`[loop] ${now.toISOString()} skipped: ${NO_ANALYTICS}`);
    return;
  }
  try {
    const result = await runLoop(mode, loopDeps(env, config, now), false);
    const sent =
      result.mode === "release"
        ? `snapshots=${JSON.stringify(result.snapshots)} emails=${result.emails.length}`
        : result.mode === "sync"
          ? `issues=${issueCounts(result.issues)}`
          : `alertsSent=${JSON.stringify(result.alertsSent)}`;
    const line = `[loop] ${new Date().toISOString()} ${mode} run: ${sent} skipped=${JSON.stringify(result.skipped)}`;
    if (result.skipped.length) console.error(line);
    else console.log(line);
  } catch (err) {
    console.error(`[loop] ${new Date().toISOString()} ${mode} run failed: ${err instanceof Error ? err.message : String(err)}`);
  }
}

/**
 * Refreshes releases/index.json from GitHub's release list, on the 02:10 UTC cron. Without the
 * GitHub App it does nothing; a failure is logged, never thrown, and the stored index stays.
 */
export async function refreshReleaseIndexScheduled(env: LoopWorkerEnv, now: Date): Promise<void> {
  if (!githubConfigured(env)) {
    console.log(`[releases] ${now.toISOString()} index not refreshed: GitHub is not configured`);
    return;
  }
  try {
    const index = await refreshReleaseIndex(r2Store(env.TELEMETRY_BUCKET), githubReleaseList(env), now);
    console.log(`[releases] ${new Date().toISOString()} index holds ${index?.releases.length ?? 0} releases`);
  } catch (err) {
    console.error(`[releases] ${new Date().toISOString()} index refresh failed: ${err instanceof Error ? err.message : String(err)}`);
  }
}

/**
 * Folds the last days' devices into the first-seen register, on the 02:10 UTC cron. Without
 * Analytics Engine it does nothing; a failure is logged, never thrown, and the stored register stays.
 */
export async function updateFirstSeenScheduled(env: LoopWorkerEnv, now: Date): Promise<void> {
  const config = queryConfigOf(env);
  if (!config) {
    console.log(`[first-seen] ${now.toISOString()} not updated: Analytics Engine not configured`);
    return;
  }
  try {
    const register = await updateFirstSeen(r2Store(env.TELEMETRY_BUCKET), config, now);
    console.log(`[first-seen] ${new Date().toISOString()} register holds ${Object.keys(register.devices).length} devices since ${register.since}`);
  } catch (err) {
    console.error(`[first-seen] ${new Date().toISOString()} update failed: ${err instanceof Error ? err.message : String(err)}`);
  }
}
