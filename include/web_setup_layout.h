// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "home_layout_share.h"
#include "panel_widget_registry.h"
#include "remote_screen_http_server.h"

#include <chrono>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "hv/json.hpp" // JSON_HPP_OK: ParsedLayout and the pending op hold json by value

namespace helix {

class Config;
class PanelWidgetConfig;

/// Web Setup's home layout API (docs/devel/plans/2026-11-30-web-setup-design.md,
/// "Phase 1 wire contract"). Spans and positions on the wire are grid tracks.
namespace web_setup {

/// Settings key, under the active printer's node (Config::df()), holding the
/// layout the last web apply replaced, as a home_layout::build_payload value.
inline constexpr const char* kRevertKey = "home_layout_revert";

/// The wire id of a catalog category ("print_status", "plugins").
const char* category_id(WidgetCategory category);

/// The display as GET api/layout reports it, in logical screen pixels.
struct ScreenGeometry {
    int w = 0;
    int h = 0;
    /// The home widget grid's content box.
    int content_x = 0;
    int content_y = 0;
    int content_w = 0;
    int content_h = 0;
    /// Width of a navbar beside the content; 0 when it is hidden or not a side column.
    int nav_w = 0;
};

/// Everything GET api/layout reports besides the registry, which it reads itself.
struct SchemaInputs {
    std::string app_version;
    ScreenGeometry screen;
    int cols = 0;
    int rows = 0;
    bool edit_session_open = false;
    bool printing = false;
    bool can_revert = false;
    bool apply_pending = false;
    /// PanelWidgetConfig::published_pages().
    nlohmann::json published_pages;
    /// True when this printer lacks the hardware @p def needs; null reads as available.
    std::function<bool(const PanelWidgetDef&)> gated;
};

/// The GET api/layout body: the screen, the grid, the widget catalog from the
/// registry (runtime definitions included) and the current pages.
nlohmann::json build_schema(const SchemaInputs& in);

/// A POST api/layout body (`{"grid":{"cols","rows"},"main_page_index","pages"}`) as
/// a layout that keeps its screen-scoped widgets, or nullopt with @p error set to
/// why it is malformed.
std::optional<home_layout::ParsedLayout> parse_apply_body(const std::string& body,
                                                          std::string& error);

/// The requested widgets the device did not seat as asked. A requested placed
/// widget (enabled, col and row >= 0) that is not placed on any result page is
/// dropped; one placed with another span is resized; one on another page or
/// cell is moved. Both arguments are `pages` arrays; ids are listed once.
struct PlacementDiff {
    std::vector<std::string> moved;
    std::vector<std::string> resized;
    std::vector<std::string> dropped;
};
PlacementDiff diff_placements(const nlohmann::json& requested_pages,
                              const nlohmann::json& result_pages);

/// @p requested_pages (a `pages` array placed on a @p from_cols x @p from_rows grid)
/// as the import seats them on a @p cols x @p rows grid: through the same porter,
/// page by page, an entry it cannot seat left at -1. What a cross-grid apply asked
/// for in this grid's coordinates, so its diff names only what the port could not
/// keep.
nlohmann::json port_requested_pages(const nlohmann::json& requested_pages, int from_cols,
                                    int from_rows, int cols, int rows);

/**
 * @brief One Web Setup request handed from the HTTP thread to the UI thread.
 *
 * Shared by both. The HTTP side waits for the answer; when it gives up before
 * the UI thread has started the work, the work is abandoned and never runs, so
 * a timeout answer means nothing changed. Work the UI thread has started is
 * always waited for.
 */
class RequestHandoff {
  public:
    /// UI thread: true when the request is still wanted, and from then on the
    /// HTTP side waits for finish(). False when it was abandoned.
    bool begin();
    /// UI thread: the answer to a begun request.
    void finish(SetupReply reply);
    /// HTTP thread: the answer, or nullopt when @p give_up() turned true (checked
    /// every @p slice) before the UI thread began; the request is then abandoned.
    std::optional<SetupReply> wait(const std::function<bool()>& give_up,
                                   std::chrono::milliseconds slice);

  private:
    std::mutex mutex_;
    std::condition_variable cv_;
    bool started_ = false;
    bool abandoned_ = false;
    bool done_ = false;
    SetupReply reply_;
};

/// The content type to serve a file of the setup page as, or nullptr when @p name
/// is not one: a plain name of [A-Za-z0-9._-] with no "..", ending .html, .js,
/// .css or .svg.
const char* static_content_type(const std::string& name);

/**
 * @brief The layout routes, run on the UI thread.
 *
 * Everything it touches (the home PanelWidgetConfig, settings, the home panel)
 * belongs to the UI thread; the screen server hands requests here through
 * ui::queue_update. An apply that would rebuild home under an open modal,
 * picker or widget overlay is held (202) and run by tick() once it closes;
 * a newer apply or revert replaces it, and a printer switch drops it.
 */
class LayoutEndpoint {
  public:
    struct Env {
        /// The home panel's config, or null when there is none yet.
        std::function<PanelWidgetConfig*()> home_config;
        /// settings.json, holding the revert slot.
        std::function<Config*()> settings;
        /// Rebuilding home now would close something the user has open.
        std::function<bool()> would_close_ui;
        /// Rebuild home from its saved config.
        std::function<void()> rebuild;
        std::function<bool()> printing;
        /// The display, the home grid's content box and the navbar width.
        std::function<ScreenGeometry()> screen;
        std::function<bool(const PanelWidgetDef&)> gated;
        std::string app_version;
    };

    explicit LayoutEndpoint(Env env);

    SetupReply handle(SetupRoute route, const std::string& body);
    /// Run the held apply or revert once nothing on screen would close under it.
    void tick();
    /// Forget a held apply or revert (the server stopped, the printer changed).
    void drop_pending();
    bool pending() const {
        return pending_.has_value();
    }

  private:
    enum class OpKind { Apply, Revert };
    struct Op {
        OpKind kind;
        std::optional<home_layout::ParsedLayout> layout; ///< Apply only.
        /// The active printer when it was asked for: a held op is that printer's.
        std::string printer_id;
    };

    SetupReply get_layout();
    SetupReply submit(Op op);
    SetupReply run(const Op& op);
    std::string revert_path(Config& config) const;
    bool can_revert(Config& config) const;
    void set_revert_slot(Config& config, const nlohmann::json& value);

    Env env_;
    std::optional<Op> pending_;
};

} // namespace web_setup
} // namespace helix
