// SPDX-License-Identifier: GPL-3.0-or-later

#include "skew_ring.h"

#include <algorithm>
#include <cmath>

namespace helix::skew_ring {

namespace {

std::optional<double> middle(const Spot& spot) {
    if (spot.readings_mm.empty()) {
        return std::nullopt;
    }
    std::vector<double> sorted = spot.readings_mm;
    std::sort(sorted.begin(), sorted.end());
    const size_t half = sorted.size() / 2;
    return sorted.size() % 2 == 1 ? sorted[half] : (sorted[half - 1] + sorted[half]) / 2.0;
}

/// @p spot's readings without one slip: a reading the others outvote, agreeing among
/// themselves. The middle reading already ignores it, so it says nothing about how well
/// the rest repeat.
std::vector<double> without_slip(const Spot& spot) {
    std::vector<double> values = spot.readings_mm;
    if (values.size() < 3 || !worth_repeating(spot)) {
        return values;
    }
    std::sort(values.begin(), values.end());
    std::vector<double> low(values.begin(), values.end() - 1);
    std::vector<double> high(values.begin() + 1, values.end());
    const std::vector<double>& closer =
        low.back() - low.front() <= high.back() - high.front() ? low : high;
    return worth_repeating(Spot{closer}) ? values : closer;
}

/// The standard deviation of one reading, pooled over every spot that was read again.
double reading_sd(const Readings& readings) {
    double squares = 0.0;
    size_t freedom = 0;
    for (const auto& direction : readings.spots) {
        for (const Spot& spot : direction) {
            const std::vector<double> values = without_slip(spot);
            if (values.size() < 2) {
                continue;
            }
            double sum = 0.0;
            for (const double v : values) {
                sum += v;
            }
            const double mean = sum / static_cast<double>(values.size());
            for (const double v : values) {
                squares += (v - mean) * (v - mean);
            }
            freedom += values.size() - 1;
        }
    }
    if (freedom == 0) {
        return kAssumedReadingSdMm;
    }
    return std::max(std::sqrt(squares / static_cast<double>(freedom)), kMinReadingSdMm);
}

/// The variance of a direction's scale, from the readings behind its two spots.
double scale_variance(const Readings& readings, Direction d, double sd, double both_nominal) {
    double sum = 0.0;
    for (const Side side : {Side::Outside, Side::Inside}) {
        sum += sd * sd / static_cast<double>(readings.at(d, side).readings_mm.size());
    }
    return sum / (both_nominal * both_nominal);
}

/// How far the diagonals' average is from the straight directions'.
double mismatch_of(const std::array<double, kDirections>& v) {
    const auto at = [&v](Direction d) { return v[static_cast<size_t>(d)]; };
    return std::abs((at(Direction::RightBack) + at(Direction::LeftBack)) -
                    (at(Direction::LeftRight) + at(Direction::FrontBack))) /
           2.0;
}

/// The direction whose wall offset is furthest from the middle one of the other three, when
/// that is over kMaxWallDifferenceMm.
std::optional<Direction> odd_one(const std::array<double, kDirections>& offsets) {
    std::optional<Direction> odd;
    double most = kMaxWallDifferenceMm;
    for (size_t i = 0; i < kDirections; ++i) {
        Spot others;
        for (size_t other = 0; other < kDirections; ++other) {
            if (other != i) {
                others.readings_mm.push_back(offsets[other]);
            }
        }
        const double away = std::abs(offsets[i] - middle(others).value_or(offsets[i]));
        if (away > most) {
            most = away;
            odd = static_cast<Direction>(i);
        }
    }
    return odd;
}

} // namespace

std::optional<int> pick_ring(const tuning::PrintArea& area) {
    const double room = std::min(area.x_max - area.x_min, area.y_max - area.y_min);
    for (const int size : kRingSizesMm) {
        if (size + kTabsMm <= room) {
            return size;
        }
    }
    return std::nullopt;
}

double nominal_mm(int ring_mm, Side side) {
    return side == Side::Outside ? ring_mm : ring_mm - kWallsMm;
}

bool plausible(int ring_mm, Side side, double reading_mm) {
    const double nominal = nominal_mm(ring_mm, side);
    return std::abs(reading_mm - nominal) <= nominal * kPlausiblePercent / 100.0;
}

ReadingCheck check_reading(int ring_mm, Side side, double reading_mm) {
    constexpr double kMmPerInch = 25.4;
    const Side other_side = side == Side::Outside ? Side::Inside : Side::Outside;
    if (plausible(ring_mm, side, reading_mm)) {
        return ReadingCheck::Ok;
    }
    if (plausible(ring_mm, side, reading_mm * kMmPerInch)) {
        return ReadingCheck::Inches;
    }
    if (plausible(ring_mm, other_side, reading_mm)) {
        return ReadingCheck::OtherJaws;
    }
    for (const int ring : kRingSizesMm) {
        if (plausible(ring, side, reading_mm)) {
            return ReadingCheck::OtherRing;
        }
    }
    return ReadingCheck::Implausible;
}

bool worth_repeating(const Spot& spot) {
    if (spot.readings_mm.size() < 2) {
        return false;
    }
    const auto [low, high] = std::minmax_element(spot.readings_mm.begin(), spot.readings_mm.end());
    // Two readings exactly the limit apart differ from it by rounding in binary.
    constexpr double kRoundingMm = 1e-6;
    return *high - *low > kSpreadMm + kRoundingMm;
}

std::optional<Result> solve(const Readings& readings) {
    const double outside_nominal = nominal_mm(readings.ring_mm, Side::Outside);
    const double inside_nominal = nominal_mm(readings.ring_mm, Side::Inside);
    const double both_nominal = outside_nominal + inside_nominal;

    std::array<double, kDirections> scale{};
    std::array<double, kDirections> outsides{};
    std::array<double, kDirections> insides{};
    std::array<double, kDirections> offsets{};
    for (size_t i = 0; i < kDirections; ++i) {
        const auto d = static_cast<Direction>(i);
        const auto outside = middle(readings.at(d, Side::Outside));
        const auto inside = middle(readings.at(d, Side::Inside));
        if (!outside || !inside || !plausible(readings.ring_mm, Side::Outside, *outside) ||
            !plausible(readings.ring_mm, Side::Inside, *inside)) {
            return std::nullopt;
        }
        outsides[i] = *outside;
        insides[i] = *inside;
        // The wall offset cancels in the sum, and the scale in the weighted difference.
        scale[i] = (*outside + *inside) / both_nominal;
        offsets[i] = (*outside * inside_nominal - *inside * outside_nominal) / both_nominal;
    }

    const double right_back = scale[static_cast<size_t>(Direction::RightBack)];
    const double left_back = scale[static_cast<size_t>(Direction::LeftBack)];
    Result r;
    r.skew = 2.0 * (right_back - left_back) / (right_back + left_back);
    // The diagonals' scales are both close to 1, so the skew moves one for one with each.
    const double sd = reading_sd(readings);
    r.skew_error = std::sqrt(scale_variance(readings, Direction::RightBack, sd, both_nominal) +
                             scale_variance(readings, Direction::LeftBack, sd, both_nominal));
    r.scale_x = scale[static_cast<size_t>(Direction::LeftRight)];
    r.scale_y = scale[static_cast<size_t>(Direction::FrontBack)];
    r.mismatch = mismatch_of(scale);
    r.doubtful = mismatch_of(outsides) >= mismatch_of(insides) ? Side::Outside : Side::Inside;
    r.odd_walls = odd_one(offsets);
    for (const double offset : offsets) {
        r.wall_offset_mm += offset / static_cast<double>(kDirections);
    }
    return r;
}

bool consistent(const Result& result) {
    return result.mismatch <= kMaxMismatch;
}

bool skew_established(const Result& result) {
    return std::abs(result.skew) > 2.0 * result.skew_error && consistent(result);
}

TurnedCheck compare_turned(const Result& normal, const Result& turned) {
    return {(normal.skew - turned.skew) / 2.0, (normal.skew + turned.skew) / 2.0};
}

} // namespace helix::skew_ring
