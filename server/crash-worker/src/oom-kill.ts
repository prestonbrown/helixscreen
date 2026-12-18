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
  /** "CONSTRAINT_MEMCG" for a memory cgroup's limit, "CONSTRAINT_NONE" for the machine. */
  constraint?: string;
  /** The memory cgroup whose limit was hit, and that limit. */
  memcg?: string;
  memcgLimitKb?: number;
  /** memory.peak of the app's own cgroup when the watchdog reaped it. */
  cgroupMemPeakKb?: number;
  peakRssKb?: number;
  memTotalKb?: number;
  memAvailableKb?: number;
  memFreeKb?: number;
  cmaTotalKb?: number;
  cmaFreeKb?: number;
  shmemKb?: number;
  anonKb?: number;
  gpuDrivers?: string;
  gpuMemKb?: number;
  gpuMemPeakKb?: number;
}

const OOM_CAUSES = new Set(["oom_kill_on_system", "oom_kill_in_cgroup"]);

/** A task name as the kernel prints it, cut to the record's charset (kOomInvokerMaxChars). */
const INVOKER_SHAPE = /^[A-Za-z0-9_./:+ -]{1,32}$/;
/** A kernel symbol (kOomFunctionMaxChars). */
const FUNCTION_SHAPE = /^[A-Za-z0-9_.]{1,64}$/;
/** DRM driver names, space-separated (the record's charset, kOomFunctionMaxChars). */
const DRIVERS_SHAPE = /^[A-Za-z0-9_-]+( [A-Za-z0-9_-]+)*$/;
/** The oom-kill: line's constraint (kOomInvokerMaxChars). */
const CONSTRAINT_SHAPE = /^CONSTRAINT_[A-Z_]{1,21}$/;
/** A cgroup path in the record's charset (kOomMemcgMaxChars, memcg_token). */
const MEMCG_SHAPE = /^\/[A-Za-z0-9_.:@+\/-]{0,127}$/;
/** Allocation orders the watchdog records (kOomMaxOrder). */
const MAX_ORDER = 20;
/** Larger than any printer's memory in kB; bounds a hostile number. */
const MAX_KB = 2 ** 40;

function shaped(value: unknown, shape: RegExp): string | undefined {
  return typeof value === "string" && shape.test(value) ? value : undefined;
}

/** A cgroup path GitHub would not turn into a link. */
function memcgPath(value: unknown): string | undefined {
  const path = shaped(value, MEMCG_SHAPE);
  return path && !path.includes("//") ? path : undefined;
}

/** A task name GitHub would not turn into a link. */
function invokerName(value: unknown): string | undefined {
  const name = shaped(value, INVOKER_SHAPE);
  return name && !name.includes("//") ? name : undefined;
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
    ["invoker", invokerName(report.kill_oom_invoker)],
    ["fn", shaped(report.kill_oom_function, FUNCTION_SHAPE)],
    ["order", boundedInt(report.kill_oom_order, MAX_ORDER)],
    ["constraint", shaped(report.kill_oom_constraint, CONSTRAINT_SHAPE)],
    ["memcg", memcgPath(report.kill_oom_memcg)],
    ["memcgLimitKb", boundedInt(report.kill_oom_memcg_limit_kb, MAX_KB)],
    ["cgroupMemPeakKb", boundedInt(report.kill_cgroup_mem_peak_kb, MAX_KB)],
    ["peakRssKb", boundedInt(report.kill_peak_rss_kb, MAX_KB)],
    ["memTotalKb", boundedInt(report.kill_mem_total_kb, MAX_KB)],
    ["memAvailableKb", boundedInt(report.kill_mem_available_kb, MAX_KB)],
    ["memFreeKb", boundedInt(report.kill_mem_free_kb, MAX_KB)],
    ["cmaTotalKb", boundedInt(report.kill_mem_cma_total_kb, MAX_KB)],
    ["cmaFreeKb", boundedInt(report.kill_mem_cma_free_kb, MAX_KB)],
    ["shmemKb", boundedInt(report.kill_mem_shmem_kb, MAX_KB)],
    ["anonKb", boundedInt(report.kill_mem_anon_kb, MAX_KB)],
    [
      "gpuDrivers",
      typeof report.kill_gpu_drivers === "string" && report.kill_gpu_drivers.length <= 64
        ? shaped(report.kill_gpu_drivers, DRIVERS_SHAPE)
        : undefined,
    ],
    ["gpuMemKb", boundedInt(report.kill_gpu_mem_kb, MAX_KB)],
    ["gpuMemPeakKb", boundedInt(report.kill_gpu_mem_peak_kb, MAX_KB)],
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

/**
 * What bounded the OOM: "memory cgroup `<path>`, limit N kB", "the whole machine",
 * or another kernel constraint, then "; the app's cgroup peaked at N kB" when its
 * memory.peak was read; undefined when the kernel's report was not read.
 * CrashReporter::oom_scope_summary() on the device words it the same way.
 */
export function oomScopeSummary(kill: OomKill): string | undefined {
  if (!kill.constraint) return undefined;
  let out: string;
  if (kill.constraint === "CONSTRAINT_NONE") {
    out = "the whole machine";
  } else if (kill.constraint !== "CONSTRAINT_MEMCG") {
    out = kill.constraint;
  } else {
    // A code span: GitHub neither links nor mentions inside one, and MEMCG_SHAPE
    // has no backtick to close it.
    out = kill.memcg ? `memory cgroup \`${kill.memcg}\`` : "a memory cgroup";
    if (kill.memcgLimitKb !== undefined) out += `, limit ${kill.memcgLimitKb} kB`;
  }
  if (kill.cgroupMemPeakKb !== undefined) {
    out += `; the app's cgroup peaked at ${kill.cgroupMemPeakKb} kB`;
  }
  return out;
}

/** A platform key's shape (UpdateChecker::get_platform_key()). */
const PLATFORM_SHAPE = /^[a-z0-9-]{1,24}$/;

/** The platform an OOM kill is filed under: its key, or "unknown". */
export function oomPlatform(report: CrashReport): string {
  return shaped(report.platform || report.app_platform, PLATFORM_SHAPE) ?? "unknown";
}

/**
 * Share of memory at or above which an OOM kill is helix-screen's own doing: the
 * app was the hog, not a bystander. On the U1 a bystander kill took a 48 MB app
 * on a 961 MB board (5%).
 */
export const APP_OOM_SHARE = 0.3;

/**
 * The app's peak RSS as a share of MemTotal; undefined when either is unknown.
 * The GPU memory the record carries is shown, not counted: a scanout buffer shared
 * between the display and render drivers can appear in both drivers' fdinfo.
 */
export function appShareOfMemory(kill: OomKill): number | undefined {
  if (kill.peakRssKb === undefined || !kill.memTotalKb) return undefined;
  return kill.peakRssKb / kill.memTotalKb;
}

/** Whether the app itself held enough memory to be the cause of its OOM kill. */
export function isAppOom(kill: OomKill): boolean {
  return (appShareOfMemory(kill) ?? 0) >= APP_OOM_SHARE;
}

/**
 * The dedup fingerprint. A bystander kill is the machine's problem: one issue per
 * platform, whatever the version or invoker. A kill where the app held a large
 * share of memory is a defect of that version and keys per version, so a leak
 * gets an issue of its own. Each key ends in a word no platform key starts with,
 * because GitHub's phrase search splits at punctuation and "OOM x86" would also
 * match the start of "OOM x86 desktop".
 */
export function oomFingerprint(report: CrashReport, kill: OomKill): string {
  const platform = oomPlatform(report);
  // app_version passed isVersionShapeValid() before any issue work starts.
  return isAppOom(kill)
    ? `OOM-app/${platform}/${report.app_version}`
    : `OOM/${platform}/system`;
}
