// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_belt_pluck.h"

#include "ui_belt_gap_gauge.h"
#include "ui_belt_path_names.h"
#include "ui_frequency_response_chart.h"

#include "belt_dsp_probe.h"
#include "belt_pluck_gate.h"
#include "live_sweep_preview.h"
#include "lvgl/lvgl.h"
#include "platform_capabilities.h"
#include "screensaver_cpu_clock.h"
#include "settings_manager.h"
#include "theme_manager.h"
#include "ui/ui_widget_helpers.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace helix::ui {

using helix::calibration::BeltPluckRun;
using helix::calibration::PluckBelt;
using helix::calibration::PluckChip;
using helix::calibration::PluckPhase;
using helix::calibration::PluckRunSnapshot;
using helix::calibration::SeriesDrop;
using helix::calibration::SeriesVerdict;

namespace {

constexpr std::array<const char*, helix::calibration::kPluckChipsShown> kChipTextNames{
    "bp_chip_0_text", "bp_chip_1_text", "bp_chip_2_text", "bp_chip_3_text",
    "bp_chip_4_text", "bp_chip_5_text", "bp_chip_6_text", "bp_chip_7_text"};
constexpr std::array<const char*, helix::calibration::kPluckChipsShown> kChipKindNames{
    "bp_chip_0_kind", "bp_chip_1_kind", "bp_chip_2_kind", "bp_chip_3_kind",
    "bp_chip_4_kind", "bp_chip_5_kind", "bp_chip_6_kind", "bp_chip_7_kind"};

/// The gap gauge's ends, in Hz either way.
constexpr float kGaugeRangeHz = 8.0f;

void set_text(helix::Subject& subject, char* buf, size_t size, const std::string& text) {
    size_t len = text.size();
    if (len >= size) {
        spdlog::warn("[BeltPluck] text cut to {} bytes: {}", size - 1, text);
        // Cut before a whole character, never inside a UTF-8 sequence.
        len = size - 1;
        while (len > 0 && (static_cast<unsigned char>(text[len]) & 0xC0) == 0x80) {
            --len;
        }
    }
    std::memcpy(buf, text.data(), len);
    buf[len] = '\0';
    lv_subject_set_string(&subject, buf);
}

} // namespace

std::string pluck_belt_title(PluckBelt belt, helix::calibration::BeltLayout layout) {
    const bool a = belt == PluckBelt::A;
    if (layout == helix::calibration::BeltLayout::UNSET) {
        return a ? lv_tr("BELT A") : lv_tr("BELT B");
    }
    const auto name = helix::ui::belt_path_name(
        a ? helix::calibration::BeltPath::PATH_A : helix::calibration::BeltPath::PATH_B, layout);
    return fmt::format(fmt::runtime(a ? lv_tr("BELT A · {}") : lv_tr("BELT B · {}")), name.title);
}

std::string pluck_advice(const helix::calibration::PluckComparison& c) {
    if (!c.tighten) {
        return lv_tr("Matched");
    }
    const bool a = *c.tighten == PluckBelt::A;
    if (c.confirm_first) {
        return a ? lv_tr("Belt A reads far lower. Pluck both belts again at the same spot to "
                         "confirm before turning anything")
                 : lv_tr("Belt B reads far lower. Pluck both belts again at the same spot to "
                         "confirm before turning anything");
    }
    if (c.verdict == helix::calibration::BeltVerdict::CLOSE) {
        return a ? lv_tr("Tighten belt A a little, then pluck A again")
                 : lv_tr("Tighten belt B a little, then pluck B again");
    }
    return a ? lv_tr("Tighten belt A, then pluck A again")
             : lv_tr("Tighten belt B, then pluck B again");
}

PluckChipView pluck_chip_view(const PluckChip& chip) {
    switch (chip.kind) {
    case PluckChip::Kind::KEPT:
        return {fmt::format("{:.1f}", chip.frequency_hz), 1};
    case PluckChip::Kind::OLDER:
        return {fmt::format("{:.1f}", chip.frequency_hz), 2};
    case PluckChip::Kind::LEFT_OUT:
        return {fmt::format("{:.1f}", chip.frequency_hz), 3};
    case PluckChip::Kind::KNOCK:
        return {lv_tr("knock"), 4};
    case PluckChip::Kind::TOO_SOFT:
        return {lv_tr("soft"), 5};
    case PluckChip::Kind::NO_TONE:
        return {lv_tr("no tone"), 6};
    }
    return {};
}

BeltPluckController::BeltPluckController(std::function<uint64_t()> cpu_clock_ns)
    : cpu_clock_ns_(cpu_clock_ns ? std::move(cpu_clock_ns)
                                 : std::function<uint64_t()>(read_thread_cpu_ns)) {}

BeltPluckController::~BeltPluckController() {
    stop();
}

void BeltPluckController::set_preparing(bool on) {
    if (subjects_initialized_) {
        lv_subject_set_int(&preparing_subject_, on ? 1 : 0);
    }
}

void BeltPluckController::init_subjects() {
    if (subjects_initialized_) {
        return;
    }
    UI_MANAGED_SUBJECT_INT(phase_subject_, 0, "bp_phase", subjects_);
    UI_MANAGED_SUBJECT_INT(preparing_subject_, 0, "bp_preparing", subjects_);
    UI_MANAGED_SUBJECT_INT(heard_subject_, 0, "bp_heard", subjects_);
    UI_MANAGED_SUBJECT_INT(quiet_pct_subject_, 0, "bp_quiet_pct", subjects_);
    UI_MANAGED_SUBJECT_INT(taps_subject_, 0, "bp_taps", subjects_);
    UI_MANAGED_SUBJECT_INT(has_hum_subject_, 0, "bp_has_hum", subjects_);
    UI_MANAGED_SUBJECT_STRING(hum_subject_, hum_buf_, "", "bp_hum", subjects_);
    UI_MANAGED_SUBJECT_STRING(belt_title_subject_, belt_title_buf_, "", "bp_belt_title", subjects_);
    UI_MANAGED_SUBJECT_STRING(reading_subject_, reading_buf_, "--", "bp_reading", subjects_);
    UI_MANAGED_SUBJECT_STRING(reading_note_subject_, reading_note_buf_, "", "bp_reading_note",
                              subjects_);
    for (size_t i = 0; i < kChipTextNames.size(); ++i) {
        UI_MANAGED_SUBJECT_STRING_N(chip_text_subjects_[i], chip_text_bufs_[i].data(),
                                    chip_text_bufs_[i].size(), "", kChipTextNames[i], subjects_);
        UI_MANAGED_SUBJECT_INT(chip_kind_subjects_[i], 0, kChipKindNames[i], subjects_);
    }
    UI_MANAGED_SUBJECT_STRING(listen_hint_subject_, listen_hint_buf_, "", "bp_listen_hint",
                              subjects_);
    UI_MANAGED_SUBJECT_STRING(listen_status_subject_, listen_status_buf_, "", "bp_listen_status",
                              subjects_);
    UI_MANAGED_SUBJECT_STRING(next_text_subject_, next_text_buf_, "", "bp_next_text", subjects_);
    UI_MANAGED_SUBJECT_INT(can_next_subject_, 0, "bp_can_next", subjects_);
    UI_MANAGED_SUBJECT_STRING(a_hz_subject_, a_hz_buf_, "--", "bp_a_hz", subjects_);
    UI_MANAGED_SUBJECT_STRING(b_hz_subject_, b_hz_buf_, "--", "bp_b_hz", subjects_);
    UI_MANAGED_SUBJECT_STRING(gap_subject_, gap_buf_, "", "bp_gap", subjects_);
    UI_MANAGED_SUBJECT_INT(verdict_subject_, 0, "bp_verdict", subjects_);
    UI_MANAGED_SUBJECT_STRING(advice_subject_, advice_buf_, "", "bp_advice", subjects_);
    subjects_initialized_ = true;
}

void BeltPluckController::deinit_subjects() {
    if (subjects_initialized_) {
        subjects_.deinit_all();
        subjects_initialized_ = false;
    }
}

void BeltPluckController::attach(lv_obj_t* view_root) {
    detach();
    if (!view_root) {
        return;
    }
    // required-names: belt_pluck_view
    chart_host_ = helix::ui::find_required(view_root, "bp_chart_host", "BeltPluck");
    // required-names: belt_pluck_view
    gauge_ = helix::ui::find_required(view_root, "bp_gauge", "BeltPluck");
}

void BeltPluckController::detach() {
    if (chart_) {
        ui_frequency_response_chart_destroy(chart_);
        chart_ = nullptr;
        chart_series_ = -1;
    }
    chart_host_ = nullptr;
    gauge_ = nullptr;
}

bool BeltPluckController::start(const std::string& socket_path, const std::string& accel_chip,
                                std::unique_ptr<helix::calibration::IAccelBatchSource> source) {
    stop();
    {
        std::lock_guard<std::mutex> lock(run_mutex_);
        run_ = std::make_unique<BeltPluckRun>();
        run_->set_read_clock(cpu_clock_ns_);
        probed_ = false;
        slow_in_a_row_ = 0;
        too_slow_ = false;
        published_seq_ = 0;
        next_seq_ = 0;
        compared_ = false;
        publish(run_->snapshot(), ++next_seq_);
    }
    source_ = source ? std::move(source) : helix::calibration::make_pluck_batch_source();
    if (!source_) {
        return false;
    }
    // The batch callback is not lifetime_.bg_cb: that defers the whole body to the
    // LVGL thread, which would put every pluck read there. stop() joins the
    // source's thread on every exit path instead.
    const bool ok = source_->start(
        socket_path, accel_chip,
        [this](const helix::calibration::AccelBatch& batch) { on_batch_bg(batch); },
        [this](const std::string& message) {
            spdlog::warn("[BeltPluck] stream error: {}", message);
            lifetime_.token().defer("BeltPluck::stream_error", [this, message]() {
                if (on_error_) {
                    on_error_(message);
                }
            });
        });
    if (!ok) {
        source_.reset();
        return false;
    }
    spdlog::info("[BeltPluck] listening on '{}' via {}", accel_chip, socket_path);
    return true;
}

void BeltPluckController::stop() {
    if (source_) {
        source_->stop();
        source_.reset();
    }
    lifetime_.invalidate();
    std::lock_guard<std::mutex> lock(run_mutex_);
    run_.reset();
}

void BeltPluckController::report_measured(double read_ms, bool too_slow) {
    lifetime_.token().defer("BeltPluck::measured", [this, read_ms, too_slow]() {
        if (on_measured_) {
            on_measured_(read_ms, too_slow);
        }
    });
}

void BeltPluckController::on_batch_bg(const helix::calibration::AccelBatch& batch) {
    if (too_slow_) {
        return;
    }
    const double budget = read_budget_ms_.load();
    if (!probed_) {
        // Timed reads on this board before the first is needed, off the LVGL thread,
        // in CPU time: the budget is a share of a core, not of the wall clock.
        probed_ = true;
        double fastest = 0.0;
        for (int i = 0; i < kProbeReads; ++i) {
            const double ms = helix::calibration::timed_probe_read_ms(cpu_clock_ns_);
            fastest = i == 0 ? ms : std::min(fastest, ms);
        }
        too_slow_ = pluck_read_too_slow(fastest, budget);
        report_measured(fastest, too_slow_);
        if (too_slow_) {
            return;
        }
    }
    PluckRunSnapshot snap;
    uint64_t seq = 0;
    {
        std::lock_guard<std::mutex> lock(run_mutex_);
        if (!run_ || !source_) {
            return;
        }
        const bool changed = run_->push(batch, source_->sample_rate_hz());
        // Only the pluck reads count: learning the background or the toolhead is a
        // one-off a session waits for.
        for (const double ms : run_->take_read_ms()) {
            slow_in_a_row_ = pluck_read_too_slow(ms, budget) ? slow_in_a_row_ + 1 : 0;
            if (slow_in_a_row_ > kSlowReadsAllowed) {
                spdlog::warn("[BeltPluck] {} reads in a row over the {:.0f} ms budget, the "
                             "last {:.0f} ms; this board is too slow to listen live",
                             slow_in_a_row_, budget, ms);
                too_slow_ = true;
                report_measured(ms, true);
                return;
            }
        }
        if (!changed) {
            return;
        }
        snap = run_->snapshot();
        seq = ++next_seq_;
    }
    // LifetimeToken::defer is safe off the LVGL thread; lifetime_.defer is not.
    lifetime_.token().defer("BeltPluck::publish",
                            [this, snap = std::move(snap), seq]() { publish(snap, seq); });
}

void BeltPluckController::act(const std::function<void(BeltPluckRun&)>& action) {
    PluckRunSnapshot snap;
    uint64_t seq = 0;
    {
        std::lock_guard<std::mutex> lock(run_mutex_);
        if (!run_) {
            return;
        }
        action(*run_);
        snap = run_->snapshot();
        seq = ++next_seq_;
    }
    publish(snap, seq);
}

void BeltPluckController::skip_taps() {
    act([](BeltPluckRun& run) { run.skip_taps(); });
}

void BeltPluckController::next() {
    act([](BeltPluckRun& run) { run.next(); });
}

void BeltPluckController::restart_belt() {
    act([](BeltPluckRun& run) { run.restart_belt(); });
}

void BeltPluckController::repluck(PluckBelt belt) {
    act([belt](BeltPluckRun& run) { run.repluck(belt); });
}

void BeltPluckController::publish(const PluckRunSnapshot& snap, uint64_t seq) {
    if (!subjects_initialized_ || seq < published_seq_) {
        return;
    }
    published_seq_ = seq;
    lv_subject_set_int(&phase_subject_, static_cast<int>(snap.phase));
    lv_subject_set_int(&quiet_pct_subject_,
                       static_cast<int>(std::lround(snap.quiet_progress * 100.0f)));
    lv_subject_set_int(&taps_subject_, snap.taps_heard);

    lv_subject_set_int(&has_hum_subject_, snap.hum_hz.empty() ? 0 : 1);
    if (!snap.hum_hz.empty()) {
        set_text(hum_subject_, hum_buf_, sizeof(hum_buf_),
                 fmt::format(fmt::runtime(lv_tr("A steady hum at {:.0f} Hz sits on the belts' "
                                                "note (a fan?). Turn fans off for the clearest "
                                                "reading.")),
                             snap.hum_hz.front()));
    }

    const bool a = snap.phase == PluckPhase::BELT_A;
    set_text(belt_title_subject_, belt_title_buf_, sizeof(belt_title_buf_),
             pluck_belt_title(a ? PluckBelt::A : PluckBelt::B,
                              helix::calibration::belt_layout_from_int(
                                  SettingsManager::instance().get_belt_layout())));
    lv_subject_set_int(&heard_subject_, static_cast<int>(snap.heard));
    const bool reads = snap.reading.verdict == SeriesVerdict::GOOD;
    set_text(reading_subject_, reading_buf_, sizeof(reading_buf_),
             reads ? fmt::format("{:.1f} Hz", snap.reading.frequency_hz) : std::string("--"));
    std::string note;
    if (reads) {
        note = fmt::format(fmt::runtime(lv_tr("{} plucks agree, {} heard")), snap.reading.used,
                           snap.heard);
    } else if (snap.heard == 0) {
        note = lv_tr("Pluck the belt and let it ring");
    } else {
        note = fmt::format(fmt::runtime(lv_tr("{} heard, 3 must agree")), snap.heard);
    }
    set_text(reading_note_subject_, reading_note_buf_, sizeof(reading_note_buf_), note);

    for (size_t i = 0; i < chip_text_subjects_.size(); ++i) {
        const PluckChipView view =
            i < snap.chips.size() ? pluck_chip_view(snap.chips[i]) : PluckChipView{};
        set_text(chip_text_subjects_[i], chip_text_bufs_[i].data(), chip_text_bufs_[i].size(),
                 view.text);
        lv_subject_set_int(&chip_kind_subjects_[i], view.kind);
    }

    std::string hint;
    for (const auto& chip : snap.chips) {
        if (chip.kind == PluckChip::Kind::LEFT_OUT) {
            hint = fmt::format(fmt::runtime(lv_tr("{:.1f} Hz left out: far from the other "
                                                  "plucks")),
                               chip.frequency_hz);
        }
    }
    if (snap.reading.verdict == SeriesVerdict::SPREAD ||
        snap.reading.verdict == SeriesVerdict::SPANS) {
        hint = lv_tr("The plucks disagree. Pluck at the same spot each time.");
    }
    set_text(listen_hint_subject_, listen_hint_buf_, sizeof(listen_hint_buf_), hint);

    set_text(listen_status_subject_, listen_status_buf_, sizeof(listen_status_buf_),
             reads ? lv_tr("Pluck again to firm it up") : lv_tr("Listening"));
    const bool to_compare = !a || snap.belt_b_hz > 0.0f;
    set_text(next_text_subject_, next_text_buf_, sizeof(next_text_buf_),
             to_compare ? lv_tr("Compare") : lv_tr("Next: belt B"));
    lv_subject_set_int(&can_next_subject_, reads ? 1 : 0);

    auto hz = [](float f) { return f > 0.0f ? fmt::format("{:.1f}", f) : std::string("--"); };
    set_text(a_hz_subject_, a_hz_buf_, sizeof(a_hz_buf_), hz(snap.belt_a_hz));
    set_text(b_hz_subject_, b_hz_buf_, sizeof(b_hz_buf_), hz(snap.belt_b_hz));
    if (snap.comparison) {
        const auto& c = *snap.comparison;
        lv_subject_set_int(&verdict_subject_, static_cast<int>(c.verdict));
        set_text(gap_subject_, gap_buf_, sizeof(gap_buf_),
                 fmt::format(fmt::runtime(lv_tr("{:.1f} Hz apart")), std::fabs(c.gap_hz)));
        set_text(advice_subject_, advice_buf_, sizeof(advice_buf_), pluck_advice(c));
        if (gauge_) {
            ui_belt_gap_gauge_set(gauge_, c.gap_hz, std::nullopt,
                                  helix::calibration::kPluckMatchedHz, kGaugeRangeHz);
        }
    }
    publish_chart(snap);
    const bool compared = snap.comparison.has_value();
    if (compared && !compared_ && on_compared_) {
        on_compared_(*snap.comparison);
    }
    compared_ = compared;
}

void BeltPluckController::publish_chart(const PluckRunSnapshot& snap) {
    if (!chart_host_) {
        return;
    }
    if (snap.spectrum_hz.empty()) {
        // A belt not yet plucked: no earlier belt's curve.
        if (chart_) {
            ui_frequency_response_chart_clear(chart_);
            ui_frequency_response_chart_clear_peak(chart_, chart_series_);
        }
        return;
    }
    if (!chart_) {
        const auto tier = PlatformCapabilities::detect().tier;
        if (tier == helix::PlatformTier::EMBEDDED) {
            return;
        }
        chart_ = ui_frequency_response_chart_create(chart_host_);
        if (!chart_) {
            return;
        }
        ui_frequency_response_chart_configure_for_platform(chart_, tier);
        ui_frequency_response_chart_set_y_labels_visible(chart_, false);
        ui_frequency_response_chart_set_peak_labels(chart_, true);
        chart_series_ = ui_frequency_response_chart_add_series(chart_, "Last pluck",
                                                               theme_manager_get_color("primary"));
    }
    ui_frequency_response_chart_set_freq_range(chart_, snap.spectrum_hz.front(),
                                               snap.spectrum_hz.back());
    ui_frequency_response_chart_set_amplitude_range(chart_, 0.0f, 1.05f);
    ui_frequency_response_chart_set_data(chart_, chart_series_, snap.spectrum_hz.data(),
                                         snap.spectrum_level.data(), snap.spectrum_hz.size());
    if (snap.last_pluck_hz > 0.0f) {
        const auto it =
            std::lower_bound(snap.spectrum_hz.begin(), snap.spectrum_hz.end(), snap.last_pluck_hz);
        const size_t k = std::min(static_cast<size_t>(it - snap.spectrum_hz.begin()),
                                  snap.spectrum_level.size() - 1);
        ui_frequency_response_chart_mark_peak(chart_, chart_series_, snap.last_pluck_hz,
                                              snap.spectrum_level[k]);
    } else {
        ui_frequency_response_chart_clear_peak(chart_, chart_series_);
    }
}

} // namespace helix::ui
