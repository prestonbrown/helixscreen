// SPDX-License-Identifier: GPL-3.0-or-later

#if HELIX_ENABLE_SCREENSAVER

#include "screensaver_aqua.h"

#include "platform_capabilities.h"
#include "screensaver_print_colors.h"

#include <string>

namespace helix::ui {

namespace {

/// The date or print line: a little dimmer than the digits in the rings.
constexpr Rgb LINE_COLOR{200, 206, 212};

} // namespace

void AquaScreensaver::draw_clock_text(const std::vector<DirtyRect>& under,
                                      std::vector<DirtyRect>& dirty) {
    // "ETA 9:41 PM · 1h 12m left" while a print runs, else "October 21, 2019 · Monday".
    const ClockLines& lines = clock_lines_now();
    if (lines.first.empty() || lines.second.empty()) {
        text_.assign(lines.first.empty() ? lines.second : lines.first);
    } else {
        text_.assign(lines.first).append(" · ").append(lines.second);
    }
    const DirtyRect& box = sim_.clock_layout().text;
    if (text_ != line_.text() || !(box == line_.box())) {
        // The old line comes off by putting back the water saved under it.
        FrameTarget frame = canvas().frame();
        sim_.restore(frame, line_.box(), dirty);
    }
    line_.draw(canvas(), text_, box, print_state_color(clock_reading().mode, LINE_COLOR), LV_OPA_90,
               LV_TEXT_ALIGN_CENTER, under, dirty);

    // The rings read the time of day, so AM/PM sits with them, in the top ring.
    const ClockReading& reading = clock_reading();
    const std::string meridiem = clock_meridiem_text(reading.time.meridiem);
    const DirtyRect& mbox = sim_.clock_layout().meridiem;
    // A drift step has already put back the water under the old place; restoring the old box
    // again would cut into the ring drawn at the new one.
    if (meridiem != meridiem_.text()) {
        FrameTarget frame = canvas().frame();
        sim_.restore(frame, meridiem_.box(), dirty);
    }
    meridiem_.draw(canvas(), meridiem, mbox, print_state_color(reading.mode, LINE_COLOR), LV_OPA_90,
                   LV_TEXT_ALIGN_CENTER, under, dirty);
}

void AquaScreensaver::on_threads(size_t threads) {
    sim_.set_lanes(threads, helix::PlatformCapabilities::cached().fast_cpus);
}

void AquaScreensaver::reset_clock_text() {
    line_.reset();
    meridiem_.reset();
    std::string().swap(text_);
}

} // namespace helix::ui

#endif // HELIX_ENABLE_SCREENSAVER
