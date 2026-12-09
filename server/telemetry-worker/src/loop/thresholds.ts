// SPDX-License-Identifier: GPL-3.0-or-later
// Every number the feedback loop decides on. Nothing else in the loop hard-codes one.

/** Distinct devices a crash cluster needs before it raises an alert. */
export const CLUSTER_ALERT_DEVICES = 3
/** Distinct devices a crash cluster needs before it files an issue. */
export const CLUSTER_ISSUE_DEVICES = 3
/** Distinct devices an error code needs before it files an issue. */
export const ERROR_ISSUE_DEVICES = 5
/** Distinct devices failing the same update step before an issue is filed. */
export const UPDATE_FAILURE_ISSUE_DEVICES = 3
/** Devices reporting an unknown printer before a printer-DB candidate issue is filed. */
export const PRINTER_ISSUE_DEVICES = 5
/** New issues a single run may file; the rest wait for the next run. */
export const NEW_ISSUES_PER_RUN = 5
/**
 * GitHub writes (creates, comments, reopens, labels) one issue sync may make; the rest are
 * held for the next week. With its lookups this keeps the sync invocation inside
 * SUBREQUESTS_PER_INVOCATION.
 */
export const ISSUE_WRITES_PER_RUN = 10
/**
 * Fetch subrequests one Worker invocation may send on the Workers Free plan (Analytics
 * Engine SQL, GitHub and Resend each count). R2 binding calls fall under the separate
 * "subrequests to internal services" limit of 1,000
 * (https://developers.cloudflare.com/workers/platform/limits/#subrequests). Past it every
 * fetch throws "Too many subrequests".
 */
export const SUBREQUESTS_PER_INVOCATION = 50
/** Calls to Cloudflare services (R2 get, put, list, delete) one invocation may make on the Workers Free plan. */
export const INTERNAL_SUBREQUESTS_PER_INVOCATION = 1000
/** Days before the same alert may be emailed again. */
export const ALERT_REPEAT_DAYS = 30

/** Days the weekly usage digest covers, compared with the same length before. */
export const USAGE_DIGEST_DAYS = 7

/**
 * Subrequests the Monday weekly run may send when the daily run stored its reads that day,
 * leaving room under SUBREQUESTS_PER_INVOCATION for the signals still to come.
 */
export const WEEKLY_SUBREQUEST_CEILING = 35

/**
 * Subrequests the weekly run may send when it reads everything itself, the daily run having
 * stored nothing that day. Two under SUBREQUESTS_PER_INVOCATION, for a Health payload with
 * more queries than the budget test's.
 */
export const WEEKLY_FALLBACK_SUBREQUEST_CEILING = 48
/** A main_loop_hang with less host memory than this (MB available) is the host running out, not the app blocking. */
export const HANG_HOST_MEMORY_LOW_MB = 64
/**
 * Seconds of stall past which the whole app was paused, not its main loop. The detector samples
 * every 5 s and reports as a stall crosses 60 s, so a report of a longer stall than this means
 * the monitor thread itself stopped running.
 */
export const HANG_SUSPENDED_STALL_SEC = 70
/**
 * The first release whose Android build does not report a stall while the app is in the
 * background. Android parks the event loop of a backgrounded app, so a hang report of an
 * earlier build is that parked loop; from this release on, an Android report is a foreground
 * hang like any other platform's.
 */
export const HANG_ANDROID_SUSPENDED_BELOW_VERSION = '1.2.0-alpha.2'
/**
 * Seconds of device uptime before a hang that a memory snapshot may sit and still describe
 * the host at the hang; snapshots are taken hourly.
 */
export const HANG_SNAPSHOT_WINDOW_SEC = 3600
/**
 * Seconds between the Analytics Engine write times of events from one upload. A device
 * uploads about once a day, so a hang and that day's snapshots share a write time, and
 * only the uptime each carries says which snapshot came first.
 */
export const HANG_UPLOAD_BATCH_SEC = 10
/**
 * Seconds of device uptime before a hang within which a memory warning describes the host at
 * the hang. A client reports pressure as its level rises or its RSS grows, not on a timer, so
 * a warning older than this may describe a state the host has left.
 */
export const HANG_WARNING_WINDOW_SEC = 900
/**
 * The share of the host's memory that the app's own resident set must exceed, in the memory
 * warning beside a hang, for a hang in low memory to be the app's doing rather than the host's:
 * low free memory does not say who used it. The share is read rather than the monitor's own rss
 * or growth reason, which a small board's monitor raises at the app's normal size, about a
 * sixth of an AD5M's host.
 */
export const HANG_APP_RSS_SHARE = 0.4
/** The share of a week's hangs that must be classifiable before the week is compared to the next. */
export const HANG_MIN_CLASSIFIED_SHARE = 0.5

// ---------- Comparing one release with another (release_verdict.ts) ----------

/** Devices each release needs before a device-based rate is compared; under it the new release is too early to call. */
export const RELEASE_COMPARE_MIN_DEVICES = 20
/**
 * Events (crashing devices, crashes, hangs, failures) the worse release needs before a
 * difference counts: fewer is one unlucky user, not a trend.
 */
export const RELEASE_COMPARE_MIN_EVENTS = 3
/**
 * One-sided p a difference must fall under. The tests are exact and discrete, so the real
 * false-alarm rate sits below it; 0.02 still flags 3 -> 12 crashing devices of 200.
 */
export const RELEASE_COMPARE_ALPHA = 0.02
/** Smallest crash-free drop, as a fraction, that counts however many devices report. */
export const RELEASE_COMPARE_CRASH_FREE_DROP = 0.01
/** Self-update attempts each release needs before failure rates are compared. */
export const RELEASE_COMPARE_MIN_UPDATES = 20
/** Smallest update-failure rise, as a fraction, that counts. */
export const RELEASE_COMPARE_UPDATE_FAILURE_RISE = 0.05
/** Finished prints each release needs before success rates are compared. */
export const RELEASE_COMPARE_MIN_PRINTS = 50
/** Smallest print-success drop, as a fraction, that counts. */
export const RELEASE_COMPARE_PRINT_SUCCESS_DROP = 0.03
/** Relative p95 frame-time change that counts; frame and RSS arrive as averages, so there is no test. */
export const RELEASE_COMPARE_FRAME_CHANGE = 0.2
/** Relative p95 RSS change that counts. */
export const RELEASE_COMPARE_RSS_CHANGE = 0.15

// ---------- The release run (loop/release_run.ts) ----------

/**
 * Release comparisons one release run may compute, six Analytics Engine queries each; the rest
 * wait for the next day. Keeps the run inside SUBREQUESTS_PER_INVOCATION with its two emails.
 */
export const RELEASE_RUN_MAX_COMPARISONS = 6
/**
 * Days past its age a release email is still sent. A failed send retries within it; a release
 * the run first sees later than this (a fresh deployment, a back-dated release) gets no email.
 */
export const RELEASE_MAIL_GRACE_DAYS = 2
