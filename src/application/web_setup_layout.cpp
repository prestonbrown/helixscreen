// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "web_setup_layout.h"

#include "ui_icon_codepoints.h"

#include "config.h"
#include "json_utils.h"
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

/// A browser-chosen string as it may appear in a log line or an error.
std::string id_for_log(const std::string& s) {
    return s.size() <= kMaxLoggedIdChars ? s : s.substr(0, kMaxLoggedIdChars) + "...";
}

/// A widget or page id: 1..kMaxIdChars of [A-Za-z0-9_:.-].
bool id_ok(const nlohmann::json* id) {
    if (!id || !id->is_string()) {
        return false;
    }
    const auto& s = id->get_ref<const std::string&>();
    if (s.empty() || s.size() > kMaxIdChars) {
        return false;
    }
    return std::all_of(s.begin(), s.end(), [](char c) {
        return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == ':' || c == '.' ||
               c == '-';
    });
}

/// One widget entry of a body rebuilt from the contract's fields alone into @p out,
/// or why it is malformed. A browser's per-widget config, or any key the contract
/// does not define, never reaches settings.
std::string clean_entry(const nlohmann::json& w, nlohmann::json& out) {
    if (!w.is_object()) {
        return "a widget entry is not an object";
    }
    const nlohmann::json* id = json_util::find_member(w, "id");
    if (!id_ok(id)) {
        return "a widget entry has no usable id";
    }
    const std::string& name = id->get_ref<const std::string&>();
    const nlohmann::json* enabled = json_util::find_member(w, "enabled");
    if (!enabled || !enabled->is_boolean()) {
        return "widget '" + id_for_log(name) + "' has no enabled flag";
    }
    out = {{"id", name}, {"enabled", enabled->get<bool>()}};
    for (const char* key : {"col", "row", "colspan", "rowspan"}) {
        if (!json_util::find_member(w, key)) {
            continue;
        }
        if (!is_int(w, key)) {
            return "widget '" + id_for_log(name) + "' has a non-integer " + key;
        }
        const int v = json_util::safe_int(w, key, 0);
        if (v < -1 || v > kMaxGridAxis) {
            return "widget '" + id_for_log(name) + "' has " + key + " out of range";
        }
        out[key] = v;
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
    nlohmann::json clean_pages = nlohmann::json::array();
    for (const nlohmann::json& page : *pages) {
        const nlohmann::json* widgets =
            page.is_object() ? json_util::find_array(page, "widgets") : nullptr;
        if (!widgets) {
            error = "a page has no widgets array";
            return std::nullopt;
        }
        if (widgets->size() > kMaxWidgetsPerPage) {
            error = "a page holds more than " + std::to_string(kMaxWidgetsPerPage) + " widgets";
            return std::nullopt;
        }
        nlohmann::json clean = {{"widgets", nlohmann::json::array()}};
        if (const nlohmann::json* page_id = json_util::find_member(page, "id")) {
            if (!id_ok(page_id)) {
                error = "a page id is not usable";
                return std::nullopt;
            }
            clean["id"] = *page_id;
        }
        for (const nlohmann::json& w : *widgets) {
            nlohmann::json entry;
            error = clean_entry(w, entry);
            if (!error.empty()) {
                return std::nullopt;
            }
            clean["widgets"].push_back(std::move(entry));
        }
        clean_pages.push_back(std::move(clean));
    }

    const nlohmann::json value = {{"schema", home_layout::kSchema},
                                  {"grid", std::to_string(cols) + "x" + std::to_string(rows)},
                                  {"main_page_index", main_page},
                                  {"pages", std::move(clean_pages)}};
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

std::optional<SetupReply> RequestHandoff::wait(const std::function<bool()>& deadline_passed,
                                               const std::function<bool()>& stopping,
                                               std::chrono::milliseconds slice) {
    std::unique_lock<std::mutex> lock(mutex_);
    while (!done_) {
        const bool stop = stopping && stopping();
        if (stop || (!started_ && deadline_passed && deadline_passed())) {
            abandoned_ = !started_;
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
    default:
        break;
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

    // The home panel's whole stored node is what a revert restores: its parked
    // grids and default block as well as its pages. A held save is written first so
    // the node read here is the one in effect.
    cfg->flush_pending_save();
    const std::string node_path = settings->df() + "panel_widgets/" + cfg->panel_id();
    const nlohmann::json node_before = settings->get<nlohmann::json>(node_path, nlohmann::json());
    const std::string slot_path = revert_path(*settings);
    const nlohmann::json old_slot = settings->get<nlohmann::json>(slot_path, nlohmann::json());

    if (op.kind == OpKind::Revert) {
        const nlohmann::json* node = json_util::find_member(old_slot, "node");
        set_path(*settings, slot_path, nlohmann::json());
        if (!node) {
            return json_reply(404, {{"reason", "nothing_to_revert"}});
        }
        set_path(*settings, node_path, *node);
        settings->save();
        cfg->mark_dirty();
        spdlog::info("[WebSetup] Home layout reverted from the browser");
        return finish_reply(node->is_object() ? json_util::find_array(*node, "pages") : nullptr,
                            nullptr);
    }

    // Per-widget config is the device's: each widget keeps what it has by id, and a
    // new instance id starts with none.
    home_layout::ParsedLayout layout = *op.layout;
    if (nlohmann::json* pages = json_util::find_array(layout.pages_payload, "pages")) {
        for (nlohmann::json& page : *pages) {
            nlohmann::json* widgets = json_util::find_array(page, "widgets");
            if (!widgets) {
                continue;
            }
            for (nlohmann::json& w : *widgets) {
                if (!w.is_object()) {
                    continue;
                }
                const nlohmann::json kept = cfg->get_widget_config(json_util::safe_string(w, "id"));
                if (kept.is_object() && !kept.empty()) {
                    w["config"] = kept;
                }
            }
        }
    }

    // Written before the import, whose own save persists it with the layout.
    set_path(*settings, slot_path, nlohmann::json{{"node", node_before}});
    if (!cfg->import_layout(layout, cols, rows, /*keep_screen_scoped=*/true)) {
        set_path(*settings, slot_path, old_slot);
        return json_reply(400, {{"error", "no page holds a widget this screen can show"}});
    }
    spdlog::info("[WebSetup] Home layout applied from the browser ({}x{} onto {}x{})", layout.cols,
                 layout.rows, cols, rows);
    // A layout from another grid is judged as the import's own port seated it: a
    // port moves and resizes everything, and only what it could not keep is news.
    const bool cross_grid = layout.cols != cols || layout.rows != rows;
    const nlohmann::json ported = cross_grid ? cfg->published_pages() : nlohmann::json();
    const nlohmann::json* seated = cross_grid ? json_util::find_array(ported, "pages") : nullptr;
    return finish_reply(json_util::find_array(layout.pages_payload, "pages"), seated);
}

SetupReply LayoutEndpoint::finish_reply(const nlohmann::json* requested,
                                        const nlohmann::json* ported) {
    if (env_.rebuild) {
        env_.rebuild();
    }
    PanelWidgetConfig* after = env_.home_config();
    const nlohmann::json result = after ? after->published_pages() : nlohmann::json::object();
    const nlohmann::json* resulting = json_util::find_array(result, "pages");
    const nlohmann::json result_pages = resulting ? *resulting : nlohmann::json::array();
    PlacementDiff diff =
        diff_placements(requested ? *requested : nlohmann::json::array(), result_pages);
    if (ported) {
        // Dropped stays judged against the request: a widget the port could not
        // seat and nothing placed afterwards is gone either way.
        const PlacementDiff after_port = diff_placements(*ported, result_pages);
        diff.moved = after_port.moved;
        diff.resized = after_port.resized;
    }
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
    return json_util::find_member(config.get<nlohmann::json>(revert_path(config), nlohmann::json()),
                                  "node") != nullptr;
}

void LayoutEndpoint::set_path(Config& config, const std::string& path,
                              const nlohmann::json& value) {
    if (!value.is_null()) {
        config.set<nlohmann::json>(path, value);
        return;
    }
    // Null erases the key, so a node that was absent is absent again.
    if (!config.exists(path)) {
        return;
    }
    const auto slash = path.rfind('/');
    nlohmann::json& parent = config.get_json(path.substr(0, slash));
    if (parent.is_object()) {
        parent.erase(path.substr(slash + 1));
    }
}

} // namespace helix::web_setup
