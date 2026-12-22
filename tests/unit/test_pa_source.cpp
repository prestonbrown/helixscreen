// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Which source set the pressure advance now running: a label is claimed only by a K that
// equals the live one.
#include "pa_source.h"

#include "../catch_amalgamated.hpp"

using namespace helix::pa_source;

namespace {

Inputs everything_at(float live) {
    Inputs in;
    in.live_k = live;
    in.lane_k = 0.045f;
    in.lane_label = "Lane 2";
    in.filament_k = 0.04f;
    in.material_k = 0.03f;
    in.material = "PLA";
    in.config_k = 0.02f;
    return in;
}

} // namespace

TEST_CASE("the live K names the first source that holds it", "[pa_source]") {
    CHECK(classify(everything_at(0.045f)).kind == Kind::Lane);
    CHECK(classify(everything_at(0.04f)).kind == Kind::Filament);
    CHECK(classify(everything_at(0.03f)).kind == Kind::Material);
    CHECK(classify(everything_at(0.02f)).kind == Kind::Config);
    CHECK(classify(everything_at(0.0333f)).kind == Kind::ByHand);

    // Lane and filament holding one K: the lane keeps the label, as it wins the decision.
    Inputs same = everything_at(0.045f);
    same.filament_k = 0.045f;
    CHECK(classify(same).kind == Kind::Lane);
}

TEST_CASE("the filament's K outranks the material's it ties with", "[pa_source]") {
    // A Spoolman filament K is applied ahead of the material default, so a tie is the filament's.
    Inputs in = everything_at(0.03f);
    in.filament_k = 0.03f;
    CHECK(classify(in).kind == Kind::Filament);
    CHECK(source_label(classify(in)) == "From the filament");
}

TEST_CASE("a K one editor step away is not the source's", "[pa_source]") {
    CHECK(classify(everything_at(0.0451f)).kind == Kind::ByHand);
    CHECK(classify(everything_at(0.04504f)).kind == Kind::Lane);
}

TEST_CASE("a printing job that sets pressure advance owns it", "[pa_source]") {
    Inputs in = everything_at(0.045f);
    in.job_sets_pa = true;
    CHECK(classify(in).kind == Kind::Lane); // not printing: the file has not taken over
    in.printing = true;
    CHECK(classify(in).kind == Kind::PrintFile);
    in.job_sets_pa = false;
    CHECK(classify(in).kind == Kind::Lane);
    in.job_sets_pa.reset();
    CHECK(classify(in).kind == Kind::Lane);
}

TEST_CASE("a source with no K never claims one", "[pa_source]") {
    Inputs in;
    in.live_k = 0.0f;
    in.config_k = 0.02f;
    CHECK(classify(in).kind == Kind::ByHand);
}

TEST_CASE("a K nothing claims is by hand only when the other sources are known", "[pa_source]") {
    Inputs in = everything_at(0.0333f);
    in.printing = true;
    in.job_sets_pa = false;
    CHECK(classify(in).kind == Kind::ByHand);

    SECTION("a print whose file has not been read") {
        in.job_sets_pa.reset();
        CHECK(classify(in).kind == Kind::Unknown);
        CHECK(source_label(classify(in)).empty());
        in.printing = false; // no job, so no file to know about
        CHECK(classify(in).kind == Kind::ByHand);
    }
    SECTION("a config that has not been read") {
        in.config_k.reset();
        CHECK(classify(in).kind == Kind::Unknown);
        in.live_k = 0.045f; // a K that matches still names its source
        CHECK(classify(in).kind == Kind::Lane);
    }
}

TEST_CASE("a source line names the lane and the material", "[pa_source]") {
    CHECK(source_label(classify(everything_at(0.045f))) == "From Lane 2");
    CHECK(source_label(classify(everything_at(0.03f))) == "From PLA");
    CHECK(source_label(classify(everything_at(0.04f))) == "From the filament");
    CHECK(source_label(classify(everything_at(0.02f))) == "Printer default");
    CHECK(source_label(classify(everything_at(0.9f))) == "Set by hand");
    Inputs file = everything_at(0.045f);
    file.printing = true;
    file.job_sets_pa = true;
    CHECK(source_label(classify(file)) == "From the print file");
}
