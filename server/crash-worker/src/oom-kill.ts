// SPDX-License-Identifier: GPL-3.0-or-later
//
// A SIGKILL the kernel OOM killer sent, as the device's watchdog recorded it.
//
// That is the machine running out of memory (or out of large enough free
// blocks), not a HelixScreen crash: the launcher gives helix-screen an
// oom_score_adj that makes it the killer's first choice on a printer that also
// runs Klipper. Everything here comes from the device, so each field is
// checked against the shape the watchdog writes (src/diagnostics/crash_record.cpp)
// and dropped when it does not fit.

import type { CrashReport } from "./symbol-resolver";

/** The OOM kill's details that passed validation. */
export interface OomKill {
  cause: string;
  invoker?: string;
  fn?: string;
  order?: number;
  peakRssKb?: number;
  memTotalKb?: number;
  memAvailableKb?: number;
}

const OOM_CAUSES = new Set(["oom_kill_on_system", "oom_kill_in_cgroup"]);

/** A task name as the kernel prints it, cut to the record's charset (kOomInvokerMaxChars). */
const INVOKER_SHAPE = /^[A-Za-z0-9_./:+ -]{1,32}$/;
/** A kernel symbol (kOomFunctionMaxChars). */
const FUNCTION_SHAPE = /^[A-Za-z0-9_.]{1,64}$/;
/** Allocation orders the watchdog records (kOomMaxOrder). */
const MAX_ORDER = 20;
/** Larger than any printer's memory in kB; bounds a hostile number. */
const MAX_KB = 2 ** 40;

function shaped(value: unknown, shape: RegExp): string | undefined {
  return typeof value === "string" && shape.test(value) ? value : undefined;
}

function boundedInt(value: unknown, max: number): number | undefined {
  return typeof value === "number" && Number.isSafeInteger(value) && value >= 0 && value <= max
    ? value
    : undefined;
}

/** The report's OOM kill, or null when the OOM killer did not send its SIGKILL. */
export function oomKill(report: CrashReport): OomKill | null {
  if (report.signal !== 9 || typeof report.kill_cause !== "string") return null;
  if (!OOM_CAUSES.has(report.kill_cause)) return null;
  const kill: OomKill = { cause: report.kill_cause };
  const fields: Array<[keyof OomKill, unknown]> = [
    ["invoker", shaped(report.kill_oom_invoker, INVOKER_SHAPE)],
    ["fn", shaped(report.kill_oom_function, FUNCTION_SHAPE)],
    ["order", boundedInt(report.kill_oom_order, MAX_ORDER)],
    ["peakRssKb", boundedInt(report.kill_peak_rss_kb, MAX_KB)],
    ["memTotalKb", boundedInt(report.kill_mem_total_kb, MAX_KB)],
    ["memAvailableKb", boundedInt(report.kill_mem_available_kb, MAX_KB)],
  ];
  for (const [key, value] of fields) {
    if (value !== undefined) (kill as unknown as Record<string, unknown>)[key] = value;
  }
  return kill;
}

/**
 * "Killed by the kernel OOM killer (invoked by <task> in <function>, order N)",
 * with whichever details are known. CrashReporter::oom_kill_summary() on the
 * device words its fallback issue the same way.
 */
export function oomKillSummary(kill: OomKill): string {
  let detail = "";
  if (kill.invoker) {
    detail = `invoked by ${kill.invoker}`;
    if (kill.fn) detail += ` in ${kill.fn}`;
  }
  if (kill.order !== undefined) {
    detail += detail ? `, order ${kill.order}` : `order ${kill.order}`;
  }
  return detail ? `Killed by the kernel OOM killer (${detail})` : "Killed by the kernel OOM killer";
}

/** A platform key's shape (UpdateChecker::get_platform_key()). */
const PLATFORM_SHAPE = /^[a-z0-9-]{1,24}$/;

/** The platform an OOM kill is filed under: its key, or "unknown". */
export function oomPlatform(report: CrashReport): string {
  return shaped(report.platform || report.app_platform, PLATFORM_SHAPE) ?? "unknown";
}

/** The dedup fingerprint: one issue per platform, whatever the version or invoker. */
export function oomFingerprint(report: CrashReport): string {
  return `OOM/${oomPlatform(report)}`;
}
