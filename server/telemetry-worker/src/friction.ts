// SPDX-License-Identifier: GPL-3.0-or-later
// Where people hit friction, from frictionQueries' rows: greyed-out controls tapped, taps on
// nothing, overlays and dialogs closed at once, where the setup wizard stops, first-layer
// cancels against recent calibration, how system alerts are closed and how camera streams fare.

import { CALIBRATION_AGES, executeQuery, frictionQueries, type CalibrationAge, type FilterParams, type QueryConfig } from "./queries";
import { MISS_BUCKETS, WIZARD_STEPS, num, rowsOf, str } from "./schema";
import { FRICTION_CLIENT } from "./usage_catalog";
import { compareVersions } from "./versions";

type Row = Record<string, unknown>;

const ratio = (n: number, d: number): number | null => (d > 0 ? n / d : null);

export interface DisabledTap {
  screen: string;
  control: string;
  taps: number;
  devices: number;
}

export interface TouchMisses {
  /** Short taps on the screen from clients that count them; the miss rate's denominator. */
  taps: number;
  tap_devices: number;
  misses: number;
  rate: number | null;
  /** Misses by distance to the nearest tappable control, in MISS_BUCKETS order. */
  by_distance: { bucket: string; misses: number }[];
  by_size: { breakpoint: string; ui_scale: string; misses: number }[];
}

export interface Bounce {
  name: string;
  opens: number;
  /** Closes the user made within 3 s of the open. */
  bounces: number;
  rate: number | null;
}

export interface WizardStep {
  step: string;
  /** Runs whose furthest step is this one or later. */
  reached: number;
  /** Runs that stopped on this step without finishing (a finished run names no step). */
  abandoned: number;
}

export interface WizardReport {
  runs: number;
  completed: number;
  completion: number | null;
  /** Runs past the first on their screen. */
  repeat_runs: number;
  avg_completed_sec: number | null;
  steps: WizardStep[];
}

export interface PrintGroup {
  prints: number;
  first_layer: number;
  rate: number | null;
}

export interface FirstLayerReport {
  /** Prints from clients that report calibration ages. */
  prints: number;
  cancels: number;
  first_layer: number;
  rate: number | null;
  /** First-layer cancel rate after a run in the last 7 days, and otherwise; "any" is any of the three. */
  by_recent: Record<CalibrationAge | "any", { recent: PrintGroup; other: PrintGroup }>;
}

export interface AlertRow {
  alert_id: string;
  shown: number;
  acted: number;
  declined: number;
  dismissed: number;
  /** Shown with no answer: the app withdrew, swept away or rebuilt it. */
  other: number;
  acted_share: number | null;
  devices: number;
}

export const FPS_BUCKETS = ["fps_lt1", "fps_1_5", "fps_5_10", "fps_10_20", "fps_20_plus"] as const;
export type FpsBucket = (typeof FPS_BUCKETS)[number];

export interface CameraRow {
  service: string;
  starts: number;
  start_failures: number;
  failure_rate: number | null;
  /** Viewing sessions by the frame rate they reached. */
  fps: Record<FpsBucket, number>;
  fallback_sec: number;
  devices: number;
}

export interface FrictionReport {
  days: number;
  disabled_taps: DisabledTap[];
  touch_misses: TouchMisses;
  /** Opens on clients that report quick closes only. */
  bounces: { overlays: Bounce[]; dialogs: Bounce[] };
  wizard: WizardReport;
  first_layer: FirstLayerReport;
  alerts: AlertRow[];
  camera: { starts: number; start_failures: number; failure_rate: number | null; services: CameraRow[] };
}

function touchMisses(tapRes: unknown, missRes: unknown): TouchMisses {
  const taps = rowsOf<Row>(tapRes)[0];
  const rows = rowsOf<Row>(missRes).map((r) => ({
    breakpoint: str(r.breakpoint),
    ui_scale: str(r.ui_scale),
    bucket: str(r.distance_bucket),
    misses: num(r.misses),
  }));
  const misses = rows.reduce((n, r) => n + r.misses, 0);
  const sizes = new Map<string, { breakpoint: string; ui_scale: string; misses: number }>();
  for (const r of rows) {
    const key = `${r.breakpoint}\u0000${r.ui_scale}`;
    const s = sizes.get(key) ?? { breakpoint: r.breakpoint, ui_scale: r.ui_scale, misses: 0 };
    s.misses += r.misses;
    sizes.set(key, s);
  }
  return {
    taps: num(taps?.n_tap_count),
    tap_devices: num(taps?.devices),
    misses,
    rate: ratio(misses, num(taps?.n_tap_count)),
    by_distance: MISS_BUCKETS.map((bucket) => ({ bucket, misses: rows.filter((r) => r.bucket === bucket).reduce((n, r) => n + r.misses, 0) })),
    by_size: [...sizes.values()].sort((a, b) => b.misses - a.misses || a.breakpoint.localeCompare(b.breakpoint)),
  };
}

/** Opens and quick closes per name, from client versions that report quick closes. */
function bounces(res: unknown): Bounce[] {
  const byName = new Map<string, Bounce>();
  for (const r of rowsOf<Row>(res)) {
    if (compareVersions(str(r.version), FRICTION_CLIENT) < 0) continue;
    const name = str(r.name);
    const b = byName.get(name) ?? { name, opens: 0, bounces: 0, rate: null };
    b.opens += num(r.opens);
    b.bounces += num(r.n_bounces);
    byName.set(name, b);
  }
  return [...byName.values()]
    .map((b) => ({ ...b, rate: ratio(b.bounces, b.opens) }))
    .sort((a, b) => b.bounces - a.bounces || a.name.localeCompare(b.name));
}

function wizard(res: unknown): WizardReport {
  const rows = rowsOf<Row>(res).map((r) => ({
    furthest: str(r.furthest_step),
    abandoned: str(r.abandoned_step),
    completed: num(r.completed) > 0,
    runs: num(r.runs),
    repeat: num(r.repeat_runs),
    sec: num(r.duration_sec),
  }));
  const total = (pick: (r: (typeof rows)[number]) => number, keep = (_r: (typeof rows)[number]) => true) =>
    rows.filter(keep).reduce((n, r) => n + pick(r), 0);
  const runs = total((r) => r.runs);
  const completed = total((r) => r.runs, (r) => r.completed);
  return {
    runs,
    completed,
    completion: ratio(completed, runs),
    repeat_runs: total((r) => r.repeat),
    avg_completed_sec: ratio(total((r) => r.sec, (r) => r.completed), completed),
    steps: WIZARD_STEPS.map((step, i) => ({
      step,
      reached: total((r) => r.runs, (r) => WIZARD_STEPS.indexOf(r.furthest) >= i),
      abandoned: total((r) => r.runs, (r) => r.abandoned === step),
    })),
  };
}

function printGroup(prints: number, firstLayer: number): PrintGroup {
  return { prints, first_layer: firstLayer, rate: ratio(firstLayer, prints) };
}

function firstLayer(res: unknown): FirstLayerReport {
  const r = rowsOf<Row>(res)[0] ?? {};
  const prints = num(r.prints);
  const fl = num(r.first_layer);
  const split = (key: CalibrationAge | "any") => {
    const recentPrints = num(r[`${key}_recent_prints`]);
    const recentFl = num(r[`${key}_recent_first_layer`]);
    return { recent: printGroup(recentPrints, recentFl), other: printGroup(prints - recentPrints, fl - recentFl) };
  };
  const ages = Object.keys(CALIBRATION_AGES) as CalibrationAge[];
  return {
    prints,
    cancels: num(r.cancels),
    first_layer: fl,
    rate: ratio(fl, prints),
    by_recent: Object.fromEntries((["any", ...ages] as const).map((k) => [k, split(k)])) as FirstLayerReport["by_recent"],
  };
}

function alerts(res: unknown): AlertRow[] {
  return rowsOf<Row>(res)
    .map((r) => {
      const shown = num(r.n_shown);
      const acted = num(r.n_acted);
      const declined = num(r.n_declined);
      const dismissed = num(r.n_dismissed);
      return {
        alert_id: str(r.alert_id),
        shown,
        acted,
        declined,
        dismissed,
        other: Math.max(0, shown - acted - declined - dismissed),
        acted_share: ratio(acted, shown),
        devices: num(r.devices),
      };
    })
    .sort((a, b) => b.shown - a.shown || a.alert_id.localeCompare(b.alert_id));
}

function camera(res: unknown): FrictionReport["camera"] {
  const services = rowsOf<Row>(res)
    .map((r) => ({
      service: str(r.service),
      starts: num(r.n_starts),
      start_failures: num(r.n_start_failures),
      failure_rate: ratio(num(r.n_start_failures), num(r.n_starts)),
      fps: Object.fromEntries(FPS_BUCKETS.map((b) => [b, num(r[`n_${b}`])])) as Record<FpsBucket, number>,
      fallback_sec: num(r.n_fallback_sec),
      devices: num(r.devices),
    }))
    .sort((a, b) => b.starts - a.starts || a.service.localeCompare(b.service));
  const starts = services.reduce((n, s) => n + s.starts, 0);
  const failures = services.reduce((n, s) => n + s.start_failures, 0);
  return { starts, start_failures: failures, failure_rate: ratio(failures, starts), services };
}

/** The friction report from frictionQueries' results, in its order. */
export function frictionReport(results: unknown[], days: number): FrictionReport {
  const [tapRes, disabledRes, missRes, overlayRes, dialogRes, wizardRes, printRes, alertRes, cameraRes] = results;
  return {
    days,
    disabled_taps: rowsOf<Row>(disabledRes).map((r) => ({ screen: str(r.screen), control: str(r.control), taps: num(r.taps), devices: num(r.devices) })),
    touch_misses: touchMisses(tapRes, missRes),
    bounces: { overlays: bounces(overlayRes), dialogs: bounces(dialogRes) },
    wizard: wizard(wizardRes),
    first_layer: firstLayer(printRes),
    alerts: alerts(alertRes),
    camera: camera(cameraRes),
  };
}

export async function fetchFrictionReport(config: QueryConfig, days: number, filters?: FilterParams): Promise<FrictionReport> {
  const results = await Promise.all(frictionQueries(days, filters).map((q) => executeQuery(config, q)));
  return frictionReport(results, days);
}

// ---------- Weekly digest ----------

/** Rows each digest list keeps. */
export const FRICTION_DIGEST_TOP = 5;
/** Opens or starts below this are too few for a rate to rank by. */
export const FRICTION_MIN_VOLUME = 20;

export interface FrictionDigest {
  days: number;
  disabled_taps: { key: string; taps: number; devices: number }[];
  touch_misses: { misses: number; rate: number | null };
  /** The highest quick-close rates among overlays and dialogs opened FRICTION_MIN_VOLUME times or more. */
  bounces: { name: string; kind: "overlay" | "dialog"; opens: number; rate: number }[];
  wizard: { runs: number; completion: number | null; top_abandoned: { step: string; runs: number } | null };
  first_layer: { prints: number; rate: number | null; recent_rate: number | null; other_rate: number | null };
  /** The most shown alerts, with the share acted on. */
  alerts: { alert_id: string; shown: number; acted_share: number | null }[];
  camera: { starts: number; failure_rate: number | null; worst: { service: string; starts: number; failure_rate: number } | null };
}

export function frictionDigest(r: FrictionReport): FrictionDigest {
  const ranked = [
    ...r.bounces.overlays.map((b) => ({ ...b, kind: "overlay" as const })),
    ...r.bounces.dialogs.map((b) => ({ ...b, kind: "dialog" as const })),
  ]
    .filter((b) => b.opens >= FRICTION_MIN_VOLUME && b.rate !== null)
    .map((b) => ({ name: b.name, kind: b.kind, opens: b.opens, rate: b.rate as number }))
    .sort((a, b) => b.rate - a.rate || a.name.localeCompare(b.name));
  const abandoned = [...r.wizard.steps].filter((s) => s.abandoned > 0).sort((a, b) => b.abandoned - a.abandoned)[0];
  const worst = r.camera.services
    .filter((s) => s.starts >= FRICTION_MIN_VOLUME && s.failure_rate !== null && s.failure_rate > 0)
    .sort((a, b) => (b.failure_rate as number) - (a.failure_rate as number))[0];
  const any = r.first_layer.by_recent.any;
  return {
    days: r.days,
    disabled_taps: r.disabled_taps.slice(0, FRICTION_DIGEST_TOP).map((t) => ({ key: `${t.screen}:${t.control}`, taps: t.taps, devices: t.devices })),
    touch_misses: { misses: r.touch_misses.misses, rate: r.touch_misses.rate },
    bounces: ranked.slice(0, FRICTION_DIGEST_TOP),
    wizard: {
      runs: r.wizard.runs,
      completion: r.wizard.completion,
      top_abandoned: abandoned ? { step: abandoned.step, runs: abandoned.abandoned } : null,
    },
    first_layer: { prints: r.first_layer.prints, rate: r.first_layer.rate, recent_rate: any.recent.rate, other_rate: any.other.rate },
    alerts: r.alerts.slice(0, FRICTION_DIGEST_TOP).map((a) => ({ alert_id: a.alert_id, shown: a.shown, acted_share: a.acted_share })),
    camera: {
      starts: r.camera.starts,
      failure_rate: r.camera.failure_rate,
      worst: worst ? { service: worst.service, starts: worst.starts, failure_rate: worst.failure_rate as number } : null,
    },
  };
}

/** The weekly email's friction digest over the last `days` days, unfiltered. */
export async function fetchFrictionDigest(config: QueryConfig, days: number): Promise<FrictionDigest> {
  return frictionDigest(await fetchFrictionReport(config, days));
}
