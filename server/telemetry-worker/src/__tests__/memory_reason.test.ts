// SPDX-License-Identifier: GPL-3.0-or-later
import { describe, expect, it } from "vitest";
import { mapEventToDataPoints } from "../analytics";
import { memoryReasonCode, storedMemoryReason } from "../schema";

describe("memoryReasonCode", () => {
  it("takes the client's code when it is one of the fixed set, else derives one from the text", () => {
    const table: [string | undefined, string | undefined, string][] = [
      ["rss_warning", "anything 12MB", "rss_warning"],
      ["made_up_code", "RSS 31MB exceeds warning threshold 30MB", "rss_warning"],
      // The same wording at different measurements groups.
      [undefined, "RSS 30MB exceeds warning threshold 30MB", "rss_warning"],
      [undefined, "RSS 200MB exceeds critical threshold 180MB", "rss_critical"],
      [undefined, "System available 9MB below critical threshold 16MB", "available_critical"],
      [undefined, "System available 20MB below warning threshold 32MB", "available_warning"],
      [undefined, "System available 20MB held below warning threshold 32MB", "sustained_low_available"],
      [undefined, "RSS growth +3072KB over 5 minutes exceeds threshold 3072KB", "growth"],
      [undefined, "Pressure level warning held by hysteresis (RSS 5MB, available 9MB)", "hysteresis"],
      // Unknown text is slugged with the numbers dropped.
      [undefined, "Swap use 12MB high", "swap_use_mb_high"],
      [undefined, "Swap use 99MB high", "swap_use_mb_high"],
      [undefined, undefined, ""],
    ];
    for (const [code, text, want] of table) expect(memoryReasonCode(code, text), `${code} / ${text}`).toBe(want);
  });

  it("is what memory_warning stores in blob5", () => {
    const [point] = mapEventToDataPoints({
      event: "memory_warning",
      device_id: "d",
      reason: "RSS 31MB exceeds warning threshold 30MB",
    });
    expect(point.blobs?.[4]).toBe("rss_warning");
  });

  it("reads a stored reason to its code, from the text of a row written before codes and from a code", () => {
    expect(storedMemoryReason("System available 19MB below critical threshold 32MB")).toBe("available_critical");
    expect(storedMemoryReason("available_critical")).toBe("available_critical");
    expect(storedMemoryReason("RSS growth +35341KB over 5 minutes exceeds threshold 3072KB")).toBe("growth");
    expect(storedMemoryReason(undefined)).toBe("");
  });
});
