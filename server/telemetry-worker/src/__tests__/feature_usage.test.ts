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

const byName = (list: Array<Record<string, string | number>>, field: string) =>
  Object.fromEntries(list.map((r) => [r[field], r]));

describe("panel_usage screen time", () => {
  it("writes each panel's awake time and the window's idle seconds", () => {
    const panels = byName(rows("panel_usage"), "panel_name");
    expect(panels.home.active_sec).toBe(600);
    expect(panels.controls.active_sec).toBe(300);
    expect(panels.controls.time_sec).toBe(0);
    expect(panels.home.screen_idle_sec).toBe(1680);
  });

  it("writes an overlay's time on top, also for one with time but no new visit", () => {
    const overlays = byName(rows("overlay_visit"), "overlay_name");
    expect(overlays.camera_fullscreen.time_sec).toBe(900);
    expect(overlays.camera_fullscreen.count).toBe(2);
    expect(overlays.first_layer_coach.time_sec).toBe(120);
    expect(overlays.first_layer_coach.count).toBe(0);
  });
});

describe("panel_usage modal opens and feature actions", () => {
  it("writes one point per modal opened", () => {
    expect(rows("modal_open").map((r) => [r.modal_name, r.count])).toEqual([
      ["job_queue_modal", 3],
    ]);
  });

  it("writes a known action under its key and any other key as unknown", () => {
    const actions = rows("feature_action").map((r) => [r.action, r.count]);
    expect(actions).toContainEqual(["coach_run_started", 1]);
    expect(actions).toContainEqual(["unknown", 4]);
    expect(actions.map(([a]) => a)).not.toContain("my_file.gcode");
  });
});

describe("panel_usage alert outcomes", () => {
  it("writes one row per alert with each outcome's count, an id off the list as unknown", () => {
    expect(rows("alert_outcome").map((r) => [r.alert_id, r.shown, r.acted, r.declined, r.dismissed])).toEqual([
      ["update_available", 3, 1, 0, 2],
      ["spaghetti_detected", 1, 0, 0, 0],
      ["unknown", 1, 0, 0, 0],
    ]);
  });

  it("ALERT_IDS is the client's alert list, in order", () => {
    const header = readFileSync(
      fileURLToPath(new URL("../../../../include/system/alert_outcomes.h", import.meta.url)),
      "utf8",
    );
    const define = header.slice(header.indexOf("#define HELIX_ALERT_IDS"));
    const keys = [...define.matchAll(/X\(\w+, "([a-z0-9_]+)"\)/g)].map((m) => m[1]);
    expect(keys.length).toBeGreaterThan(0);
    expect(ALERT_IDS).toEqual(keys);
  });
});

describe("panel_usage camera streams", () => {
  it("writes one row per service, a service off the list as unknown", () => {
    expect(
      rows("camera_stream").map((r) => [r.service, r.starts, r.start_failures, r.fps_10_20, r.fallback_sec]),
    ).toEqual([
      ["ustreamer", 3, 1, 2, 40],
      ["unknown", 1, 0, 0, 0],
    ]);
  });

  it("CAMERA_SERVICES is the client's service table, plus other", () => {
    const source = readFileSync(
      fileURLToPath(new URL("../../../../src/api/webcam_service_health.cpp", import.meta.url)),
      "utf8",
    );
    const table = source.slice(source.indexOf("kServiceUnits{{"), source.indexOf("}};"));
    const keys = [...table.matchAll(/\{"([a-z0-9]+)", \{/g)].map((m) => m[1]);
    expect(keys.length).toBeGreaterThan(0);
    expect(CAMERA_SERVICES).toEqual([...keys, "other"]);
  });

  it("has a column for every field the client reports", () => {
    const header = readFileSync(
      fileURLToPath(new URL("../../../../include/system/camera_stream_telemetry.h", import.meta.url)),
      "utf8",
    );
    const list = header.slice(header.indexOf("kFieldKeys[]"), header.indexOf("};", header.indexOf("kFieldKeys[]")));
    const fields = [...list.matchAll(/"([a-z0-9_]+)"/g)].map((m) => m[1]);
    expect(fields.length).toBe(8);
    for (const field of fields) expect(hasCol("camera_stream", field)).toBe(true);
  });
});

describe("panel_usage taps", () => {
  it("writes each disabled tap under its screen and control, a free-text part as other", () => {
    expect(
      rows("disabled_tap").map((r) => [r.screen, r.control, r.count]),
    ).toEqual([
      ["home", "print_button", 2],
      ["controls", "other", 1],
    ]);
  });

  it("writes each touch miss under its breakpoint, scale and distance, each from its set", () => {
    expect(
      rows("touch_miss").map((r) => [
        r.breakpoint,
        r.ui_scale,
        r.distance_bucket,
        r.count,
      ]),
    ).toEqual([
      ["medium", "auto", "8-24", 5],
      ["unknown", "999", "unknown", 1],
    ]);
  });

  it("puts the window's tap count on every panel row", () => {
    expect(rows("panel_usage").map((r) => r.tap_count)).toEqual(
      rows("panel_usage").map(() => 120),
    );
  });
});

describe("tap key lists", () => {
  const header = (path: string) =>
    readFileSync(
      fileURLToPath(new URL(`../../../../${path}`, import.meta.url)),
      "utf8",
    );
  const listIn = (text: string, name: string) => {
    const start = text.indexOf(name);
    const body = text.slice(text.indexOf("{", start), text.indexOf("}", start));
    return [...body.matchAll(/"([^"]+)"/g)].map((m) => m[1]);
  };

  it("UI_BREAKPOINTS is the client's breakpoint name list", () => {
    expect(UI_BREAKPOINTS).toEqual(
      listIn(header("include/core/breakpoint.h"), "kBreakpointNames[]"),
    );
  });

  it("MISS_BUCKETS is the client's distance range list", () => {
    expect(MISS_BUCKETS).toEqual(
      listIn(header("include/system/tap_telemetry_keys.h"), "kMissBuckets[]"),
    );
  });
});

describe("panel_usage bounces", () => {
  it("writes each overlay's and modal's quick closes beside its opens", () => {
    const overlays = byName(rows("overlay_visit"), "overlay_name");
    expect(overlays.camera_fullscreen.bounces).toBe(1);
    expect(overlays.first_layer_coach.bounces).toBe(0);
    expect(
      rows("modal_open").map((r) => [r.modal_name, r.count, r.bounces]),
    ).toEqual([["job_queue_modal", 3, 2]]);
  });
});

describe("panel_usage feature discovery", () => {
  it("writes a first use's days as days + 1, and 0 on a use that is not the first", () => {
    const actions = byName(rows("feature_action"), "action");
    expect(actions.coach_run_started.first_use_days).toBe(1);
    expect(actions.unknown.first_use_days).toBe(0);
  });
});

describe("panel_usage printer model", () => {
  it("is written on every point of every usage kind", () => {
    for (const kind of [
      "panel_usage",
      "overlay_visit",
      "widget_interaction",
      "modal_open",
      "feature_action",
    ]) {
      const models = rows(kind).map((r) => r.printer_model);
      expect(models.length, kind).toBeGreaterThan(0);
      expect(new Set(models), kind).toEqual(new Set(["Voron 2.4"]));
    }
  });
});

describe("USAGE_ACTIONS", () => {
  it("is the client's fixed list, in order", () => {
    const header = readFileSync(
      fileURLToPath(
        new URL("../../../../include/system/usage_actions.h", import.meta.url),
      ),
      "utf8",
    );
    const define = header.slice(header.indexOf("#define HELIX_USAGE_ACTIONS"));
    const keys = [...define.matchAll(/X\(\w+, "([a-z0-9_]+)"\)/g)].map(
      (m) => m[1],
    );
    expect(keys.length).toBeGreaterThan(0);
    expect(USAGE_ACTIONS).toEqual(keys);
  });
});

describe("WIZARD_STEPS", () => {
  it("is the client's StepId list, in order, in snake_case", () => {
    const header = readFileSync(
      fileURLToPath(
        new URL("../../../../include/wizard_step.h", import.meta.url),
      ),
      "utf8",
    );
    const body = header.slice(
      header.indexOf("enum class StepId"),
      header.indexOf("};", header.indexOf("enum class StepId")),
    );
    const names = [...body.matchAll(/^\s*([A-Z]\w*)\b/gm)].map((m) =>
      m[1].replace(/([a-z])([A-Z])/g, "$1_$2").toLowerCase(),
    );
    expect(names.length).toBe(16);
    expect(WIZARD_STEPS).toEqual(names);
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
    expect(decoded(e, "panel_usage").map((r) => r.panel_name).sort()).toEqual(["home", "other"]);
    expect(decoded(e, "overlay_visit").map((r) => r.overlay_name).sort()).toEqual(["other", "tune"]);
    expect(decoded(e, "modal_open").map((r) => r.modal_name).sort()).toEqual(["job_queue_modal", "other"]);
    expect(decoded(e, "widget_interaction").map((r) => r.widget_id).sort()).toEqual(["other", "temp_stack"]);
  });

  it("store a placed home widget that is not a plain identifier as other", () => {
    const placed = decoded({ event: "settings_snapshot", device_id: "dev1", home_widgets: ["Fancy-Widget", "temp_stack"] }, "widget_placement");
    expect(placed.map((r) => r.widget_id).sort()).toEqual(["other", "temp_stack"]);
  });

  it("keep a crash frame only when it is a hex offset", () => {
    const frame = (v: unknown) => decoded({ event: "crash", device_id: "dev1", crash_frame: v } as EventRecord, "crash")[0].crash_frame;
    expect(frame("0x1a2b3c")).toBe("0x1a2b3c");
    expect(frame("main+0x10")).toBe("other");
    expect(frame("")).toBe("");
  });
});
