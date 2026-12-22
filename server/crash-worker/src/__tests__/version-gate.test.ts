// SPDX-License-Identifier: GPL-3.0-or-later
// Tests for the release-version gate that keeps crash reports from builds we
// cannot symbolicate out of the issue tracker.
//
// The gate has two halves:
//   - isVersionShapeValid(): cheap, local, rejects garbage before any API call
//   - isKnownRelease():      asks GitHub whether the tag exists, and fails OPEN
//                            on any transport or permission problem

import { describe, it, expect, vi, afterEach } from "vitest";
import { isVersionShapeValid, crashIssueTitle } from "../index";
import { isKnownRelease } from "../github-app";
import type { CrashReport } from "../symbol-resolver";

afterEach(() => {
  vi.unstubAllGlobals();
});

/** Stub global fetch with a canned Response. */
function stubFetch(status: number, body: unknown) {
  vi.stubGlobal(
    "fetch",
    vi.fn(async () => new Response(JSON.stringify(body), { status }))
  );
}

describe("isVersionShapeValid", () => {
  it("accepts release shapes and rejects junk and title injection", () => {
    const rows: [string, boolean][] = [
      ["0.99.106", true],
      ["0.9.0", true],
      ["1.0.0-rc1", true],
      ["1.2.3+build.7", true],
      ["", false],
      ["dev", false],
      ["0.99", false],
      ["v0.99.106", false],
      ["0.1.4\n\n@prestonbrown", false],
      ["0.1.4 | evil", false],
      ["0.1.4" + "9".repeat(200), false],
    ];
    for (const [v, ok] of rows) expect(isVersionShapeValid(v), JSON.stringify(v)).toBe(ok);
  });
});

describe("crashIssueTitle", () => {
  const BASE: CrashReport = {
    signal: 11,
    signal_name: "SIGSEGV",
    app_version: "0.99.106",
  };

  it("includes fault code and address when present", () => {
    expect(
      crashIssueTitle({ ...BASE, fault_code_name: "SEGV_MAPERR", fault_addr: "0x78696c65682f65" })
    ).toBe("Crash: SIGSEGV (SEGV_MAPERR at 0x78696c65682f65) in v0.99.106");
  });

  it("strips newlines and pipes from client fields and caps their length", () => {
    const title = crashIssueTitle({
      ...BASE,
      signal_name: "SIG\nFAKE|X",
      fault_code_name: "CODE\r\nY",
      fault_addr: "0x1",
    });
    expect(title).not.toMatch(/[\r\n]/);
    expect(title).toContain("SIG FAKE\\|X");
    expect(crashIssueTitle({ ...BASE, signal_name: "S".repeat(500) }).length).toBeLessThan(200);
  });
});

describe("isKnownRelease", () => {
  it("returns true when the exact tag is present", async () => {
    stubFetch(200, [{ ref: "refs/tags/v0.99.106" }]);
    await expect(isKnownRelease("t", "o", "r", "0.99.106")).resolves.toBe(true);
  });

  it("returns false when GitHub answers with an empty match list", async () => {
    stubFetch(200, []);
    await expect(isKnownRelease("t", "o", "r", "0.1.4")).resolves.toBe(false);
  });

  it("rejects a prefix match that is not the exact tag", async () => {
    // matching-refs is a prefix query: v0.1.4 also matches v0.1.40
    stubFetch(200, [{ ref: "refs/tags/v0.1.40" }]);
    await expect(isKnownRelease("t", "o", "r", "0.1.4")).resolves.toBe(false);
  });

  it("fails open when GitHub cannot answer, so no crash report is lost", async () => {
    const rows: [string, () => Promise<Response>][] = [
      ["error status", async () => new Response('{"message":"Resource not accessible"}', { status: 403 })],
      ["request throws", async () => Promise.reject(new Error("network down"))],
      ["not an array", async () => new Response('{"message":"Not Found"}', { status: 200 })],
    ];
    for (const [row, answer] of rows) {
      vi.stubGlobal("fetch", vi.fn(answer));
      await expect(isKnownRelease("t", "o", "r", "0.1.4"), row).resolves.toBe(true);
    }
  });
});
