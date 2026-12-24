// SPDX-License-Identifier: GPL-3.0-or-later
// Tests for the crash dedup fingerprint.
//
// One defect must file one issue across architectures, where the PC and the
// signal differ, so the fingerprint keys on the resolved symbol.

import { describe, it, expect, vi, afterEach } from "vitest";
import { crashFingerprint, findExistingIssue, normalizeSymbol } from "../github-app";
import { resolveBacktrace } from "../symbol-resolver";
import type { CrashReport, ResolvedBacktrace } from "../symbol-resolver";

/** A resolved backtrace with just the top frame filled in. */
function topFrame(symbol: string): ResolvedBacktrace {
  return {
    frames: [{ raw: "0x0", symbol }],
    autoDetectedBase: false,
    symbolFileFound: true,
  };
}

describe("normalizeSymbol", () => {
  it("reduces a frame to the bare function name", () => {
    const rows: [string | undefined, string][] = [
      // The +offset differs per architecture.
      ["delete_cb+0xc", "delete_cb"],
      ["delete_cb(_lv_event_t*)+0x18", "delete_cb"],
      ["helix::timing::get_ticks()+0x44", "helix::timing::get_ticks"],
      ["(anonymous namespace)::handler(int, siginfo_t*, void*)+0xfe0", "(anonymous namespace)::handler"],
      ["(anonymous namespace)", "(anonymous namespace)"],
      ["Foo::operator()(int)+0x4", "Foo::operator()"],
      // GCC clone suffixes, after the signature or on the bare name.
      ["delete_cb(_lv_event_t*) [clone .lto_priv.0]+0x18", "delete_cb"],
      ["lv_label_event.lto_priv.0+0x60", "lv_label_event"],
      ["obj_valid_child.isra.0+0xa4", "obj_valid_child"],
      ["do_thing.constprop.0.isra.1+0x10", "do_thing"],
      // No real symbol.
      ["<shared library>", ""],
      [undefined, ""],
      ["", ""],
      ["   ", ""],
    ];
    for (const [raw, name] of rows) expect(normalizeSymbol(raw), String(raw)).toBe(name);
  });
});

describe("crashFingerprint", () => {
  // The two halves of #1347: same defect, same build, two architectures.
  const ad5m: CrashReport = {
    signal: 11,
    signal_name: "SIGSEGV",
    app_version: "0.99.116",
    platform: "ad5m",
    backtrace: ["0x2a00c8"],
  };
  const ad5x: CrashReport = {
    signal: 10,
    signal_name: "SIGBUS",
    app_version: "0.99.116",
    platform: "ad5x",
    backtrace: ["0x55c279f0"],
  };

  it("gives another symbol or another version its own fingerprint", () => {
    const fp = crashFingerprint(ad5m, topFrame("lv_label_event+0x60"));
    expect(crashFingerprint(ad5m, topFrame("obj_delete_core+0x74"))).not.toBe(fp);
    const next: CrashReport = { ...ad5m, app_version: "0.99.117" };
    expect(crashFingerprint(next, topFrame("lv_label_event+0x60"))).not.toBe(fp);
  });

  it("keys on signal, version and PC when there is no usable top symbol", () => {
    const pc = "SIGBUS/0.99.116/0x55c279f0";
    const unresolved = { frames: [{ raw: "0x55c279f0" }], autoDetectedBase: false, symbolFileFound: true };
    const bare: CrashReport = { signal: 6, signal_name: "SIGABRT", app_version: "0.99.62" };
    const rows: [string, CrashReport, ResolvedBacktrace | null | undefined, string][] = [
      ["no symbol map", ad5x, null, pc],
      ["map not asked for", ad5x, undefined, pc],
      ["shared library", ad5x, topFrame("<shared library>"), pc],
      ["unresolved top frame", ad5x, unresolved, pc],
      ["no backtrace", bare, null, "SIGABRT/0.99.62/no-bt"],
    ];
    for (const [row, report, bt, want] of rows) expect(crashFingerprint(report, bt), row).toBe(want);
  });

  it("caps a pathologically long template name", () => {
    const long = "ns::" + "Very<Long<Template<".repeat(20) + "T>>>::run(int)+0x8";
    const fp = crashFingerprint(ad5m, topFrame(long));
    expect(fp.length).toBeLessThanOrEqual(120 + "/0.99.116".length);
    expect(fp.endsWith("/0.99.116")).toBe(true);
  });
});

// ---------------------------------------------------------------------------
// End to end: resolve against a real symbol map, then fingerprint.
// The dedup path in createGitHubIssue does exactly this pair of calls, so this
// is the assertion that "one defect files one issue" actually holds once the
// per-architecture load base and clone suffixes are in play.
// ---------------------------------------------------------------------------

function mockBucket(files: Record<string, string>): R2Bucket {
  return {
    get: async (key: string) =>
      files[key] === undefined
        ? null
        : ({ text: async () => files[key], arrayBuffer: async () => new ArrayBuffer(0) } as R2ObjectBody),
  } as unknown as R2Bucket;
}

describe("resolveBacktrace + crashFingerprint", () => {
  // Same function in two builds of v0.99.116. Non-PIE on ad5m, loaded at
  // 0x555b0000 on ad5x, and the MIPS build carries an LTO clone suffix.
  const AD5M_SYM = "002a00bc T gcode_viewer_occluder_delete_cb(_lv_event_t*)\n";
  const AD5X_SYM =
    "006779d8 T gcode_viewer_occluder_delete_cb(_lv_event_t*) [clone .lto_priv.0]\n";

  const bucket = mockBucket({
    "symbols/v0.99.116/ad5m.sym": AD5M_SYM,
    "symbols/v0.99.116/ad5x.sym": AD5X_SYM,
  });

  it("gives both architectures the same fingerprint", async () => {
    const ad5m: CrashReport = {
      signal: 11,
      signal_name: "SIGSEGV",
      app_version: "0.99.116",
      platform: "ad5m",
      load_base: "0x0",
      backtrace: ["0x2a00c8"],
    };
    const ad5x: CrashReport = {
      signal: 10,
      signal_name: "SIGBUS",
      app_version: "0.99.116",
      platform: "ad5x",
      load_base: "0x555b0000",
      backtrace: ["0x55c279f0"],
    };

    const a = crashFingerprint(ad5m, await resolveBacktrace(bucket, ad5m));
    const b = crashFingerprint(ad5x, await resolveBacktrace(bucket, ad5x));

    expect(a).toBe("gcode_viewer_occluder_delete_cb/0.99.116");
    expect(b).toBe(a);
  });
});

// ---------------------------------------------------------------------------
// The dedup search itself.
// ---------------------------------------------------------------------------

describe("findExistingIssue", () => {
  afterEach(() => vi.unstubAllGlobals());

  /** Capture the URL the worker asks GitHub for, and reply with `total_count` hits. */
  function stubSearch(totalCount: number, ok = true): { url: () => string } {
    let seen = "";
    vi.stubGlobal(
      "fetch",
      vi.fn(async (url: string) => {
        seen = url;
        return {
          ok,
          json: async () => ({
            total_count: totalCount,
            items: [{ number: 1347, html_url: "https://example.invalid/1347" }],
          }),
        } as unknown as Response;
      })
    );
    return { url: () => seen };
  }

  it("searches the labelled fingerprint line, not the bare symbol", async () => {
    const search = stubSearch(1);
    await findExistingIssue("tok", "o", "r", "gcode_viewer_occluder_delete_cb/0.99.116");

    const q = decodeURIComponent(search.url());
    // Without the prefix this matches the backtrace table of any issue that
    // merely passed through the function.
    expect(q).toContain('"Fingerprint: gcode_viewer_occluder_delete_cb/0.99.116"');
    expect(q).toContain("is:open");
    expect(q).toContain("label:crash");
  });

  it("returns the matching issue, and null when nothing matches", async () => {
    stubSearch(1);
    expect(
      (await findExistingIssue("tok", "o", "r", "sym/0.99.116"))?.number
    ).toBe(1347);

    vi.unstubAllGlobals();
    stubSearch(0);
    expect(await findExistingIssue("tok", "o", "r", "sym/0.99.116")).toBeNull();
  });

  it("returns null rather than throwing when the search API errors", async () => {
    stubSearch(1, false);
    expect(await findExistingIssue("tok", "o", "r", "sym/0.99.116")).toBeNull();
  });
});
