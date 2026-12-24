// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "web_setup_zoffset.h"

#include "ui_settings_material_z_offset.h"

#include "app_globals.h"
#include "config.h"
#include "json_utils.h"
#include "material_z_offset_state.h"
#include "platform_info.h"
#include "printer_discovery.h"
#include "printer_state.h"
#include "web_setup_settings.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <tuple>

#include "hv/json.hpp"

namespace helix::web_setup {

namespace {

constexpr const char* kPage = "material_z_offset_overlay";

SetupReply json_reply(int status, const nlohmann::json& body) {
    return {status, json_util::safe_dump(body)};
}

const char* status_name(int status) {
    switch (status) {
    case 1:
        return "needs_setup";
    case 2:
        return "ready";
    default:
        return "none";
    }
}

/// The row a material's value sits in on the page ("row_zoffset_pla").
std::string row_name(std::string material) {
    for (char& c : material) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return "row_zoffset_" + material;
}

double mm_of(int microns) {
    return microns / 1000.0;
}

/// The printer can take a save now: storage ready and its table read since it connected.
bool ready(const ZOffsetEndpoint::Env& env) {
    return env.status() == 2 && (!env.table_loaded || env.table_loaded());
}

} // namespace

ZOffsetEndpoint::ZOffsetEndpoint(Env env) : env_(std::move(env)) {}

SetupReply ZOffsetEndpoint::handle(SetupRoute route, const std::string& body) {
    switch (route) {
    case SetupRoute::GetZOffset:
        return get();
    case SetupRoute::ApplyZOffset:
        return apply(body);
    case SetupRoute::RevertZOffset:
        return revert();
    default:
        return {404, {}};
    }
}

void ZOffsetEndpoint::forget() {
    revert_.reset();
    // Saves already queued finish into the old flight, which nothing reads.
    flight_ = std::make_shared<Flight>();
}

SetupReply ZOffsetEndpoint::get() const {
    const int status = env_.status();
    // The page's own words for what it shows, in the screen's language.
    auto text = [this](const char* node) {
        const auto t = xml_node_text(env_.read_xml, kPage, node);
        return t ? env_.translate(*t) : std::string();
    };
    std::map<std::string, XmlSettingRow> rows;
    std::string title;
    for (XmlSettingRow& r : scan_page_rows(env_.read_xml, kPage)) {
        title = r.section;
        rows[r.row] = std::move(r);
    }
    auto label = [this, &rows](const std::string& row, const std::string& fallback) {
        const auto it = rows.find(row);
        return env_.translate(it == rows.end() ? fallback : it->second.label);
    };
    auto description = [this, &rows](const std::string& row) {
        const auto it = rows.find(row);
        return it == rows.end() || it->second.description.empty()
                   ? std::string()
                   : env_.translate(it->second.description);
    };

    // What the screen shows instead of the rows: its setup steps. The install and the
    // update ask for a confirmation and restart Klipper, so they stay on the screen.
    nlohmann::json setup = nlohmann::json::array();
    if (status == 0 && !(env_.firmware_supervised && env_.firmware_supervised())) {
        setup.push_back({{"text", text("step_install")}});
    } else if (status == 1) {
        setup.push_back({{"text", text("update_card")}});
    }
    if (env_.later_steps) {
        const auto [print_start, slicer, managed] = env_.later_steps();
        if (managed) {
            setup.push_back({{"text", text("step_managed")}, {"code", env_.managed_line}});
        }
        if (print_start) {
            setup.push_back({{"text", text("step_print_start")}, {"code", env_.macro_line}});
        }
        if (slicer) {
            setup.push_back({{"text", text("step_slicer")}, {"code", env_.slicer_line}});
        }
    }

    nlohmann::json materials = nlohmann::json::array();
    if (status == 2) {
        for (const std::string& m : env_.materials()) {
            const auto stored = env_.stored_microns(m);
            // Applied as stored even outside today's bound; flagged so it is entered again.
            const bool out_of_range = stored && !settings::zoffset_in_range(*stored);
            materials.push_back(
                {{"material", m},
                 {"label", label(row_name(m), m == "DEFAULT" ? "Any other material" : m)},
                 {"note", env_.note(m)},
                 {"offset_mm", stored ? nlohmann::json(mm_of(*stored)) : nlohmann::json(nullptr)},
                 {"out_of_range", out_of_range}});
        }
    }
    nlohmann::json results = nlohmann::json::array();
    for (const auto& [material, ok, message] : flight_->results) {
        results.push_back({{"material", material}, {"ok", ok}, {"message", message}});
    }
    const bool pa_ready = status == 2 && env_.pa_ready();
    return json_reply(
        200, {{"status", status_name(status)},
              {"title", env_.translate(title.empty() ? "Z Offset by Material" : title)},
              {"intro", text("zoffset_intro")},
              {"setup", std::move(setup)},
              {"toggles",
               {{{"key", "enabled"},
                 {"label", label("row_material_zoffset_enabled", "Z offset by material")},
                 {"description", description("row_material_zoffset_enabled")},
                 {"value", env_.enabled()},
                 {"shown", status == 2}},
                {{"key", "pa_enabled"},
                 {"label", label("row_material_pa_enabled", "Pressure advance by material")},
                 {"description", description("row_material_pa_enabled")},
                 {"value", env_.pa_enabled()},
                 {"shown", pa_ready}}}},
              {"materials", std::move(materials)},
              {"min_mm", -env_.max_mm},
              {"max_mm", env_.max_mm},
              {"decimals", env_.decimals},
              {"pending", flight_->pending},
              {"results", std::move(results)},
              {"can_revert", can_revert()}});
}

void ZOffsetEndpoint::queue(const std::vector<std::pair<std::string, double>>& offsets) {
    flight_ = std::make_shared<Flight>();
    std::weak_ptr<Flight> flight = flight_;
    flight_->pending = static_cast<int>(offsets.size());
    for (const auto& [material, mm] : offsets) {
        env_.save(material, mm, [flight, material = material](bool ok, const std::string& message) {
            if (auto f = flight.lock()) {
                f->results.emplace_back(material, ok, message);
                f->pending = std::max(0, f->pending - 1);
            }
        });
    }
}

SetupReply ZOffsetEndpoint::apply(const std::string& body) {
    const nlohmann::ordered_json j = nlohmann::ordered_json::parse(body, nullptr, false);
    if (!j.is_object()) {
        return json_reply(400, {{"error", "body needs to be an object"}});
    }
    // The screen offers the rows only once the printer can store them.
    if (!ready(env_)) {
        return json_reply(409, {{"reason", "not_ready"}});
    }
    if (flight_->pending > 0) {
        return json_reply(409, {{"reason", "busy"}});
    }
    std::vector<std::pair<std::string, double>> offsets;
    if (const auto o = j.find("offsets"); o != j.end()) {
        const std::vector<std::string> listed = env_.materials();
        if (!o->is_object() || o->size() > listed.size()) {
            return json_reply(400, {{"error", "offsets needs an object of the listed materials"}});
        }
        const double scale = std::pow(10.0, env_.decimals);
        for (const auto& item : o->items()) {
            const std::string material = item.key();
            if (std::find(listed.begin(), listed.end(), material) == listed.end()) {
                return json_reply(400, {{"error", "not a material this page lists"},
                                        {"material", material.substr(0, 32)}});
            }
            const auto read = json_util::read_scalar<double>(nlohmann::json(item.value()));
            const double mm = read.value_or(NAN);
            // The keypad's bounds, checked before anything narrows; never clamped.
            if (!(mm >= -env_.max_mm && mm <= env_.max_mm)) {
                return json_reply(
                    400, {{"error", "needs a number from " + json_util::safe_dump(-env_.max_mm) +
                                        " to " + json_util::safe_dump(env_.max_mm) + " mm"},
                          {"material", material}});
            }
            offsets.emplace_back(material, std::round(mm * scale) / scale);
        }
    }
    auto flag = [&j](const char* key, std::optional<bool>& out) {
        const auto it = j.find(key);
        if (it == j.end()) {
            return true;
        }
        out = json_util::read_scalar<bool>(nlohmann::json(*it));
        return out.has_value();
    };
    std::optional<bool> enabled, pa_enabled;
    if (!flag("enabled", enabled) || !flag("pa_enabled", pa_enabled)) {
        return json_reply(400, {{"error", "enabled and pa_enabled need true or false"}});
    }
    if (pa_enabled && !env_.pa_ready()) {
        return json_reply(400, {{"error", "pressure advance by material is not offered here"}});
    }

    // Nothing to change: the pending revert stays.
    if (offsets.empty() && !enabled && !pa_enabled) {
        return json_reply(200, {{"pending", 0}});
    }
    Revert before;
    before.printer = env_.printer_id ? env_.printer_id() : std::string();
    for (const auto& [material, mm] : offsets) {
        before.microns[material] = env_.stored_microns(material);
        before.wrote[material] = settings::zoffset_microns(mm);
    }
    if (enabled) {
        before.enabled = env_.enabled();
        env_.set_enabled(*enabled);
    }
    if (pa_enabled) {
        before.pa_enabled = env_.pa_enabled();
        env_.set_pa_enabled(*pa_enabled);
    }
    revert_ = std::move(before);
    spdlog::info("[WebSetup] {} Z offset(s) queued from the browser", offsets.size());
    if (offsets.empty()) {
        return json_reply(200, {{"pending", 0}});
    }
    queue(offsets);
    return json_reply(202, {{"pending", flight_->pending}});
}

SetupReply ZOffsetEndpoint::revert() {
    if (!revert_) {
        return json_reply(404, {{"reason", "nothing_to_revert"}});
    }
    if (flight_->pending > 0) {
        return json_reply(409, {{"reason", "busy"}});
    }
    if (env_.printer_id && env_.printer_id() != revert_->printer) {
        revert_.reset();
        return json_reply(409, {{"reason", "printer_changed"}});
    }
    if (!ready(env_)) {
        return json_reply(409, {{"reason", "not_ready"}});
    }
    const Revert r = std::move(*revert_);
    revert_.reset();
    if (r.enabled) {
        env_.set_enabled(*r.enabled);
    }
    if (r.pa_enabled && env_.pa_ready()) {
        env_.set_pa_enabled(*r.pa_enabled);
    }
    std::vector<std::pair<std::string, double>> offsets;
    nlohmann::json skipped = nlohmann::json::array();
    nlohmann::json changed = nlohmann::json::array();
    for (const auto& [material, microns] : r.microns) {
        // The POST's own save did not land: nothing of it to put back.
        if (env_.stored_microns(material) == microns) {
            continue;
        }
        // A save on the screen since, or one it queued first, is newer than this revert.
        const auto wrote = r.wrote.find(material);
        if (wrote != r.wrote.end() && env_.stored_microns(material) != wrote->second) {
            changed.push_back(material);
            continue;
        }
        // The screen sets an offset but never removes one, so an entry the POST created
        // has no way back but the screen's own.
        if (microns) {
            offsets.emplace_back(material, mm_of(*microns));
        } else {
            skipped.push_back(material);
        }
    }
    spdlog::info("[WebSetup] {} Z offset(s) reverted from the browser, {} skipped", offsets.size(),
                 skipped.size());
    if (offsets.empty()) {
        return json_reply(200, {{"pending", 0},
                                {"skipped", std::move(skipped)},
                                {"changed_on_device", std::move(changed)}});
    }
    queue(offsets);
    return json_reply(202, {{"pending", flight_->pending},
                            {"skipped", std::move(skipped)},
                            {"changed_on_device", std::move(changed)}});
}

ZOffsetEndpoint::Env app_zoffset_env() {
    using material_zoffset::MaterialZOffsetState;
    ZOffsetEndpoint::Env env;
    env.read_xml = read_ui_xml;
    env.translate = [](const std::string& s) { return std::string(lv_tr(s.c_str())); };
    env.status = [] { return static_cast<int>(MaterialZOffsetState::instance().status()); };
    env.table_loaded = [] { return MaterialZOffsetState::instance().table_loaded(); };
    env.firmware_supervised = [] { return helix::firmware_supervised(); };
    env.later_steps = [] {
        const auto& hw = get_printer_state().get_discovery();
        const auto steps = material_zoffset::setup_steps(
            material_zoffset::supported(hw), material_zoffset::helper_call_macro(hw),
            settings::get_material_z_offset_overlay().print_start_calls(),
            MaterialZOffsetState::instance().slicer_step_done(),
            settings::get_material_z_offset_overlay().start_managed());
        return ZOffsetEndpoint::Env::LaterSteps{steps.print_start, steps.slicer, steps.managed};
    };
    env.macro_line = settings::kZOffsetMacroLine;
    env.slicer_line = settings::kZOffsetSlicerLine;
    env.managed_line = settings::kZOffsetManagedLine;
    env.materials = settings::zoffset_row_materials;
    env.stored_microns = settings::zoffset_stored_microns;
    env.note = settings::zoffset_row_note;
    env.save = [](const std::string& material, double mm, ZOffsetEndpoint::Done done) {
        settings::save_zoffset_mm(material, mm, std::move(done));
    };
    env.enabled = [] { return MaterialZOffsetState::instance().enabled(); };
    env.set_enabled = [](bool on) {
        MaterialZOffsetState::instance().set_enabled(get_moonraker_api(), on);
    };
    env.pa_ready = [] { return MaterialZOffsetState::instance().pa_ready(); };
    env.pa_enabled = [] { return MaterialZOffsetState::instance().pa_enabled(); };
    env.set_pa_enabled = [](bool on) {
        MaterialZOffsetState::instance().set_pa_enabled(get_moonraker_api(), on);
    };
    env.printer_id = [] { return Config::get_instance()->get_active_printer_id(); };
    env.max_mm = settings::kMaterialZOffsetMaxMm;
    env.decimals = settings::kZOffsetDecimals;
    return env;
}

} // namespace helix::web_setup
