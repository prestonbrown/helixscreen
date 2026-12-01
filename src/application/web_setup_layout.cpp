// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "web_setup_layout.h"

#include "ui_icon_codepoints.h"

#include "config.h"
#include "json_utils.h"
#include "layout_port.h"
#include "panel_widget_config.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cctype>
#include <ctime>
#include <map>

namespace helix::web_setup {

namespace {

/// The grid axis limit home_layout::parse_payload accepts.
constexpr int kMaxGridAxis = 64;

SetupReply json_reply(int status, const nlohmann::json& body) {
    return {status, json_util::safe_dump(body)};
}

bool is_int(const nlohmann::json& obj, const char* key) {
    const nlohmann::json* v = json_util::find_member(obj, key);
    return v && v->is_number_integer();
}

/// Why one widget entry of a body is malformed, or "" when it is usable.
std::string entry_error(const nlohmann::json& w) {
    if (!w.is_object()) {
        return "a widget entry is not an object";
    }
    const nlohmann::json* id = json_util::find_member(w, "id");
    if (!id || !id->is_string() || id->get_ref<const std::string&>().empty()) {
        return "a widget entry has no id";
    }
    const nlohmann::json* enabled = json_util::find_member(w, "enabled");
    if (!enabled || !enabled->is_boolean()) {
        return "widget '" + id->get<std::string>() + "' has no enabled flag";
    }
    for (const char* key : {"col", "row", "colspan", "rowspan"}) {
        if (json_util::find_member(w, key) && !is_int(w, key)) {
            return "widget '" + id->get<std::string>() + "' has a non-integer " + key;
        }
    }
    return {};
}

struct Seat {
    size_t page;
    int col, row, colspan, rowspan;
};

bool placed(const nlohmann::json& w) {
    return json_util::safe_bool(w, "enabled", false) && json_util::safe_int(w, "col", -1) >= 0 &&
           json_util::safe_int(w, "row", -1) >= 0;
}

Seat seat_of(size_t page, const nlohmann::json& w) {
    return {page, json_util::safe_int(w, "col", -1), json_util::safe_int(w, "row", -1),
            json_util::safe_int(w, "colspan", 0), json_util::safe_int(w, "rowspan", 0)};
}

void add_once(std::vector<std::string>& list, const std::string& id) {
    if (std::find(list.begin(), list.end(), id) == list.end()) {
        list.push_back(id);
    }
}

nlohmann::json layout_of(const nlohmann::json& published) {
    const nlohmann::json* pages = json_util::find_array(published, "pages");
    return {{"main_page_index", json_util::safe_int(published, "main_page_index", 0)},
            {"pages", pages ? *pages : nlohmann::json::array()}};
}

} // namespace

const char* category_id(WidgetCategory category) {
    switch (category) {
    case WidgetCategory::PrintStatus:
        return "print_status";
    case WidgetCategory::Temperature:
        return "temperature";
    case WidgetCategory::Filament:
        return "filament";
    case WidgetCategory::Controls:
        return "controls";
    case WidgetCategory::System:
        return "system";
    case WidgetCategory::Plugins:
        return "plugins";
    }
    return "plugins";
}

nlohmann::json build_schema(const SchemaInputs& in) {
    nlohmann::json categories = nlohmann::json::array();
    for (const WidgetCategoryDef& c : get_widget_categories()) {
        categories.push_back(
            {{"id", category_id(c.id)}, {"name", c.display_name}, {"icon", c.icon}});
    }

    nlohmann::json widgets = nlohmann::json::array();
    for (const PanelWidgetDef& def : get_all_widget_defs()) {
        const char* glyph = ui::icon::lookup_codepoint(def.icon);
        const auto [col_step, row_step] = widget_snap_steps(def.id);
        const bool available = !(in.gated && in.gated(def));
        const char* hint = def.hardware_gate_hint ? def.hardware_gate_hint : "not detected";
        widgets.push_back({{"id", def.id},
                           {"name", def.display_name ? def.display_name : def.id},
                           {"description", def.description ? def.description : ""},
                           {"category", category_id(def.category)},
                           {"icon", def.icon ? def.icon : ""},
                           {"codepoint", glyph ? glyph : ""},
                           {"colspan", def.colspan},
                           {"rowspan", def.rowspan},
                           {"min_colspan", def.effective_min_colspan()},
                           {"min_rowspan", def.effective_min_rowspan()},
                           {"max_colspan", def.effective_max_colspan()},
                           {"max_rowspan", def.effective_max_rowspan()},
                           {"col_step", col_step},
                           {"row_step", row_step},
                           {"multi_instance", def.multi_instance},
                           {"default_enabled", def.default_enabled},
                           {"scope", def.scope == WidgetScope::Screen ? "screen" : "printer"},
                           {"available", available},
                           {"unavailable_hint", available ? "" : hint}});
    }

    return {{"schema", home_layout::kSchema},
            {"app_version", in.app_version},
            {"screen",
             {{"w", in.screen.w},
              {"h", in.screen.h},
              {"content",
               {{"x", in.screen.content_x},
                {"y", in.screen.content_y},
                {"w", in.screen.content_w},
                {"h", in.screen.content_h}}},
              {"nav_w", in.screen.nav_w}}},
            {"grid", {{"cols", in.cols}, {"rows", in.rows}}},
            {"edit_session_open", in.edit_session_open},
            {"printing", in.printing},
            {"categories", std::move(categories)},
            {"widgets", std::move(widgets)},
            {"layout", layout_of(in.published_pages)},
            {"can_revert", in.can_revert},
            {"apply_pending", in.apply_pending}};
}

std::optional<home_layout::ParsedLayout> parse_apply_body(const std::string& body,
                                                          std::string& error) {
    const nlohmann::json j = nlohmann::json::parse(body, nullptr, false);
    if (!j.is_object()) {
        error = "body is not a JSON object";
        return std::nullopt;
    }
    const nlohmann::json* grid = json_util::find_object(j, "grid");
    if (!grid || !is_int(*grid, "cols") || !is_int(*grid, "rows")) {
        error = "grid needs integer cols and rows";
        return std::nullopt;
    }
    const int cols = json_util::safe_int(*grid, "cols", 0);
    const int rows = json_util::safe_int(*grid, "rows", 0);
    if (cols < 1 || rows < 1 || cols > kMaxGridAxis || rows > kMaxGridAxis) {
        error = "grid is out of range";
        return std::nullopt;
    }
    const nlohmann::json* pages = json_util::find_array(j, "pages");
    if (!pages || pages->empty() || pages->size() > kMaxPages) {
        error = "pages must hold 1 to " + std::to_string(kMaxPages) + " pages";
        return std::nullopt;
    }
    int main_page = 0;
    if (json_util::find_member(j, "main_page_index")) {
        if (!is_int(j, "main_page_index")) {
            error = "main_page_index is not an integer";
            return std::nullopt;
        }
        main_page = json_util::safe_int(j, "main_page_index", 0);
        if (main_page < 0 || static_cast<size_t>(main_page) >= pages->size()) {
            error = "main_page_index names no page";
            return std::nullopt;
        }
    }
    for (const nlohmann::json& page : *pages) {
        const nlohmann::json* widgets =
            page.is_object() ? json_util::find_array(page, "widgets") : nullptr;
        if (!widgets) {
            error = "a page has no widgets array";
            return std::nullopt;
        }
        for (const nlohmann::json& w : *widgets) {
            error = entry_error(w);
            if (!error.empty()) {
                return std::nullopt;
            }
        }
    }

    const nlohmann::json value = {{"schema", home_layout::kSchema},
                                  {"grid", std::to_string(cols) + "x" + std::to_string(rows)},
                                  {"main_page_index", main_page},
                                  {"pages", *pages}};
    auto parsed = home_layout::parse_payload(value, /*keep_screen_scoped=*/true);
    if (!parsed) {
        error = "layout is unreadable";
    }
    return parsed;
}

PlacementDiff diff_placements(const nlohmann::json& requested_pages,
                              const nlohmann::json& result_pages) {
    std::map<std::string, Seat> result;
    if (result_pages.is_array()) {
        for (size_t p = 0; p < result_pages.size(); ++p) {
            const nlohmann::json* widgets = json_util::find_array(result_pages[p], "widgets");
            if (!widgets) {
                continue;
            }
            for (const nlohmann::json& w : *widgets) {
                if (placed(w)) {
                    result.emplace(json_util::safe_string(w, "id"), seat_of(p, w));
                }
            }
        }
    }

    PlacementDiff diff;
    if (!requested_pages.is_array()) {
        return diff;
    }
    for (size_t p = 0; p < requested_pages.size(); ++p) {
        const nlohmann::json* widgets = json_util::find_array(requested_pages[p], "widgets");
        if (!widgets) {
            continue;
        }
        for (const nlohmann::json& w : *widgets) {
            if (!placed(w)) {
                continue;
            }
            const std::string id = json_util::safe_string(w, "id");
            const Seat asked = seat_of(p, w);
            const auto it = result.find(id);
            if (it == result.end()) {
                add_once(diff.dropped, id);
            } else if (it->second.colspan != asked.colspan || it->second.rowspan != asked.rowspan) {
                add_once(diff.resized, id);
            } else if (it->second.page != asked.page || it->second.col != asked.col ||
                       it->second.row != asked.row) {
                add_once(diff.moved, id);
            }
        }
    }
    return diff;
}

nlohmann::json port_requested_pages(const nlohmann::json& requested_pages, int from_cols,
                                    int from_rows, int cols, int rows) {
    nlohmann::json out = requested_pages.is_array() ? requested_pages : nlohmann::json::array();
    for (nlohmann::json& page : out) {
        nlohmann::json* widgets = json_util::find_array(page, "widgets");
        if (!widgets) {
            continue;
        }
        // The fields PanelWidgetConfig::port_pages hands the porter.
        std::vector<LegacyPlacement> saved;
        for (const nlohmann::json& w : *widgets) {
            saved.push_back({json_util::safe_string(w, "id"), json_util::safe_int(w, "col", -1),
                             json_util::safe_int(w, "row", -1),
                             json_util::safe_int(w, "colspan", 1),
                             json_util::safe_int(w, "rowspan", 1)});
        }
        const auto ported = port_legacy_layout(saved, from_cols, from_rows, cols, rows);
        for (size_t i = 0; i < widgets->size() && i < ported.size(); ++i) {
            nlohmann::json& w = (*widgets)[i];
            w["col"] = ported[i].seated ? ported[i].col : -1;
            w["row"] = ported[i].seated ? ported[i].row : -1;
            if (ported[i].seated) {
                w["colspan"] = ported[i].colspan;
                w["rowspan"] = ported[i].rowspan;
            }
        }
    }
    return out;
}

// RequestHandoff

bool RequestHandoff::begin() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (abandoned_) {
        return false;
    }
    started_ = true;
    return true;
}

void RequestHandoff::finish(SetupReply reply) {
    std::lock_guard<std::mutex> lock(mutex_);
    reply_ = std::move(reply);
    done_ = true;
    cv_.notify_all();
}

std::optional<SetupReply> RequestHandoff::wait(const std::function<bool()>& give_up,
                                               std::chrono::milliseconds slice) {
    std::unique_lock<std::mutex> lock(mutex_);
    while (!done_) {
        if (!started_ && give_up && give_up()) {
            abandoned_ = true;
            return std::nullopt;
        }
        cv_.wait_for(lock, slice);
    }
    return reply_;
}

const char* static_content_type(const std::string& name) {
    if (name.empty() || name.find("..") != std::string::npos) {
        return nullptr;
    }
    for (char c : name) {
        const auto u = static_cast<unsigned char>(c);
        if (!std::isalnum(u) && c != '.' && c != '_' && c != '-') {
            return nullptr;
        }
    }
    const auto ends_with = [&name](const char* ext) {
        const std::string e(ext);
        return name.size() > e.size() && name.compare(name.size() - e.size(), e.size(), e) == 0;
    };
    if (ends_with(".html")) {
        return "text/html; charset=utf-8";
    }
    if (ends_with(".js")) {
        return "text/javascript; charset=utf-8";
    }
    if (ends_with(".css")) {
        return "text/css; charset=utf-8";
    }
    if (ends_with(".svg")) {
        return "image/svg+xml";
    }
    return nullptr;
}

// LayoutEndpoint

LayoutEndpoint::LayoutEndpoint(Env env) : env_(std::move(env)) {}

SetupReply LayoutEndpoint::handle(SetupRoute route, const std::string& body) {
    switch (route) {
    case SetupRoute::GetLayout:
        return get_layout();
    case SetupRoute::ApplyLayout: {
        std::string error;
        auto layout = parse_apply_body(body, error);
        if (!layout) {
            spdlog::info("[WebSetup] Layout apply refused: {}", error);
            return json_reply(400, {{"error", error}});
        }
        return submit({OpKind::Apply, std::move(layout), {}});
    }
    case SetupRoute::RevertLayout:
        return submit({OpKind::Revert, std::nullopt, {}});
    }
    return {404, {}};
}

SetupReply LayoutEndpoint::get_layout() {
    PanelWidgetConfig* cfg = env_.home_config ? env_.home_config() : nullptr;
    Config* settings = env_.settings ? env_.settings() : nullptr;
    if (!cfg || !settings) {
        return json_reply(503, {{"reason", "starting"}});
    }
    SchemaInputs in;
    in.app_version = env_.app_version;
    if (env_.screen) {
        in.screen = env_.screen();
    }
    std::tie(in.cols, in.rows) = cfg->stamped_grid();
    in.edit_session_open = cfg->edit_session_open();
    in.printing = env_.printing && env_.printing();
    in.can_revert = can_revert(*settings);
    in.apply_pending = pending_.has_value();
    in.published_pages = cfg->published_pages();
    in.gated = env_.gated;
    return json_reply(200, build_schema(in));
}

SetupReply LayoutEndpoint::submit(Op op) {
    PanelWidgetConfig* cfg = env_.home_config ? env_.home_config() : nullptr;
    Config* settings = env_.settings ? env_.settings() : nullptr;
    if (!cfg || !settings) {
        return json_reply(503, {{"reason", "starting"}});
    }
    if (cfg->edit_session_open()) {
        return json_reply(409, {{"reason", "editing"}});
    }
    if (op.kind == OpKind::Revert && !can_revert(*settings)) {
        return json_reply(404, {{"reason", "nothing_to_revert"}});
    }
    op.printer_id = settings->get_active_printer_id();
    if (env_.would_close_ui && env_.would_close_ui()) {
        spdlog::info("[WebSetup] Home has a dialog open; holding the {} until it closes",
                     op.kind == OpKind::Apply ? "apply" : "revert");
        pending_ = std::move(op);
        return json_reply(202, {{"pending", true}});
    }
    pending_.reset();
    return run(op);
}

void LayoutEndpoint::tick() {
    if (!pending_ || (env_.would_close_ui && env_.would_close_ui())) {
        return;
    }
    const Op op = std::move(*pending_);
    pending_.reset();
    Config* settings = env_.settings ? env_.settings() : nullptr;
    if (!settings || settings->get_active_printer_id() != op.printer_id) {
        spdlog::info("[WebSetup] Dropping a held layout change for printer '{}': the active "
                     "printer changed",
                     op.printer_id);
        return;
    }
    const SetupReply r = run(op);
    spdlog::info("[WebSetup] Held layout {} ran: {}", op.kind == OpKind::Apply ? "apply" : "revert",
                 r.status);
}

void LayoutEndpoint::drop_pending() {
    if (pending_) {
        spdlog::info("[WebSetup] Dropping a held layout change: the server stopped or the "
                     "printer changed");
    }
    pending_.reset();
}

SetupReply LayoutEndpoint::run(const Op& op) {
    PanelWidgetConfig* cfg = env_.home_config ? env_.home_config() : nullptr;
    Config* settings = env_.settings ? env_.settings() : nullptr;
    if (!cfg || !settings) {
        return json_reply(503, {{"reason", "starting"}});
    }
    if (cfg->edit_session_open()) {
        return json_reply(409, {{"reason", "editing"}});
    }
    const auto [cols, rows] = cfg->stamped_grid();
    if (cols <= 0 || rows <= 0) {
        return json_reply(503, {{"reason", "no_grid"}});
    }

    const std::string slot_path = revert_path(*settings);
    const nlohmann::json old_slot = settings->get<nlohmann::json>(slot_path, nlohmann::json());
    const nlohmann::json replaced =
        home_layout::build_payload(cfg->published_pages(), cfg->grid_signature(), env_.app_version,
                                   static_cast<int64_t>(std::time(nullptr)));

    std::optional<home_layout::ParsedLayout> layout = op.layout;
    if (op.kind == OpKind::Revert) {
        layout = home_layout::parse_payload(old_slot, /*keep_screen_scoped=*/true);
        if (!layout) {
            set_revert_slot(*settings, nlohmann::json());
            return json_reply(404, {{"reason", "nothing_to_revert"}});
        }
    }

    // Written before the import, whose own save persists it with the layout.
    set_revert_slot(*settings, op.kind == OpKind::Apply ? replaced : nlohmann::json());
    if (!cfg->import_layout(*layout, cols, rows, /*keep_screen_scoped=*/true)) {
        set_revert_slot(*settings, old_slot);
        return json_reply(400, {{"error", "no page holds a widget this screen can show"}});
    }
    spdlog::info("[WebSetup] Home layout {} from the browser ({}x{} onto {}x{})",
                 op.kind == OpKind::Apply ? "applied" : "reverted", layout->cols, layout->rows,
                 cols, rows);
    if (env_.rebuild) {
        env_.rebuild();
    }

    PanelWidgetConfig* after = env_.home_config();
    const nlohmann::json result = after ? after->published_pages() : nlohmann::json::object();
    const nlohmann::json* requested = json_util::find_array(layout->pages_payload, "pages");
    const nlohmann::json* resulting = json_util::find_array(result, "pages");
    nlohmann::json asked = requested ? *requested : nlohmann::json::array();
    // A layout from another grid is compared as the porter seats it here: a port
    // moves and resizes everything, and only what it could not keep is news.
    if (layout->cols != cols || layout->rows != rows) {
        asked = port_requested_pages(asked, layout->cols, layout->rows, cols, rows);
    }
    const PlacementDiff diff =
        diff_placements(asked, resulting ? *resulting : nlohmann::json::array());
    return json_reply(200, {{"applied", true},
                            {"layout", layout_of(result)},
                            {"moved", diff.moved},
                            {"resized", diff.resized},
                            {"dropped", diff.dropped}});
}

std::string LayoutEndpoint::revert_path(Config& config) const {
    return config.df() + kRevertKey;
}

bool LayoutEndpoint::can_revert(Config& config) const {
    return config.get<nlohmann::json>(revert_path(config), nlohmann::json()).is_object();
}

void LayoutEndpoint::set_revert_slot(Config& config, const nlohmann::json& value) {
    if (value.is_object()) {
        config.set<nlohmann::json>(revert_path(config), value);
        return;
    }
    std::string parent = config.df();
    if (!parent.empty() && parent.back() == '/') {
        parent.pop_back();
    }
    if (!config.exists(revert_path(config))) {
        return;
    }
    nlohmann::json& node = config.get_json(parent);
    if (node.is_object()) {
        node.erase(kRevertKey);
    }
}

} // namespace helix::web_setup
