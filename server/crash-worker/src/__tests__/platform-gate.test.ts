// SPDX-License-Identifier: GPL-3.0-or-later
// Tests for the platform gate that keeps crash reports from binaries we did not
// build out of the issue tracker (see issue #1410).
//
// A HelixScreen build reports the key UpdateChecker::get_platform_key() compiles
// in, or one that deployed binaries still send. A report naming anything else is
// from a modified binary, which no published symbol file resolves.
//
// tests/shell/test_update_platform_coverage.bats checks that the allowlist covers
// every get_platform_key() value and that worker-only keys are declared retired.

import { describe, it, expect } from "vitest";
import { isKnownPlatform } from "../index";

describe("isKnownPlatform", () => {
  it("accepts release and retired keys, and nothing else, exactly", () => {
    const rows: [string, boolean][] = [
      ["pi", true],
      ["snapmaker-u1", true],
      ["mips", true],
      ["k1", true], // retired keys that deployed binaries still report
      ["ad5x", true],
      ["cc1", true],
      ["creator5", false], // a fork build
      ["", false],
      ["mips-docker", false], // a build target, not a platform key
      // The value selects an R2 symbol path: no case folding, trimming or prefixes.
      ["PI", false],
      [" pi", false],
      ["pi ", false],
      ["pi3", false],
      // Set and object internals are not members.
      ["constructor", false],
      ["toString", false],
      ["has", false],
    ];
    for (const [key, known] of rows) expect(isKnownPlatform(key), `"${key}"`).toBe(known);
  });
});
