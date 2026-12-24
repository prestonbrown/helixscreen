// SPDX-License-Identifier: GPL-3.0-or-later

#include "skew_ring_session.h"

#include "json_utils.h"

#include <algorithm>
#include <utility>

#include "hv/json.hpp"

namespace helix::skew_ring {

namespace {

using nlohmann::json;

Direction direction_of(size_t index) {
    return static_cast<Direction>(index % kDirections);
}

Side side_of(size_t index) {
    return static_cast<Side>(index / kDirections);
}

/// The measuring number of a side's spot in one direction.
size_t index_of(Side side, size_t direction) {
    return static_cast<size_t>(side) * kDirections + direction;
}

size_t wanted_of(const Spot& spot) {
    const size_t taken = spot.readings_mm.size();
    if (taken < kReadingsWanted) {
        return kReadingsWanted - taken;
    }
    return taken < kMostReadings && worth_repeating(spot) ? 1 : 0;
}

/// One spot's readings; nullopt unless each is a number this spot could have accepted.
std::optional<Spot> spot_from_json(const json& j, int ring_mm, Side side) {
    if (!j.is_array() || j.size() > kMostReadings) {
        return std::nullopt;
    }
    Spot spot;
    for (const auto& value : j) {
        const auto mm = json_util::read_scalar<double>(value);
        if (!mm || check_reading(ring_mm, side, *mm) != ReadingCheck::Ok) {
            return std::nullopt;
        }
        spot.readings_mm.push_back(*mm);
    }
    return spot;
}

} // namespace

Session::Session(int ring_mm) {
    readings_.ring_mm = ring_mm;
}

Spot& Session::spot(size_t index) {
    return readings_.at(direction_of(index), side_of(index));
}

const Spot& Session::spot(size_t index) const {
    return readings_.at(direction_of(index), side_of(index));
}

Direction Session::direction() const {
    return direction_of(index_);
}

Side Session::side() const {
    return side_of(index_);
}

double Session::nominal() const {
    return nominal_mm(readings_.ring_mm, side());
}

const std::vector<double>& Session::readings() const {
    return spot(index_).readings_mm;
}

const std::vector<double>& Session::earlier_readings() const {
    static const std::vector<double> kNone;
    return set_aside_ ? (*set_aside_)[index_].readings_mm : kNone;
}

size_t Session::wanted() const {
    return wanted_of(spot(index_));
}

Another Session::another() const {
    if (wanted() == 0) {
        return Another::None;
    }
    if (readings().size() >= kReadingsWanted) {
        return Another::Spread;
    }
    if (earlier_readings().empty()) {
        return Another::None;
    }
    // Odd walls ask for both spots of a direction, a contradiction for one side only.
    const size_t across = (index_ + kDirections) % kSpots;
    return (*set_aside_)[across].readings_mm.empty() ? Another::Contradiction : Another::Walls;
}

bool Session::done() const {
    for (size_t i = 0; i < kSpots; ++i) {
        if (wanted_of(spot(i)) != 0) {
            return false;
        }
    }
    return true;
}

std::optional<Result> Session::result() const {
    return done() ? solve(readings_) : std::nullopt;
}

bool Session::uneven() const {
    const auto solved = result();
    if (!set_aside_ || !solved) {
        return false;
    }
    // Odd walls on a diagonal read as skew, on a straight direction only as size.
    const bool odd_diagonal =
        solved->odd_walls == Direction::RightBack || solved->odd_walls == Direction::LeftBack;
    return odd_diagonal || !consistent(*solved);
}

ReadingCheck Session::enter(double mm) {
    const ReadingCheck check = check_reading(readings_.ring_mm, side(), mm);
    if (check != ReadingCheck::Ok) {
        return check;
    }
    Spot& current = spot(index_);
    if (wanted_of(current) == 0) {
        current.readings_mm.clear();
    }
    current.readings_mm.push_back(mm);
    if (wanted_of(current) == 0) {
        advance();
        settle();
    }
    return check;
}

void Session::clear() {
    spot(index_).readings_mm.clear();
}

bool Session::go_to(size_t index) {
    if (index > reached_) {
        return false;
    }
    index_ = index;
    return true;
}

bool Session::back() {
    return index_ > 0 && go_to(index_ - 1);
}

bool Session::forward() {
    return go_to(index_ + 1);
}

void Session::move_to(size_t index) {
    index_ = index;
    reached_ = std::max(reached_, index);
}

void Session::advance() {
    // The next spot after this one that wants a reading, else the first one anywhere.
    for (size_t step = 1; step < kSpots; ++step) {
        const size_t next = (index_ + step) % kSpots;
        if (wanted_of(spot(next)) != 0) {
            move_to(next);
            return;
        }
    }
}

void Session::settle() {
    const auto solved = result();
    if (set_aside_ || !solved || (consistent(*solved) && !solved->odd_walls)) {
        return;
    }
    std::vector<size_t> again;
    if (solved->odd_walls) {
        const auto d = static_cast<size_t>(*solved->odd_walls);
        again = {index_of(Side::Outside, d), index_of(Side::Inside, d)};
    } else {
        for (size_t d = 0; d < kDirections; ++d) {
            again.push_back(index_of(solved->doubtful, d));
        }
    }
    set_aside_.emplace();
    for (const size_t i : again) {
        std::swap((*set_aside_)[i], spot(i));
    }
    move_to(again.front());
}

json Session::to_json() const {
    json spots = json::array();
    for (size_t i = 0; i < kSpots; ++i) {
        spots.push_back(spot(i).readings_mm);
    }
    json j = {{"version", kSessionFormatVersion},
              {"ring_mm", readings_.ring_mm},
              {"index", index_},
              {"reached", reached_},
              {"spots", spots}};
    if (set_aside_) {
        json old = json::array();
        for (const Spot& s : *set_aside_) {
            old.push_back(s.readings_mm);
        }
        j["set_aside"] = old;
    }
    return j;
}

std::optional<Session> Session::from_json(const json& j) {
    if (json_util::read_integer_field(j, "version") != kSessionFormatVersion) {
        return std::nullopt;
    }
    const auto ring = json_util::read_integer_field(j, "ring_mm");
    const auto index = json_util::read_integer_field(j, "index");
    const auto reached = json_util::read_integer_field(j, "reached");
    const json* spots = json_util::find_array(j, "spots");
    if (!ring || std::find(kRingSizesMm.begin(), kRingSizesMm.end(), *ring) == kRingSizesMm.end() ||
        !index || !reached || *index < 0 || *index > *reached ||
        *reached >= static_cast<int>(kSpots) || !spots || spots->size() != kSpots) {
        return std::nullopt;
    }

    Session session(*ring);
    session.index_ = static_cast<size_t>(*index);
    session.reached_ = static_cast<size_t>(*reached);
    for (size_t i = 0; i < kSpots; ++i) {
        const auto read = spot_from_json((*spots)[i], *ring, side_of(i));
        if (!read) {
            return std::nullopt;
        }
        session.spot(i) = *read;
    }

    if (json_util::has_member(j, "set_aside")) {
        const json* old = json_util::find_array(j, "set_aside");
        if (!old || old->size() != kSpots) {
            return std::nullopt;
        }
        std::array<Spot, kSpots> aside;
        for (size_t i = 0; i < kSpots; ++i) {
            const auto read = spot_from_json((*old)[i], *ring, side_of(i));
            if (!read) {
                return std::nullopt;
            }
            aside[i] = *read;
        }
        session.set_aside_ = aside;
    }
    return session;
}

} // namespace helix::skew_ring
