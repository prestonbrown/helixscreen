// SPDX-License-Identifier: GPL-3.0-or-later
// The published releases and when each went out, kept in R2 so the dashboard, the release
// emails and the release snapshots read one copy instead of asking GitHub each time. The
// 02:10 UTC cron refreshes it. Pure apart from the store, so the dashboard imports its types.

import type { ObjectStore } from "./loop/types";
import { compareVersions } from "./versions";

export const RELEASE_INDEX_KEY = "releases/index.json";

/** The fields of a GitHub release (GET /repos/{owner}/{repo}/releases) the index reads. */
export interface GithubRelease {
  tag_name: string;
  published_at: string | null;
  prerelease: boolean;
  draft: boolean;
}

export interface IndexedRelease {
  /** The tag without its leading "v". */
  version: string;
  published_at: string;
  prerelease: boolean;
}

export interface ReleaseIndex {
  generated_at: string;
  /** Oldest version first. */
  releases: IndexedRelease[];
}

/** A tag naming a version: "v" then digits and dots, with an optional prerelease suffix. */
const VERSION_TAG = /^v(\d+\.\d+\.\d+(?:-[0-9A-Za-z.]+)?)$/;

export function buildReleaseIndex(list: GithubRelease[], now: Date): ReleaseIndex {
  const releases: IndexedRelease[] = [];
  for (const r of list) {
    const m = VERSION_TAG.exec(r.tag_name ?? "");
    if (!m || r.draft || !r.published_at) continue;
    releases.push({ version: m[1], published_at: r.published_at, prerelease: !!r.prerelease });
  }
  releases.sort((a, b) => compareVersions(a.version, b.version));
  return { generated_at: now.toISOString(), releases };
}

export async function loadReleaseIndex(store: ObjectStore): Promise<ReleaseIndex | null> {
  const raw = await store.get(RELEASE_INDEX_KEY);
  if (raw === null) return null;
  try {
    const parsed = JSON.parse(raw) as ReleaseIndex;
    return Array.isArray(parsed?.releases) ? parsed : null;
  } catch (err) {
    console.warn(`[releases] ${new Date().toISOString()} unparsable ${RELEASE_INDEX_KEY}: ${err}`);
    return null;
  }
}

/**
 * Replaces the stored index with what `list` returns. A failed listing rejects, and an empty or
 * null one changes nothing: a GitHub hiccup never empties the index everything else reads.
 */
export async function refreshReleaseIndex(
  store: ObjectStore,
  list: () => Promise<GithubRelease[] | null>,
  now: Date,
): Promise<ReleaseIndex | null> {
  const fresh = await list();
  if (!fresh) return loadReleaseIndex(store);
  const index = buildReleaseIndex(fresh, now);
  if (index.releases.length === 0) return loadReleaseIndex(store);
  await store.put(RELEASE_INDEX_KEY, JSON.stringify(index));
  return index;
}

/** The newest stable release older than `version`, the baseline a new release is compared with. */
export function priorStable(index: ReleaseIndex, version: string): IndexedRelease | null {
  const older = index.releases.filter((r) => !r.prerelease && compareVersions(r.version, version) < 0);
  return older.length ? older.reduce((a, b) => (compareVersions(a.version, b.version) >= 0 ? a : b)) : null;
}

/** Every indexed version, or null without an index (then every version counts as known). */
export function knownVersions(index: ReleaseIndex | null): Set<string> | null {
  return index ? new Set(index.releases.map((r) => r.version)) : null;
}

/** The longest an index may go unrefreshed and still name the released versions; the 02:10 cron refreshes it daily. */
export const RELEASE_INDEX_MAX_AGE_MS = 24 * 60 * 60 * 1000;

/**
 * The released versions, as the repo's release tags (`fallback`) name them. The index stands in
 * for the tags when it is at most RELEASE_INDEX_MAX_AGE_MS old and lists every version in `seen`,
 * the versions the run's data names: each version it lists has a tag, so for those versions the
 * two agree. A version tagged since the 02:10 refresh, or tagged with no published release, is
 * missing from the index and sends the run to the tags. Reading the index costs one R2 call; the
 * fallback costs a GitHub App token and a GitHub request.
 */
export function indexedReleasedVersions(
  load: () => Promise<ReleaseIndex | null>,
  fallback: () => Promise<ReadonlySet<string> | null>,
  now: Date,
): (seen: readonly string[]) => Promise<ReadonlySet<string> | null> {
  return async (seen) => {
    const index = await load();
    const fresh = index !== null && now.getTime() - Date.parse(index.generated_at) <= RELEASE_INDEX_MAX_AGE_MS;
    const known = fresh ? knownVersions(index) : null;
    return known && seen.every((v) => known.has(v)) ? known : fallback();
  };
}
