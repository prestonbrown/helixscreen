// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_device_action_row.h"

#include "ui_ams_device_section_detail_overlay.h"

#include "helix-xml/src/xml/lv_xml.h"

#include <spdlog/spdlog.h>

namespace helix::ui {

lv_obj_t* create_device_action_row(lv_obj_t* parent, const char* component,
                                   const helix::printer::DeviceAction& action,
                                   const std::string& disabled_subject,
                                   std::vector<std::pair<std::string, std::string>> attrs) {
    attrs.push_back({"label", device_action_label(action)});
    // A tool-suffixed label is composed here; a tag would re-translate it to the bare label.
    attrs.push_back({"label_tag", action.tool_index >= 0 ? std::string() : action.label});
    attrs.push_back({"icon", action.icon});
    if (action.type != helix::printer::ActionType::INFO) {
        // A disabled action explains itself where its description would be.
        const std::string& description = (!action.enabled && !action.disable_reason.empty())
                                             ? action.disable_reason
                                             : action.description;
        attrs.push_back({"description", description.empty() ? "" : lv_tr(description.c_str())});
        attrs.push_back({"description_tag", description});
    }
    // lv_xml_create applies every attribute to the row's root lv_obj too, where
    // `disabled` is the state flag and any value but "false" sets it, so a row with
    // nothing to follow must not name the attribute at all.
    if (!disabled_subject.empty()) {
        attrs.push_back({"disabled", disabled_subject});
    }

    std::vector<const char*> pairs;
    pairs.reserve(attrs.size() * 2 + 1);
    for (const auto& [name, value] : attrs) {
        pairs.push_back(name.c_str());
        pairs.push_back(value.c_str());
    }
    pairs.push_back(nullptr);
    auto* row = static_cast<lv_obj_t*>(lv_xml_create(parent, component, pairs.data()));
    if (!row) {
        spdlog::warn("[DeviceActionRow] Failed to create {} for '{}'", component, action.id);
        return nullptr;
    }
    // The row carries the action id: callbacks walk up to it to know which action
    // fired, and `helix-screen ctl` addresses the control by it.
    lv_obj_set_name(row, action.id.c_str());
    return row;
}

} // namespace helix::ui
