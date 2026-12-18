// SPDX-License-Identifier: GPL-3.0-or-later
// Maps telemetry events to Analytics Engine data points for real-time querying.
// Which columns a point has, and where, is declared in schema.ts.

import {
  EVENT_FANOUT,
  MAX_SLOT,
  POINT_KINDS,
  SAVER_MAPS,
  type EventRecord,
  type FieldType,
} from "./schema";

export interface AnalyticsEngineDataPoint {
  blobs?: string[];
  doubles?: number[];
  indexes?: string[];
}

// Arrays are padded to at least the shape every point has always had.
const MIN_BLOBS = 12;
const MIN_DOUBLES = 8;

/**
 * Maps a raw telemetry event to one or more Analytics Engine data points.
 * Most events produce a single data point; panel_usage is expanded into
 * one data point per panel (since C++ sends an aggregate per-session event).
 */
export function mapEventToDataPoints(event: EventRecord): AnalyticsEngineDataPoint[] {
  const eventType = String(event.event ?? "unknown");
  // An event type is client-supplied, so inherited names ("constructor") are unknown too.
  if (!Object.prototype.hasOwnProperty.call(EVENT_FANOUT, eventType)) {
    return [unknownEventPoint(eventType, event)];
  }
  const kinds = EVENT_FANOUT[eventType];

  const points: AnalyticsEngineDataPoint[] = [];
  for (const kind of kinds) {
    for (const item of fanOutItems(kind, event)) {
      points.push(buildPoint(kind, event, item));
    }
  }
  return points;
}

function slotCount(kind: string, type: FieldType, minimum: number): number {
  let highest = minimum;
  for (const c of POINT_KINDS[kind].columns) {
    if (c.type === type && c.slot > highest) highest = c.slot;
  }
  return Math.min(highest, MAX_SLOT);
}

/** Fills one point's blobs and doubles by slot; a missing value is "" or 0. */
function buildPoint(kind: string, event: EventRecord, item?: EventRecord): AnalyticsEngineDataPoint {
  const blobs: string[] = new Array(slotCount(kind, "blob", MIN_BLOBS)).fill("");
  const doubles: number[] = new Array(slotCount(kind, "double", MIN_DOUBLES)).fill(0);

  for (const c of POINT_KINDS[kind].columns) {
    const raw = c.read ? c.read(event, item) : event[c.field];
    if (c.type === "blob") blobs[c.slot - 1] = String(raw ?? "");
    else doubles[c.slot - 1] = Number(raw ?? 0);
  }
  return { indexes: [kind], blobs, doubles };
}

/** One point of `kind` from `record`, for the points the Worker writes itself. */
export function pointOfKind(kind: string, record: EventRecord): AnalyticsEngineDataPoint {
  return buildPoint(kind, record);
}

// ---------- Fan-out ----------

const NO_ITEM: Array<EventRecord | undefined> = [undefined];

function countedItems(
  map: unknown,
  nameKey: string,
): Array<EventRecord | undefined> {
  return Object.entries((map ?? {}) as Record<string, unknown>).map(([name, count]) => ({
    [nameKey]: name,
    count,
  }));
}

/**
 * One item per entry of a count map keyed "a:b[:c]", the key split into @p parts.
 * A key with another number of parts is skipped.
 */
function keyedItems(map: unknown, parts: string[]): Array<EventRecord | undefined> {
  return Object.entries((map ?? {}) as Record<string, unknown>).flatMap(([key, count]) => {
    const values = key.split(":");
    if (values.length !== parts.length) return [];
    const item: EventRecord = { count };
    parts.forEach((part, i) => (item[part] = values[i]));
    return [item];
  });
}

/**
 * One item per distinct first key part of a count map keyed "<id>:<field>",
 * with each field's count under its own name and the id under @p idKey.
 */
function pivotItems(map: unknown, idKey: string): EventRecord[] {
  const byId = new Map<string, EventRecord>();
  for (const item of keyedItems(map, ["id", "field"])) {
    const id = String(item?.id);
    const row = byId.get(id) ?? { [idKey]: id };
    row[String(item?.field)] = item?.count;
    byId.set(id, row);
  }
  return [...byId.values()];
}

/** The panels named by either of panel_usage's per-panel maps. */
function panelNames(event: EventRecord): Set<string> {
  const timeMap = (event.panel_time_sec ?? {}) as Record<string, unknown>;
  const visitMap = (event.panel_visits ?? {}) as Record<string, unknown>;
  const activeMap = (event.panel_active_sec ?? {}) as Record<string, unknown>;
  return new Set([...Object.keys(timeMap), ...Object.keys(visitMap), ...Object.keys(activeMap)]);
}

/**
 * The elements a point kind iterates for one event: one point per element.
 * A kind with no iteration gets a single item-less point; an empty list means
 * the kind writes nothing for this event.
 */
function fanOutItems(kind: string, event: EventRecord): Array<EventRecord | undefined> {
  switch (kind) {
    case "panel_usage": {
      const names = panelNames(event);
      if (names.size === 0) {
        // Flat format: the event is already one panel.
        return [{ panel_name: event.panel_name, time_sec: event.time_sec, visits: event.visits }];
      }
      const timeMap = (event.panel_time_sec ?? {}) as Record<string, unknown>;
      const visitMap = (event.panel_visits ?? {}) as Record<string, unknown>;
      const activeMap = (event.panel_active_sec ?? {}) as Record<string, unknown>;
      return [...names].map((panel) => ({
        panel_name: panel,
        time_sec: timeMap[panel],
        visits: visitMap[panel],
        active_sec: activeMap[panel],
      }));
    }

    // Only the expanded per-panel format carries these maps.
    case "widget_interaction":
      return panelNames(event).size > 0
        ? countedItems(event.widget_interactions, "widget_id")
        : [];

    case "overlay_visit": {
      if (panelNames(event).size === 0) return [];
      const visitMap = (event.overlay_visits ?? {}) as Record<string, unknown>;
      const timeMap = (event.overlay_time_sec ?? {}) as Record<string, unknown>;
      const bounceMap = (event.overlay_bounces ?? {}) as Record<string, unknown>;
      const names = new Set([...Object.keys(visitMap), ...Object.keys(timeMap), ...Object.keys(bounceMap)]);
      return [...names].map((overlay_name) => ({
        overlay_name,
        count: visitMap[overlay_name],
        time_sec: timeMap[overlay_name],
        bounces: bounceMap[overlay_name],
      }));
    }

    case "modal_open": {
      if (panelNames(event).size === 0) return [];
      const openMap = (event.modal_opens ?? {}) as Record<string, unknown>;
      const bounceMap = (event.modal_bounces ?? {}) as Record<string, unknown>;
      const names = new Set([...Object.keys(openMap), ...Object.keys(bounceMap)]);
      return [...names].map((modal_name) => ({
        modal_name,
        count: openMap[modal_name],
        bounces: bounceMap[modal_name],
      }));
    }

    case "disabled_tap":
      if (panelNames(event).size === 0) return [];
      return keyedItems(event.disabled_taps, ["screen", "control"]);

    case "touch_miss":
      if (panelNames(event).size === 0) return [];
      return keyedItems(event.touch_misses, ["breakpoint", "ui_scale", "distance_bucket"]);

    case "alert_outcome":
      if (panelNames(event).size === 0) return [];
      return pivotItems(event.alert_outcomes, "alert_id");

    case "camera_stream":
      if (panelNames(event).size === 0) return [];
      return pivotItems(event.camera_streams, "service");

    case "feature_action": {
      if (panelNames(event).size === 0) return [];
      const firstUse = (event.feature_first_use_days ?? {}) as Record<string, unknown>;
      return countedItems(event.feature_actions, "action").map((item) => ({
        ...item,
        first_use_days: firstUse[String(item?.action)],
      }));
    }

    case "screensaver_usage": {
      const map = (field: string) => (event[field] ?? {}) as Record<string, unknown>;
      const names = new Set(SAVER_MAPS.flatMap((m) => Object.keys(map(m))));
      return [...names].map((saver_name) => ({
        saver_name,
        shown_sec: map("saver_shown_sec")[saver_name],
        starts: map("saver_starts")[saver_name],
        woke_by_touch: map("saver_woke_by_touch")[saver_name],
        stopped_other: map("saver_stopped_other")[saver_name],
        too_heavy: map("saver_too_heavy")[saver_name],
      }));
    }

    // Keys are "<saver>:<level>"; a saver name never contains ':'.
    case "screensaver_level":
      return Object.entries((event.saver_settled_levels ?? {}) as Record<string, unknown>).map(
        ([key, runs]) => {
          const at = key.lastIndexOf(":");
          const level = at < 0 ? NaN : Number(key.slice(at + 1));
          return {
            saver_name: at < 0 ? key : key.slice(0, at),
            level: Number.isFinite(level) ? level : undefined,
            runs,
          };
        },
      );

    case "widget_placement": {
      const homeWidgets = event.home_widgets;
      if (!Array.isArray(homeWidgets)) return [];
      const counts = new Map<string, number>();
      for (const w of homeWidgets) {
        const id = String(w);
        counts.set(id, (counts.get(id) ?? 0) + 1);
      }
      return [...counts].map(([widget_id, count]) => ({ widget_id, count }));
    }

    case "settings_change": {
      const changes = (event.changes ?? []) as EventRecord[];
      return changes.length > 0 ? changes.map((c) => c ?? {}) : NO_ITEM;
    }

    default:
      return NO_ITEM;
  }
}

/** Unknown event types still write basic info so they stay discoverable. */
function unknownEventPoint(eventType: string, event: EventRecord): AnalyticsEngineDataPoint {
  const blobs = new Array<string>(MIN_BLOBS).fill("");
  blobs[0] = String(event.device_id ?? "");
  blobs[1] = eventType;
  return { indexes: [eventType], blobs, doubles: new Array<number>(MIN_DOUBLES).fill(0) };
}
