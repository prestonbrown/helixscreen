// SPDX-License-Identifier: GPL-3.0-or-later
// Frozen release comparisons in R2: a release against the stable before it at a fixed age, written
// once by the release run and never rewritten, so the release email and the dashboard read the
// same numbers after Analytics Engine has dropped the rows. Types and keys only: the dashboard
// imports this.

import type { ReleaseComparison } from "./release_sample";

/** The ages a release is frozen at, in whole days since it went out. */
export const SNAPSHOT_AGES = [1, 3, 7, 14] as const;
export type SnapshotAge = (typeof SNAPSHOT_AGES)[number];

export interface ReleaseSnapshot extends ReleaseComparison {
  generated_at: string;
}

export const RELEASE_SNAPSHOT_PREFIX = "releases/";

export const snapshotKey = (version: string, age: number): string => `${RELEASE_SNAPSHOT_PREFIX}${version}/age-${age}d.json`;
