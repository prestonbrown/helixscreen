// SPDX-License-Identifier: GPL-3.0-or-later
// Exact small-sample tests for comparing two releases. Pure, no Worker runtime types, so the
// dashboard imports it too. Counts are device or event counts, never sample-weighted floats
// rounded away: callers pass whole numbers.

/** ln(n!) for every n up to the largest the caller needs, grown on demand. */
const logFact: number[] = [0];

function lnFactorial(n: number): number {
  for (let i = logFact.length; i <= n; i++) logFact.push(logFact[i - 1] + Math.log(i));
  return logFact[n];
}

const lnChoose = (n: number, k: number): number => lnFactorial(n) - lnFactorial(k) - lnFactorial(n - k);

const whole = (x: number): number => Math.max(0, Math.round(x));

/**
 * One-sided Fisher exact test: the probability, with both groups' margins fixed, of a first
 * group with `k1` or more events out of `n1` when the event is no more likely there than in the
 * second group (`k2` of `n2`). Small means the first group's share is higher.
 */
export function fisherGreater(k1: number, n1: number, k2: number, n2: number): number {
  [k1, n1, k2, n2] = [whole(k1), whole(n1), whole(k2), whole(n2)];
  if (n1 === 0 || n2 === 0) return 1;
  const total = k1 + k2;
  if (total === 0) return 1;
  const lnDenom = lnChoose(n1 + n2, total);
  let p = 0;
  for (let x = k1; x <= Math.min(n1, total); x++) {
    if (total - x > n2) continue;
    p += Math.exp(lnChoose(n1, x) + lnChoose(n2, total - x) - lnDenom);
  }
  return Math.min(1, p);
}

/**
 * One-sided test of two Poisson rates (events over exposure, e.g. crashes over sessions): given
 * the events seen in both, the binomial probability of `k1` or more falling in the first when
 * both rates are equal. Small means the first rate is higher.
 */
export function rateRatioGreater(k1: number, exposure1: number, k2: number, exposure2: number): number {
  [k1, k2] = [whole(k1), whole(k2)];
  const n = k1 + k2;
  if (n === 0 || exposure1 <= 0 || exposure2 <= 0) return 1;
  const share = exposure1 / (exposure1 + exposure2);
  const lnP = Math.log(share);
  const lnQ = Math.log(1 - share);
  let p = 0;
  for (let x = k1; x <= n; x++) p += Math.exp(lnChoose(n, x) + x * lnP + (n - x) * lnQ);
  return Math.min(1, p);
}

/** z for a two-sided 95% interval. */
const Z95 = 1.959963984540054;

/** The Wilson score interval of `k` successes in `n`, as [low, high]; [0, 1] when n is 0. */
export function wilson(k: number, n: number, z = Z95): [number, number] {
  if (n <= 0) return [0, 1];
  const p = k / n;
  const z2 = z * z;
  const denom = 1 + z2 / n;
  const centre = (p + z2 / (2 * n)) / denom;
  const half = (z * Math.sqrt((p * (1 - p)) / n + z2 / (4 * n * n))) / denom;
  return [Math.max(0, centre - half), Math.min(1, centre + half)];
}
