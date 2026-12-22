// SPDX-License-Identifier: GPL-3.0-or-later
// Screen time, modal opens and feature actions from a panel_usage event, as the
// dashboards read them back.

import { readFileSync } from "node:fs";
import { fileURLToPath } from "node:url";
import { describe, expect, it } from "vitest";
import { mapEventToDataPoints } from "../analytics";
import {
  ALERT_IDS,
  CAMERA_SERVICES,
  hasCol,
  MISS_BUCKETS,
  UI_BREAKPOINTS,
  USAGE_ACTIONS,
  WIZARD_STEPS,
  decodeRow,
  type EventRecord,
} from "../schema";

const event: EventRecord = {
  event: "panel_usage",
  device_id: "dev1",
  boot_id: "boot1",
  schema_version: 3,
  snapshot_seq: 0,
  app_version: "1.2.0",
  app_platform: "pi",
  session_duration_sec: 3600,
  panel_time_sec: { home: 3000 },
  panel_visits: { home: 1 },
  panel_active_sec: { home: 600, controls: 300 },
  overlay_visits: { camera_fullscreen: 2 },
  overlay_time_sec: { camera_fullscreen: 900, first_layer_coach: 120 },
  screen_idle_sec: 1680,
  modal_opens: { job_queue_modal: 3 },
  overlay_bounces: { camera_fullscreen: 1 },
  modal_bounces: { job_queue_modal: 2 },
  tap_count: 120,
  disabled_taps: {
    "home:print_button": 2,
    "controls:Living Room": 1,
    "settings:fan:x": 1,
  },
  alert_outcomes: {
    "update_available:shown": 3,
    "update_available:acted": 1,
    "update_available:dismissed": 2,
    "spaghetti_detected:shown": 1,
    "my_macro:shown": 1,
  },
  camera_streams: {
    "ustreamer:starts": 3,
    "ustreamer:start_failures": 1,
    "ustreamer:fps_10_20": 2,
    "ustreamer:fallback_sec": 40,
    "my-cam:starts": 1,
  },
  touch_misses: { "medium:auto:8-24": 5, "huge:999:7cm": 1, "medium:auto": 1 },
  feature_actions: { coach_run_started: 1, "my_file.gcode": 4 },
  feature_first_use_days: { coach_run_started: 0 },
  widget_interactions: { temperature: 2 },
  printer: { detected_model: "Voron 2.4" },
};

/** Every point of `kind` the event writes, decoded by field name. */
function rows(kind: string): Array<Record<string, string | number>> {
  return mapEventToDataPoints(event)
    .filter((p) => p.indexes?.[0] === kind)
    .map((p) => {
      const raw: Record<string, unknown> = {};
      (p.blobs ?? []).forEach((v, i) => (raw[`blob${i + 1}`] = v));
      (p.doubles ?? []).forEach((v, i) => (raw[`double${i + 1}`] = v));
      return decodeRow(kind, raw);
    });
}

describe("panel_usage names off their lists", () => {
  const counts = (fields: string[], kind: string) => rows(kind).map((r) => fields.map((f) => r[f]));

  it("stores each as unknown or other, beside the known ones and their counts", () => {
    const table: [string, string[], Array<Array<string | number>>][] = [
      ["feature_action", ["action", "count"], [["coach_run_started", 1], ["unknown", 4]]],
      [
        "alert_outcome",
        ["alert_id", "shown", "acted", "declined", "dismissed"],
        [["update_available", 3, 1, 0, 2], ["spaghetti_detected", 1, 0, 0, 0], ["unknown", 1, 0, 0, 0]],
      ],
      [
        "camera_stream",
        ["service", "starts", "start_failures", "fps_10_20", "fallback_sec"],
        [["ustreamer", 3, 1, 2, 40], ["unknown", 1, 0, 0, 0]],
      ],
      ["disabled_tap", ["screen", "control", "count"], [["home", "print_button", 2], ["controls", "other", 1]]],
      [
        "touch_miss",
        ["breakpoint", "ui_scale", "distance_bucket", "count"],
        [["medium", "auto", "8-24", 5], ["unknown", "999", "unknown", 1]],
      ],
    ];
    for (const [kind, fields, want] of table) expect(counts(fields, kind), kind).toEqual(want);
  });
});

describe("lists shared with the client", () => {
  const source = (path: string) =>
    readFileSync(fileURLToPath(new URL(`../../../../${path}`, import.meta.url)), "utf8");
  /** The strings `pattern` captures in the file, from `start` to the next `end`. */
  const listed = (path: string, start: string, end: string, pattern = /"([^"]+)"/g) => {
    const text = source(path);
    const from = text.indexOf(start);
    const to = end ? text.indexOf(end, from) : text.length;
    return [...text.slice(from, to).matchAll(pattern)].map((m) => m[1]);
  };
  const xmacro = /X\(\w+, "([a-z0-9_]+)"\)/g;
  const snake = (name: string) => name.replace(/([a-z])([A-Z])/g, "$1_$2").toLowerCase();

  it("matches the client's lists, order included", () => {
    const table: [string, readonly string[], string[]][] = [
      ["ALERT_IDS", ALERT_IDS, listed("include/system/alert_outcomes.h", "#define HELIX_ALERT_IDS", "", xmacro)],
      [
        "CAMERA_SERVICES",
        CAMERA_SERVICES,
        [...listed("src/api/webcam_service_health.cpp", "kServiceUnits{{", "}};", /\{"([a-z0-9]+)", \{/g), "other"],
      ],
      ["UI_BREAKPOINTS", UI_BREAKPOINTS, listed("include/core/breakpoint.h", "kBreakpointNames[]", "}")],
      ["MISS_BUCKETS", MISS_BUCKETS, listed("include/system/tap_telemetry_keys.h", "kMissBuckets[]", "}")],
      ["USAGE_ACTIONS", USAGE_ACTIONS, listed("include/system/usage_actions.h", "#define HELIX_USAGE_ACTIONS", "", xmacro)],
      [
        "WIZARD_STEPS",
        WIZARD_STEPS,
        listed("include/wizard_step.h", "enum class StepId", "};", /^\s*([A-Z]\w*)\b/gm).map(snake),
      ],
    ];
    for (const [name, worker, client] of table) {
      expect(client.length, name).toBeGreaterThan(0);
      expect(worker, name).toEqual(client);
    }
    expect(WIZARD_STEPS.length).toBe(16);
  });

  it("has a column for every camera stream field the client reports", () => {
    const fields = listed("include/system/camera_stream_telemetry.h", "kFieldKeys[]", "};", /"([a-z0-9_]+)"/g);
    expect(fields.length).toBe(8);
    for (const field of fields) expect(hasCol("camera_stream", field), field).toBe(true);
  });
});

describe("wizard_run", () => {
  it("writes the steps from the fixed list, an empty abandoned step for a finished run", () => {
    const points = mapEventToDataPoints({
      event: "wizard_run",
      device_id: "dev1",
      furthest_step: "connection",
      abandoned_step: "",
      completed: true,
      duration_sec: 300,
      attempt: 2,
    });
    expect(points).toHaveLength(1);
    expect(points[0].blobs!.slice(3, 5)).toEqual(["connection", ""]);
    expect(points[0].doubles!.slice(0, 3)).toEqual([300, 1, 2]);
    const odd = mapEventToDataPoints({
      event: "wizard_run",
      furthest_step: "My Step",
      abandoned_step: "wifi",
    });
    expect(odd[0].blobs!.slice(3, 5)).toEqual(["unknown", "wifi"]);
  });
});

describe("screen, dialog and widget names", () => {
  const decoded = (e: EventRecord, kind: string) =>
    mapEventToDataPoints(e)
      .filter((p) => p.indexes?.[0] === kind)
      .map((p) => {
        const raw: Record<string, unknown> = {};
        (p.blobs ?? []).forEach((v, i) => (raw[`blob${i + 1}`] = v));
        return decodeRow(kind, raw);
      });
  const odd = "My Plugin <b>Panel</b>";

  it("store a name that is not a plain identifier as other, and keep a plain one", () => {
    const e: EventRecord = {
      ...event,
      panel_time_sec: { [odd]: 5, home: 10 },
      panel_visits: {},
      panel_active_sec: {},
      overlay_visits: { [odd]: 1, tune: 2 },
      overlay_time_sec: {},
      overlay_bounces: {},
      modal_opens: { [odd]: 1, job_queue_modal: 1 },
      modal_bounces: {},
      widget_interactions: { [odd]: 1, temp_stack: 3 },
    };
    const placed: EventRecord = { event: "settings_snapshot", device_id: "dev1", home_widgets: ["Fancy-Widget", "temp_stack"] };
    const table: [EventRecord, string, string, string][] = [
      [e, "panel_usage", "panel_name", "home"],
      [e, "overlay_visit", "overlay_name", "tune"],
      [e, "modal_open", "modal_name", "job_queue_modal"],
      [e, "widget_interaction", "widget_id", "temp_stack"],
      [placed, "widget_placement", "widget_id", "temp_stack"],
    ];
    for (const [ev, kind, field, plain] of table)
      expect(decoded(ev, kind).map((r) => r[field]).sort(), kind).toEqual(["other", plain].sort());
  });

  it("keep a crash frame only when it is a hex offset", () => {
    const frame = (v: unknown) => decoded({ event: "crash", device_id: "dev1", crash_frame: v } as EventRecord, "crash")[0].crash_frame;
    expect(frame("0x1a2b3c")).toBe("0x1a2b3c");
    expect(frame("main+0x10")).toBe("other");
    expect(frame("")).toBe("");
  });
});
