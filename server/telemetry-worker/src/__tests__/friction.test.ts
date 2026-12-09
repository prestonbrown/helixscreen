// SPDX-License-Identifier: GPL-3.0-or-later
import { describe, it, expect } from 'vitest'
import { FRICTION_MIN_VOLUME, frictionDigest, frictionReport } from '../friction'
import { FRICTION_CLIENT } from '../usage_catalog'
import { WIZARD_STEPS } from '../schema'

const data = (rows: Record<string, unknown>[]) => ({ data: rows })
const OLD = '1.2.0-alpha.7'

/** frictionQueries' nine results, empty unless given. */
function results(over: Partial<Record<'taps' | 'disabled' | 'misses' | 'overlays' | 'dialogs' | 'wizard' | 'prints' | 'alerts' | 'camera', Record<string, unknown>[]>>) {
  const order = ['taps', 'disabled', 'misses', 'overlays', 'dialogs', 'wizard', 'prints', 'alerts', 'camera'] as const
  return order.map((k) => data(over[k] ?? []))
}

describe('frictionReport', () => {
  it('lists greyed-out controls with their keys as sent, "other" included', () => {
    const r = frictionReport(results({ disabled: [{ screen: 'controls', control: 'btn_home_all', taps: 30, devices: 4 }, { screen: 'other', control: 'other', taps: 2, devices: 1 }] }), 7)
    expect(r.disabled_taps.map((t) => `${t.screen}:${t.control}`)).toEqual(['controls:btn_home_all', 'other:other'])
  })

  it('rates taps on nothing against every tap, by distance in bucket order and by screen size', () => {
    const r = frictionReport(
      results({
        taps: [{ n_tap_count: 1000, devices: 6 }],
        misses: [
          { breakpoint: 'large', ui_scale: '120', distance_bucket: 'none', misses: 10 },
          { breakpoint: 'small', ui_scale: 'auto', distance_bucket: '8-24', misses: 30 },
          { breakpoint: 'small', ui_scale: 'auto', distance_bucket: '0-8', misses: 10 },
        ],
      }),
      7,
    )
    expect(r.touch_misses).toMatchObject({ taps: 1000, tap_devices: 6, misses: 50, rate: 0.05 })
    expect(r.touch_misses.by_distance).toEqual([
      { bucket: '0-8', misses: 10 },
      { bucket: '8-24', misses: 30 },
      { bucket: '24-48', misses: 0 },
      { bucket: '48+', misses: 0 },
      { bucket: 'none', misses: 10 },
    ])
    expect(r.touch_misses.by_size).toEqual([
      { breakpoint: 'small', ui_scale: 'auto', misses: 40 },
      { breakpoint: 'large', ui_scale: '120', misses: 10 },
    ])
  })

  it('has no miss rate without taps', () => {
    expect(frictionReport(results({}), 7).touch_misses.rate).toBeNull()
  })

  it('counts quick closes only from clients that report them, summed over their versions', () => {
    const r = frictionReport(
      results({
        overlays: [
          { name: 'tune', version: '1.2.0', opens: 10, n_bounces: 1 },
          { name: 'camera_fullscreen', version: FRICTION_CLIENT, opens: 40, n_bounces: 10 },
          { name: 'camera_fullscreen', version: '1.2.0', opens: 60, n_bounces: 20 },
          { name: 'camera_fullscreen', version: OLD, opens: 900, n_bounces: 0 },
        ],
        dialogs: [{ name: 'job_queue_modal', version: OLD, opens: 5, n_bounces: 0 }],
      }),
      7,
    )
    expect(r.bounces.overlays).toEqual([
      { name: 'camera_fullscreen', opens: 100, bounces: 30, rate: 0.3 },
      { name: 'tune', opens: 10, bounces: 1, rate: 0.1 },
    ])
    expect(r.bounces.dialogs).toEqual([])
  })

  it('walks the wizard funnel: runs reaching each step, and where unfinished runs stopped', () => {
    const r = frictionReport(
      results({
        wizard: [
          { furthest_step: 'calibration', abandoned_step: '', completed: 1, runs: 6, repeat_runs: 1, duration_sec: 1800 },
          { furthest_step: 'wifi', abandoned_step: 'wifi', completed: 0, runs: 3, repeat_runs: 0, duration_sec: 90 },
          { furthest_step: 'connection', abandoned_step: 'connection', completed: 0, runs: 1, repeat_runs: 1, duration_sec: 400 },
        ],
      }),
      7,
    )
    const step = (name: string) => r.wizard.steps.find((s) => s.step === name)!
    expect(r.wizard).toMatchObject({ runs: 10, completed: 6, completion: 0.6, repeat_runs: 2, avg_completed_sec: 300 })
    expect(r.wizard.steps.map((s) => s.step)).toEqual(WIZARD_STEPS)
    expect(step('language').reached).toBe(10)
    expect(step('wifi')).toEqual({ step: 'wifi', reached: 10, abandoned: 3 })
    expect(step('connection')).toEqual({ step: 'connection', reached: 7, abandoned: 1 })
    expect(step('printer_identify').reached).toBe(6)
  })

  it('splits first-layer cancels by a recent run of each calibration', () => {
    const r = frictionReport(
      results({
        prints: [
          {
            prints: 200, cancels: 30, first_layer: 20,
            any_recent_prints: 50, any_recent_first_layer: 2,
            coach_recent_prints: 40, coach_recent_first_layer: 1,
            pa_tower_recent_prints: 10, pa_tower_recent_first_layer: 1,
            calibration_recent_prints: 0, calibration_recent_first_layer: 0,
          },
        ],
      }),
      7,
    )
    expect(r.first_layer).toMatchObject({ prints: 200, cancels: 30, first_layer: 20, rate: 0.1 })
    expect(r.first_layer.by_recent.any).toEqual({
      recent: { prints: 50, first_layer: 2, rate: 0.04 },
      other: { prints: 150, first_layer: 18, rate: 0.12 },
    })
    expect(r.first_layer.by_recent.coach.other).toEqual({ prints: 160, first_layer: 19, rate: 19 / 160 })
    expect(r.first_layer.by_recent.calibration.recent.rate).toBeNull()
  })

  it('reads how each alert closed, most shown first, with what no button closed', () => {
    const r = frictionReport(
      results({
        alerts: [
          { alert_id: 'filament_runout', n_shown: 4, n_acted: 3, n_declined: 0, n_dismissed: 0, devices: 2 },
          { alert_id: 'door_open_before_print', n_shown: 10, n_acted: 2, n_declined: 5, n_dismissed: 1, devices: 3 },
        ],
      }),
      7,
    )
    expect(r.alerts.map((a) => [a.alert_id, a.other, a.acted_share])).toEqual([
      ['door_open_before_print', 2, 0.2],
      ['filament_runout', 1, 0.75],
    ])
  })

  it('rates camera start failures per service and over all of them', () => {
    const r = frictionReport(
      results({
        camera: [
          { service: 'ustreamer', n_starts: 30, n_start_failures: 3, n_fps_lt1: 0, n_fps_1_5: 1, n_fps_5_10: 2, n_fps_10_20: 20, n_fps_20_plus: 4, n_fallback_sec: 0, devices: 5 },
          { service: 'webrtcgo2rtc', n_starts: 10, n_start_failures: 5, n_fps_lt1: 0, n_fps_1_5: 0, n_fps_5_10: 0, n_fps_10_20: 0, n_fps_20_plus: 5, n_fallback_sec: 120, devices: 2 },
        ],
      }),
      7,
    )
    expect(r.camera).toMatchObject({ starts: 40, start_failures: 8, failure_rate: 0.2 })
    expect(r.camera.services[0]).toMatchObject({ service: 'ustreamer', failure_rate: 0.1, fps: { fps_10_20: 20, fps_20_plus: 4 } })
    expect(r.camera.services[1]).toMatchObject({ service: 'webrtcgo2rtc', fallback_sec: 120 })
  })
})

describe('frictionDigest', () => {
  const many = FRICTION_MIN_VOLUME
  const report = frictionReport(
    results({
      disabled: Array.from({ length: 8 }, (_, i) => ({ screen: 'controls', control: `btn_${i}`, taps: 80 - i, devices: 2 })),
      overlays: [
        { name: 'camera_fullscreen', version: FRICTION_CLIENT, opens: many, n_bounces: many / 4 },
        { name: 'tune', version: FRICTION_CLIENT, opens: many - 1, n_bounces: many - 1 },
      ],
      dialogs: [{ name: 'job_queue_modal', version: FRICTION_CLIENT, opens: many * 2, n_bounces: many },
        { name: 'exclude_object', version: FRICTION_CLIENT, opens: many, n_bounces: 1 }],
      wizard: [
        { furthest_step: 'wifi', abandoned_step: 'wifi', completed: 0, runs: 2 },
        { furthest_step: 'connection', abandoned_step: 'connection', completed: 0, runs: 5 },
        { furthest_step: 'calibration', abandoned_step: '', completed: 1, runs: 13 },
      ],
      camera: [
        { service: 'ustreamer', n_starts: many, n_start_failures: 2 },
        { service: 'hlsstream', n_starts: many - 1, n_start_failures: many - 1 },
        { service: 'webrtcgo2rtc', n_starts: many * 2, n_start_failures: many },
      ],
    }),
    7,
  )
  const d = frictionDigest(report)

  it('keeps the top greyed-out controls by taps', () => {
    expect(d.disabled_taps.map((t) => t.key)).toEqual(['controls:btn_0', 'controls:btn_1', 'controls:btn_2', 'controls:btn_3', 'controls:btn_4'])
  })

  it('ranks quick-close rates over overlays and dialogs opened often enough', () => {
    expect(d.bounces.map((b) => [b.name, b.kind, b.rate])).toEqual([
      ['job_queue_modal', 'dialog', 0.5],
      ['camera_fullscreen', 'overlay', 0.25],
      ['exclude_object', 'dialog', 1 / many],
    ])
  })

  it('names the step most unfinished runs stopped on', () => {
    expect(d.wizard).toEqual({ runs: 20, completion: 0.65, top_abandoned: { step: 'connection', runs: 5 } })
  })

  it('names the camera service failing most among those started often enough', () => {
    expect(d.camera.worst).toEqual({ service: 'webrtcgo2rtc', starts: many * 2, failure_rate: 0.5 })
  })

  it('names no service, step or quick close when there are none to rank', () => {
    const empty = frictionDigest(frictionReport(results({}), 7))
    expect(empty.camera.worst).toBeNull()
    expect(empty.wizard.top_abandoned).toBeNull()
    expect(empty.bounces).toEqual([])
  })
})
