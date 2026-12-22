// SPDX-License-Identifier: GPL-3.0-or-later
import { describe, expect, it } from "vitest";
import {
  RELEASE_INDEX_KEY,
  buildReleaseIndex,
  RELEASE_INDEX_MAX_AGE_MS,
  indexedReleasedVersions,
  loadReleaseIndex,
  priorStable,
  refreshReleaseIndex,
  type GithubRelease,
  type ReleaseIndex,
} from "../release_index";
import type { ObjectStore } from "../loop/types";

const memStore = (init: Record<string, string> = {}): ObjectStore & { data: Record<string, string> } => {
  const data = { ...init };
  return {
    data,
    async get(k) { return data[k] ?? null; },
    async put(k, v) { data[k] = v; },
    async list(p) { return Object.keys(data).filter((k) => k.startsWith(p)); },
  };
};

const gh = (tag: string, published_at: string | null, prerelease = false, draft = false): GithubRelease =>
  ({ tag_name: tag, published_at, prerelease, draft });

const NOW = new Date("2026-12-08T02:10:00Z");

describe("buildReleaseIndex", () => {
  it("keeps published releases by version, oldest first, and drops drafts and non-version tags", () => {
    const idx = buildReleaseIndex(
      [
        gh("v1.1.2", "2026-12-04T18:00:00Z"),
        gh("v1.2.0-beta.3", "2026-12-06T10:00:00Z", true),
        gh("v1.1.3", "2026-12-07T00:00:00Z", false, true),
        gh("v1.1.4", null),
        gh("nightly", "2026-12-07T00:00:00Z"),
        gh("v1.1.1", "2026-11-28T18:00:00Z"),
      ],
      NOW,
    );
    expect(idx.generated_at).toBe(NOW.toISOString());
    expect(idx.releases).toEqual([
      { version: "1.1.1", published_at: "2026-11-28T18:00:00Z", prerelease: false },
      { version: "1.1.2", published_at: "2026-12-04T18:00:00Z", prerelease: false },
      { version: "1.2.0-beta.3", published_at: "2026-12-06T10:00:00Z", prerelease: true },
    ]);
  });
});

const INDEX: ReleaseIndex = {
  generated_at: NOW.toISOString(),
  releases: [
    { version: "1.1.0", published_at: "2026-11-20T00:00:00Z", prerelease: false },
    { version: "1.1.1", published_at: "2026-11-28T00:00:00Z", prerelease: false },
    { version: "1.2.0-beta.3", published_at: "2026-12-01T00:00:00Z", prerelease: true },
    { version: "1.1.2", published_at: "2026-12-04T00:00:00Z", prerelease: false },
  ],
};

describe("priorStable", () => {
  it("is the newest stable release older than the version", () => {
    expect(priorStable(INDEX, "1.1.2")?.version).toBe("1.1.1");
    expect(priorStable(INDEX, "1.2.0-beta.3")?.version).toBe("1.1.2");
    // A beta older than the version is never the baseline.
    expect(priorStable(INDEX, "1.2.0")?.version).toBe("1.1.2");
    expect(priorStable(INDEX, "1.1.0")).toBeNull();
  });
});

describe("indexedReleasedVersions", () => {
  const TAGS = new Set(["1.0.9", "1.1.0"]);
  const read = async (index: ReleaseIndex | null, seen: readonly string[] = ["1.1.0", "1.1.2"]) => {
    let tagReads = 0;
    const versions = await indexedReleasedVersions(async () => index, async () => (tagReads++, TAGS), NOW)(seen);
    return { versions: versions ? [...versions].sort() : null, tagReads };
  };
  const aged = (ms: number): ReleaseIndex => ({ ...INDEX, generated_at: new Date(NOW.getTime() - ms).toISOString() });

  it("names the indexed versions, asking GitHub only when the index cannot answer", async () => {
    const indexed = { versions: ["1.1.0", "1.1.1", "1.1.2", "1.2.0-beta.3"], tagReads: 0 };
    const tags = { versions: ["1.0.9", "1.1.0"], tagReads: 1 };
    const table: [string, ReleaseIndex | null, string[] | undefined, typeof indexed][] = [
      ["under a day old", aged(RELEASE_INDEX_MAX_AGE_MS), undefined, indexed],
      ["lacks a version tagged since the refresh", aged(60_000), ["1.1.0", "1.1.3"], tags],
      ["no index", null, undefined, tags],
      ["over a day old", aged(RELEASE_INDEX_MAX_AGE_MS + 60_000), undefined, tags],
    ];
    for (const [name, index, seen, want] of table) expect(await read(index, seen), name).toEqual(want);
  });
});

describe("refreshReleaseIndex", () => {
  it("stores the fresh index", async () => {
    const store = memStore();
    await refreshReleaseIndex(store, async () => [gh("v1.1.2", "2026-12-04T18:00:00Z")], NOW);
    expect((await loadReleaseIndex(store))?.releases.map((r) => r.version)).toEqual(["1.1.2"]);
  });

  it("keeps the stored index when GitHub fails or lists nothing", async () => {
    const store = memStore({ [RELEASE_INDEX_KEY]: JSON.stringify(INDEX) });
    await expect(refreshReleaseIndex(store, async () => { throw new Error("503"); }, NOW)).rejects.toThrow("503");
    await refreshReleaseIndex(store, async () => null, NOW);
    await refreshReleaseIndex(store, async () => [], NOW);
    expect(await loadReleaseIndex(store)).toEqual(INDEX);
  });

  it("reads an unparsable or missing index as none", async () => {
    expect(await loadReleaseIndex(memStore({ [RELEASE_INDEX_KEY]: "{" }))).toBeNull();
    expect(await loadReleaseIndex(memStore())).toBeNull();
  });
});
