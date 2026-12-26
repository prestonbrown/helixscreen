// SPDX-License-Identifier: GPL-3.0-or-later
// Tests for formatIssueBody, the markdown formatter that renders a crash report
// into a GitHub issue: which client fields it surfaces, and their escaping.

import { afterEach, describe, it, expect, vi } from "vitest";
import { crashIssue, formatIssueBody, lvglEventCodeName } from "../index";
import type { CrashReport } from "../symbol-resolver";
import { addDuplicateComment } from "../github-app";
import { scrubPublic } from "../public-scrub";
import cases from "./public-scrub-cases.json";

const MIN_REPORT: CrashReport = {
  signal: 11,
  signal_name: "SIGSEGV",
  app_version: "0.99.35",
};

// The code table is generated (scripts/gen_lvgl_event_codes.py) and drift-checked,
// so these only spot-check the lookup.
describe("lvglEventCodeName", () => {
  it("names a code, masking LV_EVENT_PREPROCESS, and returns empty for unknown ones", () => {
    const rows: [number | undefined, string | undefined, string][] = [
      [10, undefined, "CLICKED"],
      [42, undefined, "DELETE"],
      [42 | 0x8000, undefined, "DELETE"], // the device records e->code raw
      [48, "9.6", "DELETE"],
      [9999, undefined, ""],
      [undefined, undefined, ""],
    ];
    for (const [code, version, name] of rows)
      expect(lvglEventCodeName(code, version), `${code} ${version}`).toBe(name);
    expect(lvglEventCodeName(42, "9.6")).not.toBe("DELETE");
    expect(lvglEventCodeName(48, "9.5")).not.toBe("DELETE");
  });
});

describe("formatIssueBody", () => {
  afterEach(() => vi.unstubAllGlobals());

  it("publishes no personal data, whatever the client sent", async () => {
    for (const [input, expected] of cases) expect(scrubPublic(input), input).toBe(expected);

    const leak = "open /home/jdoe/x";
    const report = {
      ...MIN_REPORT,
      exception: leak,
      recent_errors: [leak],
      breadcrumbs: [leak],
      memory_map: [leak],
      log_tail: [leak],
      printer_model: leak,
      fault_code_name: leak,
      fault_addr: "0x1",
    };
    const { title, body } = crashIssue(report, "fp", null);
    expect(title).toContain("/home/[REDACTED_USER]/x");
    expect(title + body).not.toContain("jdoe");

    const post = vi.fn(async () => new Response("{}"));
    vi.stubGlobal("fetch", post);
    await addDuplicateComment("tok", "o", "r", 7, { ...report, timestamp: leak, platform: leak }, "fp");
    const comment = JSON.stringify(post.mock.calls);
    expect(comment).toContain("Printer:");
    expect(comment).not.toContain("jdoe");
  });

  it("renders every client field a report carries", () => {
    const md = formatIssueBody(
      {
        ...MIN_REPORT,
        breadcrumbs: ["5200 nav home", "8300 modal+ confirm_print"],
        heap: {
          age_ms: 8217,
          rss_kb: 38400,
          arena_kb: 40960,
          used_kb: 38912,
          free_kb: 2048,
          lv_total_kb: 512,
          lv_used_pct: 88,
          lv_frag_pct: 31,
          lv_free_biggest_kb: 14,
        },
        event_target: "0x1",
        event_original_target: "0x2",
        event_code: 42,
        exception: "std::bad_alloc: out of memory",
        thread: "jq-worker",
        debug_bundle_share_code: "ZYZCAT4L",
      },
      "SIGSEGV/0.99.35/0x0",
      null
    );
    for (const part of [
      "**Signal** | 11 (SIGSEGV)",
      "**Version** | 0.99.35",
      "Fingerprint: `SIGSEGV/0.99.35/0x0`",
      "## Breadcrumbs (recent activity)",
      "5200 nav home",
      "8300 modal+ confirm_print",
      "**Heap**",
      "RSS 38400kB",
      "arena 40960kB (38912 used / 2048 free)",
      "LVGL 88% used, 31% frag, biggest-free 14kB",
      "snapshot age 8217ms",
      "**LVGL Event**",
      "target=`0x1`",
      "original=`0x2`",
      "code=42 (DELETE)", // no lvgl_version: the 9.5 table
      "**Exception** | std::bad_alloc: out of memory",
      "**Thread** | `jq-worker`",
      "**Debug Bundle** | `ZYZCAT4L`",
      "./scripts/debug-bundle.sh ZYZCAT4L",
    ])
      expect(md, part).toContain(part);
  });

  it("leaves out what a report does not carry or carries malformed", () => {
    // 9.6 renumbered the enum, and an original target equal to the target says nothing.
    const md = formatIssueBody(
      {
        ...MIN_REPORT,
        heap: {},
        thread: 42 as unknown as string,
        event_target: "0x1",
        event_original_target: "0x1",
        event_code: 48,
        lvgl_version: "9.6",
      },
      "fp",
      null
    );
    expect(md).toContain("code=48 (DELETE)");
    for (const part of ["**Heap**", "**Thread**", "original="]) expect(md, part).not.toContain(part);
  });
});

describe("formatIssueBody — table-cell escaping", () => {
  it("escapes pipe characters in client-supplied strings that land in table cells", () => {
    // A malformed printer_model or queue_callback containing | would break the
    // markdown table layout. All client-supplied strings that flow into table
    // cells should pass through mdEscape.
    const md = formatIssueBody(
      {
        ...MIN_REPORT,
        platform: "pi|malicious",
        exception: "line1\nline2\r\nline3",
        printer_model: "Acme|Bad",
        queue_callback: "Manager::do|stuff",
        event_target: "0x1|bad",
        event_code: 7,
        debug_bundle_share_code: "AB|CD",
      },
      "fp",
      null
    );
    // No unescaped pipes in the cell values we emit
    expect(md).not.toContain("pi|malicious");
    expect(md).not.toContain("Acme|Bad");
    expect(md).not.toContain("Manager::do|stuff");
    expect(md).toContain("pi\\|malicious");
    expect(md).toContain("Acme\\|Bad");
    expect(md).toContain("AB\\|CD");
    expect(md).toContain("line1 line2 line3");
  });
});

describe("formatIssueBody — backtrace stack-scan annotation", () => {
  it("notes when frames come from stack scan (potentially stale)", () => {
    const md = formatIssueBody(
      {
        ...MIN_REPORT,
        app_version: "0.99.35",
        platform: "pi32",
        bt_source: "stack_scan",
        backtrace: ["0xab4fe964"],
      },
      "fp",
      {
        frames: [{ raw: "0xab4fe964", symbol: "crash_signal_handler+0x5a8" }],
        autoDetectedBase: false,
        symbolFileFound: true,
      }
    );
    expect(md).toContain("stack-scanned, not live");
  });
});
