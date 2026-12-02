// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "web_setup_materials.h"

#include "ui_settings_material_temps.h"

#include "helix-xml/src/xml/lv_xml.h"
#include "json_utils.h"
#include "material_settings_manager.h"
#include "max_flow.h"
#include "sort_small.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <set>
#include <strings.h>
#include <vector>

#include "hv/json.hpp"

namespace helix::web_setup {

namespace {

using settings::MaterialEdit;
using settings::MaterialEditCheck;

constexpr size_t kMaxMacroChars = 64;

SetupReply json_reply(int status, const nlohmann::json& body) {
    return {status, json_util::safe_dump(body)};
}

std::string translate(const char* english) {
    return lv_tr(english);
}

nlohmann::json edit_json(const MaterialEdit& e) {
    return {{"nozzle_min", e.nozzle_min},
            {"nozzle_max", e.nozzle_max},
            {"bed", e.bed},
            {"chamber", e.chamber},
            // Tenths, as the screen's field shows it.
            {"max_flow", e.max_flow ? nlohmann::json(std::round(*e.max_flow * 10.0) / 10.0)
                                    : nlohmann::json(nullptr)},
            {"macro", e.macro},
            {"macro_heats", e.macro_heats}};
}

bool shipped(const std::string& name) {
    return filament::find_shipped_material(name).has_value();
}

bool in_table(const std::string& name) {
    return filament::find_material(name).has_value();
}

/// A record from the browser, rebuilt from the known fields only; nullopt names why not.
std::optional<MaterialEdit> parse_edit(const nlohmann::json& j, std::string& why) {
    // Every read is a non-throwing one: a field of another type is a refusal by
    // construction.
    auto temp = [&j, &why](const char* key, int& out) {
        const nlohmann::json* f = json_util::find_member(j, key);
        const auto v =
            f && f->is_number_integer() ? json_util::read_scalar<long long>(*f) : std::nullopt;
        if (!v) {
            why = std::string(key) + " needs an integer";
            return false;
        }
        if (*v < -1000 || *v > 10000) {
            why = std::string(key) + " out of range";
            return false;
        }
        out = static_cast<int>(*v);
        return true;
    };
    MaterialEdit e;
    if (!temp("nozzle_min", e.nozzle_min) || !temp("nozzle_max", e.nozzle_max) ||
        !temp("bed", e.bed) || !temp("chamber", e.chamber)) {
        return std::nullopt;
    }
    const nlohmann::json* flow = json_util::find_member(j, "max_flow");
    const auto v = flow && !flow->is_null() ? json_util::read_scalar<double>(*flow) : std::nullopt;
    if (!flow || (!flow->is_null() && !v)) {
        why = "max_flow needs a number or null";
        return std::nullopt;
    }
    // Bounded as a double first: a float cannot hold every number JSON can. 0 is no limit
    // of the material's own, as null is.
    if (v && *v != 0.0) {
        if (!max_flow::is_settable(*v)) {
            why = "max_flow needs " + max_flow::text_for_field(max_flow::kMinSettableMm3S) +
                  " to " + max_flow::text_for_field(max_flow::kMaxSettableMm3S) +
                  " mm³/s, or 0 or null for the material's default";
            return std::nullopt;
        }
        // Tenths, as the screen's field keeps it.
        e.max_flow = static_cast<float>(std::round(*v * 10.0) / 10.0);
    }
    const auto macro = json_util::read_field<std::string>(j, "macro");
    if (!macro || macro->size() > kMaxMacroChars) {
        why = "macro needs a name or \"\"";
        return std::nullopt;
    }
    e.macro = *macro;
    const auto heats = json_util::read_field<bool>(j, "macro_heats");
    if (!heats) {
        why = "macro_heats needs true or false";
        return std::nullopt;
    }
    e.macro_heats = *heats;
    return e;
}

/// The materials in the screen's order: by name, ignoring case.
std::vector<std::string> sorted_materials() {
    const auto table = filament::materials();
    std::vector<std::string> names;
    names.reserve(table->size());
    for (const auto& m : *table) {
        names.emplace_back(m.name);
    }
    helix::sort_small(names.begin(), names.end(), [](const std::string& a, const std::string& b) {
        return strcasecmp(a.c_str(), b.c_str()) < 0;
    });
    return names;
}

} // namespace

SetupReply MaterialsEndpoint::handle(SetupRoute route, const std::string& body) {
    switch (route) {
    case SetupRoute::GetMaterials:
        return get_materials();
    case SetupRoute::ApplyMaterials:
        return apply(body);
    case SetupRoute::RevertMaterials:
        return revert();
    default:
        return {404, {}};
    }
}

SetupReply MaterialsEndpoint::get_materials() const {
    auto& mgr = MaterialSettingsManager::instance();
    nlohmann::json materials = nlohmann::json::array();
    for (const std::string& name : sorted_materials()) {
        MaterialEdit defaults = settings::material_edit_defaults(name);
        const bool is_shipped = shipped(name);
        nlohmann::json d = edit_json(defaults);
        d.erase("macro");
        d.erase("macro_heats");
        if (defaults.max_flow.value_or(0.0f) <= 0.0f) {
            d["max_flow"] = nullptr;
        }
        materials.push_back({{"name", name},
                             {"shipped", is_shipped},
                             {"overridden", is_shipped && mgr.has_override(name)},
                             {"value", edit_json(settings::material_edit_now(name))},
                             {"default", std::move(d)}});
    }
    lv_subject_t* chamber = lv_xml_get_subject(nullptr, "printer_has_chamber_heater");
    // The column labels are the screen's own strings, in the screen's language.
    const nlohmann::json labels = {{"title", translate("Material Temperatures")},
                                   {"material", translate("Material")},
                                   {"nozzle_min", translate("Nozzle Min")},
                                   {"nozzle_max", translate("Nozzle Max")},
                                   {"bed", translate("Bed")},
                                   {"chamber", translate("Chamber")},
                                   {"max_flow", translate("Flow")},
                                   {"macro", translate("Preheat Macro")},
                                   {"macro_heats", translate("Macro handles heating")},
                                   {"none", translate("None")},
                                   {"reset", translate("Reset to Default")}};
    return json_reply(200,
                      {{"materials", std::move(materials)},
                       {"macros", settings::preheat_macro_choices()},
                       {"chamber", chamber && lv_subject_get_int(chamber) != 0},
                       {"limits",
                        {{"nozzle", {settings::kMaterialNozzleMinC, settings::kMaterialNozzleMaxC}},
                         {"bed", {0, settings::kMaterialBedMaxC}},
                         {"chamber", {0, settings::kMaterialChamberMaxC}},
                         {"max_flow", {max_flow::kMinSettableMm3S, max_flow::kMaxSettableMm3S}}}},
                       {"labels", labels},
                       {"can_revert", can_revert()}});
}

SetupReply MaterialsEndpoint::apply(const std::string& body) {
    const nlohmann::ordered_json j = nlohmann::ordered_json::parse(body, nullptr, false);
    const auto found = j.is_object() ? j.find("materials") : j.end();
    if (found == j.end() || !found->is_object()) {
        return json_reply(400, {{"error", "body needs a materials object"}});
    }
    if (found->size() > kMaxMaterialEdits) {
        return json_reply(400, {{"error", "at most " + std::to_string(kMaxMaterialEdits) +
                                              " materials at once"}});
    }
    if (found->empty()) {
        return json_reply(200, {{"materials", nlohmann::json::object()}});
    }
    const std::vector<std::string> macros = settings::preheat_macro_choices();
    // Every record checked before any is saved: all or nothing.
    std::vector<std::pair<std::string, std::optional<MaterialEdit>>> edits;
    std::set<std::string> seen;
    for (const auto& item : found->items()) {
        const std::string sent = item.key();
        auto bad = [&sent](const std::string& why) {
            return json_reply(400, {{"error", why}, {"material", sent.substr(0, 32)}});
        };
        // The table's own name: lookups take any case or alias, the override store and its
        // revert key by the name itself.
        const auto material = filament::find_material(sent);
        if (!material) {
            return bad("not a material on this screen");
        }
        const std::string name = material->name;
        if (!seen.insert(name).second) {
            return bad("the same material twice");
        }
        if (item.value().is_null()) {
            // Reset: a shipped material drops its override. A type the user defined has
            // no default to go back to; dropping its override would delete it.
            if (!shipped(name)) {
                return bad("only a shipped material resets to its default");
            }
            edits.emplace_back(name, std::nullopt);
            continue;
        }
        if (!item.value().is_object()) {
            return bad("needs a material record or null");
        }
        std::string why;
        auto edit = parse_edit(nlohmann::json(item.value()), why);
        if (!edit) {
            return bad(why);
        }
        const MaterialEditCheck check = settings::check_material_edit(*edit);
        if (check != MaterialEditCheck::Ok) {
            return bad(settings::material_edit_refusal(check, settings::TempWording::Celsius));
        }
        // A macro the printer lists, or the one the material has now (kept while the
        // printer is away).
        const bool listed = edit->macro.empty() ||
                            std::find(macros.begin(), macros.end(), edit->macro) != macros.end() ||
                            edit->macro == settings::material_edit_now(name).macro;
        if (!listed) {
            return bad("not a macro this printer has");
        }
        edits.emplace_back(name, std::move(edit));
    }

    auto& mgr = MaterialSettingsManager::instance();
    decltype(revert_) before;
    for (const auto& [name, edit] : edits) {
        if (before.count(name) == 0) {
            const auto* ovr = mgr.get_override(name);
            before[name] = ovr ? std::optional<filament::MaterialOverride>(*ovr) : std::nullopt;
        }
    }
    nlohmann::json now = nlohmann::json::object();
    for (const auto& [name, edit] : edits) {
        if (edit) {
            settings::save_material_edit(name, *edit);
        } else {
            mgr.clear_override(name);
        }
        now[name] = edit_json(settings::material_edit_now(name));
    }
    revert_ = std::move(before);
    spdlog::info("[WebSetup] {} material(s) changed from the browser", edits.size());
    return json_reply(200, {{"materials", std::move(now)}});
}

SetupReply MaterialsEndpoint::revert() {
    if (revert_.empty()) {
        return json_reply(404, {{"reason", "nothing_to_revert"}});
    }
    auto& mgr = MaterialSettingsManager::instance();
    nlohmann::json now = nlohmann::json::object();
    nlohmann::json skipped = nlohmann::json::array();
    for (const auto& [name, ovr] : revert_) {
        // A type deleted on the screen since the POST stays deleted.
        if (!in_table(name)) {
            skipped.push_back(name);
            continue;
        }
        if (ovr) {
            mgr.set_override(name, *ovr);
        } else {
            mgr.clear_override(name);
        }
        now[name] = edit_json(settings::material_edit_now(name));
    }
    spdlog::info("[WebSetup] {} material(s) reverted from the browser, {} skipped",
                 revert_.size() - skipped.size(), skipped.size());
    revert_.clear();
    return json_reply(200, {{"materials", std::move(now)}, {"skipped", std::move(skipped)}});
}

} // namespace helix::web_setup
