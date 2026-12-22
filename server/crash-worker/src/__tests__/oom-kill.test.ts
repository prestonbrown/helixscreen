// SPDX-License-Identifier: GPL-3.0-or-later
// Tests for how the worker files a SIGKILL the kernel OOM killer sent.
//
// The watchdog records the kill's cause and, when it can read the kernel log,
// the task whose allocation invoked the OOM killer. Such a kill is the
// machine running out of memory, not a HelixScreen crash: it is titled as an
// OOM kill and every occurrence on a platform shares one issue, across versions.

import { describe, it, expect } from "vitest";
import { crashFingerprint } from "../github-app";
import { crashIssueTitle, formatIssueBody } from "../index";
import { oomKill, appShareOfMemory } from "../oom-kill";
import type { CrashReport } from "../symbol-resolver";

const U1_KILL: CrashReport = {
  signal: 9,
  signal_name: "SIGKILL",
  app_version: "1.2.0-alpha.6",
  platform: "snapmaker-u1",
  kill_cause: "oom_kill_on_system",
  kill_oom_invoker: "kworker/0:1",
  kill_oom_function: "usbnet_deferred_kevent",
  kill_oom_order: 3,
  kill_peak_rss_kb: 48072,
  kill_mem_total_kb: 984740,
  kill_mem_available_kb: 127100,
};

describe("oomKill", () => {
  it("reads a kill the OOM killer sent", () => {
    expect(oomKill(U1_KILL)).toEqual({
      cause: "oom_kill_on_system",
      invoker: "kworker/0:1",
      fn: "usbnet_deferred_kevent",
      order: 3,
      peakRssKb: 48072,
      memTotalKb: 984740,
      memAvailableKb: 127100,
    });
  });

  it("is null for a SIGKILL nothing ties to the OOM killer", () => {
    expect(oomKill({ ...U1_KILL, kill_cause: "unknown" })).toBeNull();
    expect(oomKill({ ...U1_KILL, kill_cause: undefined })).toBeNull();
  });

  it("is null for a crash signal, whatever kill fields ride along", () => {
    expect(oomKill({ ...U1_KILL, signal: 11, signal_name: "SIGSEGV" })).toBeNull();
  });

  it("drops any field that is not the shape the device writes", () => {
    // These land in a public issue: [report field, its value, the parsed key].
    const rows: [string, unknown, string][] = [
      ["kill_oom_invoker", "x | [link](http://evil)\n", "invoker"],
      ["kill_oom_invoker", "http://ev.il/x", "invoker"],
      ["kill_oom_invoker", "a".repeat(33), "invoker"],
      ["kill_oom_function", "fn`code`", "fn"],
      ["kill_oom_order", 99, "order"],
      ["kill_peak_rss_kb", -5, "peakRssKb"],
      ["kill_mem_total_kb", "984740", "memTotalKb"],
      ["kill_mem_available_kb", 2 ** 60, "memAvailableKb"],
      ["kill_oom_constraint", "x | [link](http://evil)", "constraint"],
      ["kill_oom_memcg", "//evil.example/x", "memcg"],
      ["kill_oom_memcg", "/a b", "memcg"],
      ["kill_oom_memcg_limit_kb", -1, "memcgLimitKb"],
      ["kill_cgroup_mem_peak_kb", -3, "cgroupMemPeakKb"],
      ["kill_gpu_drivers", "v3d | [x](http://evil)", "gpuDrivers"],
      ["kill_mem_cma_free_kb", -1, "cmaFreeKb"],
      ["kill_gpu_mem_kb", 2 ** 60, "gpuMemKb"],
    ];
    for (const [field, value, key] of rows) {
      const k = oomKill({ ...U1_KILL, [field]: value }) as unknown as Record<string, unknown>;
      expect(k[key], `${field}=${value}`).toBeUndefined();
    }
    const slice = "/user.slice/user@1000.service";
    expect(oomKill({ ...U1_KILL, kill_oom_memcg: slice })?.memcg).toBe(slice);
  });
});

describe("filing an OOM kill", () => {
  it("titles the issue as an OOM kill on the platform", () => {
    expect(crashIssueTitle(U1_KILL)).toBe(
      "Killed by the kernel OOM killer (invoked by kworker/0:1 in usbnet_deferred_kevent, order 3) on snapmaker-u1"
    );
  });

  it("keys every OOM kill on a platform to one issue, across versions", () => {
    expect(crashFingerprint(U1_KILL)).toBe("OOM/snapmaker-u1/system");
    expect(crashFingerprint({ ...U1_KILL, app_version: "1.2.0-alpha.7", kill_oom_order: 0 })).toBe(
      "OOM/snapmaker-u1/system"
    );
    expect(crashFingerprint({ ...U1_KILL, platform: "pi" })).toBe("OOM/pi/system");
    expect(crashFingerprint({ ...U1_KILL, platform: "", app_platform: "Bad Key|x" })).toBe(
      "OOM/unknown/system"
    );
  });

  it("keeps one platform's key from being the start of another's", () => {
    // GitHub's phrase search splits at punctuation: "OOM x86" also opens
    // "OOM x86 desktop", so the key ends in a word no platform starts with.
    const x86 = crashFingerprint({ ...U1_KILL, platform: "x86" });
    const desktop = crashFingerprint({ ...U1_KILL, platform: "x86-desktop" });
    const words = (fp: string) => fp.split(/[^A-Za-z0-9]+/).join(" ");
    expect(words(desktop).startsWith(words(x86))).toBe(false);
  });

  it("files a large share of memory as the app's own, per version, and anything else as a bystander", () => {
    const hog = { ...U1_KILL, kill_peak_rss_kb: 400000 };
    expect(appShareOfMemory(oomKill(hog)!)).toBeCloseTo(0.406, 2);
    const rows: [string, CrashReport, string][] = [
      ["large share", hog, "OOM-app/snapmaker-u1/1.2.0-alpha.6"],
      ["large share, next version", { ...hog, app_version: "1.2.0-alpha.7" }, "OOM-app/snapmaker-u1/1.2.0-alpha.7"],
      ["small share", U1_KILL, "OOM/snapmaker-u1/system"],
      ["unknown share", { ...U1_KILL, kill_mem_total_kb: undefined }, "OOM/snapmaker-u1/system"],
    ];
    for (const [row, report, fp] of rows) expect(crashFingerprint(report), row).toBe(fp);
    expect(crashIssueTitle(hog)).toBe(
      "HelixScreen used 41% of memory: Killed by the kernel OOM killer (invoked by kworker/0:1 in usbnet_deferred_kevent, order 3) in v1.2.0-alpha.6 on snapmaker-u1"
    );
  });

});

describe("an OOM kill's CMA and GPU evidence", () => {
  const PI_KILL: CrashReport = {
    ...U1_KILL,
    platform: "pi",
    kill_oom_invoker: "kthreadd",
    kill_oom_function: "__alloc_frozen_pages_noprof",
    kill_oom_order: 0,
    kill_peak_rss_kb: 175008,
    kill_mem_total_kb: 747836,
    kill_mem_available_kb: 432700,
    kill_mem_free_kb: 401000,
    kill_mem_cma_total_kb: 262144,
    kill_mem_cma_free_kb: 250000,
    kill_mem_shmem_kb: 9000,
    kill_mem_anon_kb: 120000,
    kill_gpu_drivers: "v3d vc4",
    kill_gpu_mem_kb: 98304,
    kill_gpu_mem_peak_kb: 131072,
  };

  it("shows the GPU memory but leaves it out of the app's share", () => {
    expect(appShareOfMemory(oomKill(PI_KILL)!)).toBeCloseTo(175008 / 747836, 4);
    expect(crashFingerprint(PI_KILL)).toBe("OOM/pi/system");
  });

  it("puts the cause, share, cgroup, CMA and GPU in the summary table", () => {
    // A path GitHub would turn into a mention stays inside the code span.
    const report: CrashReport = {
      ...PI_KILL,
      kill_cause: "oom_kill_in_cgroup",
      kill_oom_constraint: "CONSTRAINT_MEMCG",
      kill_oom_memcg: "/@x",
      kill_oom_memcg_limit_kb: 65536,
      kill_cgroup_mem_peak_kb: 65532,
    };
    const md = formatIssueBody(report, "OOM/pi", null);
    for (const row of [
      "| **Cause** | Killed by the kernel OOM killer (invoked by kthreadd in __alloc_frozen_pages_noprof, order 0) |",
      "| **Peak RSS** | 175008 kB of 747836 kB (23.4%) |",
      "| **Available after the kill** | 432700 kB |",
      "| **OOM scope** | memory cgroup `/@x`, limit 65536 kB; the app's cgroup peaked at 65532 kB |",
      "| **CMA free after the kill** | 250000 kB of 262144 kB |",
      "| **Memory after the kill** | free 401000 kB, shmem 9000 kB, anon 120000 kB |",
      "| **GPU (v3d vc4)** | 98304 kB at the last sample, peak 131072 kB |",
    ])
      expect(md, row).toContain(row);
    const whole = { ...U1_KILL, kill_oom_constraint: "CONSTRAINT_NONE" };
    expect(formatIssueBody(whole, "x", null)).toContain("| **OOM scope** | the whole machine |");
    expect(formatIssueBody(U1_KILL, "x", null)).not.toContain("**OOM scope**");
  });
});
