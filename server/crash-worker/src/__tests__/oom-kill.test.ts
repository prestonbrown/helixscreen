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
import { oomKill, oomKillSummary, appShareOfMemory } from "../oom-kill";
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

  it("drops a detail that is not the shape the device writes", () => {
    const k = oomKill({
      ...U1_KILL,
      kill_oom_invoker: "x | [link](http://evil)\n",
      kill_oom_function: "fn`code`",
      kill_oom_order: 99,
      kill_peak_rss_kb: -5,
      kill_mem_total_kb: "984740" as unknown as number,
      kill_mem_available_kb: 2 ** 60,
    });
    expect(k).toEqual({ cause: "oom_kill_on_system" });
  });

  it("drops a URL-shaped task name", () => {
    expect(oomKill({ ...U1_KILL, kill_oom_invoker: "http://ev.il/x" })?.invoker).toBeUndefined();
  });

  it("drops an overlong task name", () => {
    expect(oomKill({ ...U1_KILL, kill_oom_invoker: "a".repeat(33) })?.invoker).toBeUndefined();
  });
});

describe("oomKillSummary", () => {
  it("names the invoker, its function and the order", () => {
    expect(oomKillSummary(oomKill(U1_KILL)!)).toBe(
      "Killed by the kernel OOM killer (invoked by kworker/0:1 in usbnet_deferred_kevent, order 3)"
    );
  });
  it("says what it knows and nothing more", () => {
    expect(oomKillSummary({ cause: "oom_kill_on_system", order: 0 })).toBe(
      "Killed by the kernel OOM killer (order 0)"
    );
    expect(oomKillSummary({ cause: "oom_kill_in_cgroup" })).toBe(
      "Killed by the kernel OOM killer"
    );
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

  it("files a kill where helix-screen held a large share of memory as the app's own, per version", () => {
    const hog = { ...U1_KILL, kill_peak_rss_kb: 400000 };
    expect(appShareOfMemory(oomKill(hog)!)).toBeCloseTo(0.406, 2);
    expect(crashFingerprint(hog)).toBe("OOM-app/snapmaker-u1/1.2.0-alpha.6");
    expect(crashFingerprint({ ...hog, app_version: "1.2.0-alpha.7" })).toBe(
      "OOM-app/snapmaker-u1/1.2.0-alpha.7"
    );
    expect(crashIssueTitle(hog)).toBe(
      "HelixScreen used 41% of memory: Killed by the kernel OOM killer (invoked by kworker/0:1 in usbnet_deferred_kevent, order 3) in v1.2.0-alpha.6 on snapmaker-u1"
    );
  });

  it("calls a share it cannot compute a bystander's", () => {
    expect(crashFingerprint({ ...U1_KILL, kill_mem_total_kb: undefined })).toBe(
      "OOM/snapmaker-u1/system"
    );
  });

  it("keeps the crash fingerprint for a SIGKILL that is not an OOM kill", () => {
    expect(crashFingerprint({ ...U1_KILL, kill_cause: "unknown" })).toBe(
      "SIGKILL/1.2.0-alpha.6/no-bt"
    );
  });

  it("puts the cause and the app's share of memory in the summary table", () => {
    const md = formatIssueBody(U1_KILL, "OOM/snapmaker-u1", null);
    expect(md).toContain(
      "| **Cause** | Killed by the kernel OOM killer (invoked by kworker/0:1 in usbnet_deferred_kevent, order 3) |"
    );
    expect(md).toContain("| **Peak RSS** | 48072 kB of 984740 kB (4.9%) |");
    expect(md).toContain("| **Available after the kill** | 127100 kB |");
  });

  it("leaves a crash's summary table without OOM rows", () => {
    const md = formatIssueBody(
      { signal: 11, signal_name: "SIGSEGV", app_version: "1.2.0" },
      "x",
      null
    );
    expect(md).not.toContain("**Cause**");
  });
});
