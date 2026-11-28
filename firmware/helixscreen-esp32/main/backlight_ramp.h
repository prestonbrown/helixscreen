// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The backlight's off-to-on ramp, free of ESP-IDF so the host suite tests it. Not
// thread-safe: board_display.c holds one lock around each call and the duty write
// that follows it, so a tick can never write a level a newer set has replaced.
//
// Raising the backlight a long way in one step draws a current surge that dips the
// board's 5V far enough to drop the USB serial bridge. A set that raises the duty by
// more than the caller's min_rise starts a ramp of BACKLIGHT_RAMP_STEPS equal steps
// from the current duty, the first applied at once and one more per tick. Every other
// set (a lower level, or a small rise) is applied at once and ends any ramp, so a dim
// or sleep that lands mid-ramp wins.

#include <stdbool.h>
#include <stdint.h>

#define BACKLIGHT_RAMP_STEPS 10u

typedef struct {
    uint32_t duty;   // the duty last written to the channel
    uint32_t target; // where the ramp ends
    uint32_t step;
    bool ramping;
} backlight_ramp;

// Takes a new level and returns the duty to write now. Ramping afterwards means the
// caller ticks it until it is not.
static inline uint32_t backlight_ramp_set(backlight_ramp* r, uint32_t target, uint32_t min_rise) {
    r->ramping = false;
    if (target > r->duty && target - r->duty > min_rise) {
        r->target = target;
        r->step = (target - r->duty + BACKLIGHT_RAMP_STEPS - 1) / BACKLIGHT_RAMP_STEPS;
        r->duty += r->step;
        r->ramping = r->duty < target;
    } else {
        r->duty = target;
    }
    return r->duty;
}

// One ramp tick: true with the duty to write, or false when no ramp is running (a
// tick a newer set has overtaken).
static inline bool backlight_ramp_tick(backlight_ramp* r, uint32_t* duty) {
    if (!r->ramping) {
        return false;
    }
    uint32_t next = r->duty + r->step;
    if (next >= r->target) {
        next = r->target;
        r->ramping = false;
    }
    r->duty = next;
    *duty = next;
    return true;
}
