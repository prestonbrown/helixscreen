// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "ui_widget_ref.h"

#include "helix_type_tag.h"

#include <cstddef>
#include <functional>
#include <lvgl.h>
#include <string>

namespace helix::ui {

/**
 * @file ui_context_menu.h
 * @brief Generic context menu component for popup menus near widgets
 *
 * Provides the common mechanics for context menus:
 * - Full-screen semi-transparent backdrop (click to dismiss)
 * - Card positioned near the triggering widget (smart left/right/vertical placement)
 * - Action callback dispatch via integer action IDs
 * - safe_delete_deferred() for safe dismissal during event processing
 *
 * Subclasses define their own XML component, subjects, and specific actions.
 *
 * ## Usage:
 * @code
 * class MyContextMenu : public ContextMenu {
 *     HELIX_CONTEXT_MENU_KIND(MyContextMenu)
 * protected:
 *     const char* xml_component_name() const override { return "my_context_menu"; }
 *     const char* menu_card_name() const override { return "context_menu"; }
 *     void on_created(lv_obj_t* menu) override {
 *         // Configure menu-specific widgets after XML creation
 *     }
 * };
 * @endcode
 */
class ContextMenu {
  public:
    using ActionCallback = std::function<void(int action, int item_index)>;

    /** @brief Action id dispatched when the menu is dismissed without a choice */
    static constexpr int kActionCancelled = -1;

    /**
     * @brief Where the card is placed, and what it is placed relative to
     *
     * `ClickPoint`: the card hangs off the captured
     * pointer position and mirrors about it horizontally when it would overflow.
     * It never flips vertically. It is for a tap on a canvas that draws many
     * items, where no widget stands for the one tapped; the card covers the
     * point and so has no caret. A tap on an item's own widget anchors to that
     * widget instead (show_around_widget()).
     *
     * `BelowAnchor` places the card under a widget's rectangle and flips it above
     * when the bottom would fall off screen — what a menu raised by a button
     * needs, so the button itself stays visible.
     *
     * `AroundAnchor` keeps the whole anchor visible: below it, else above,
     * else right of it, else left of it, the first side where the whole card
     * fits inside the bounds less the margin. Below and above centre the card
     * on the anchor; right and left top-align it. When no side fits the card is
     * centred on the anchor, over it. Every mode is clamped to the bounds last.
     *
     * Whatever side the card lands on, a caret on the edge facing the anchor
     * points at it (compute_caret()); a card over its anchor has none.
     */
    enum class AnchorMode {
        ClickPoint,
        BelowAnchor,
        AroundAnchor,
    };

    /** @brief Which side of its anchor an `AroundAnchor` card went; Over when none fit */
    enum class AnchorSide { Below, Above, Right, Left, Over };

    /** @brief Horizontal placement of a `BelowAnchor` card against its anchor */
    enum class AnchorAlign {
        Center, ///< Card centred on the anchor's horizontal midpoint
        Left,   ///< Card's left edge aligned to the anchor's left edge
    };

    /**
     * @brief Card width as a share of the screen, clamped to a pixel range
     *
     * A zero `pct` leaves the card at whatever width its XML declared, which is
     * what a `width="content"` menu wants. Menus whose rows are `width="100%"`
     * must be sized before those children can resolve, so they state a policy.
     *
     * With `fit_content` the card is as wide as its rows ask (content_width(),
     * plus the card's own padding), never narrower than `min`, and `pct` of the
     * screen becomes the ceiling, along with `max` when set and the screen less a
     * margin each side. Text wider than the ceiling ellipsizes in its row.
     * A portrait screen is narrow enough that a menu may want a larger share
     * there: a nonzero `portrait_pct` replaces `pct` as the ceiling in portrait.
     */
    struct CardWidth {
        int pct = 0;
        int min = 0;
        int max = 0;
        bool fit_content = false;
        int portrait_pct = 0;

        [[nodiscard]] bool is_set() const {
            return pct > 0;
        }
    };

    ContextMenu();
    virtual ~ContextMenu();

    /**
     * @brief The menu currently on screen, or nullptr
     *
     * One menu is raised at a time, so the shared XML callbacks (`backdrop_cb`,
     * `close_cb`) resolve their target through this. Maintained by show/hide and by the card's
     * LV_EVENT_DELETE hook, so it cannot outlive the widget it points at.
     */
    [[nodiscard]] static ContextMenu* active();

    /**
     * @brief This menu's concrete type, as a `helix::type_tag<T>()` value
     *
     * The RTTI-free stand-in for `typeid(*this)`, so `active_as<T>()` can
     * downcast without `dynamic_cast` — the firmware builds `-fno-rtti`.
     * Pure rather than defaulted on purpose: a subclass that forgets it fails to
     * compile as abstract, instead of silently answering with its base's tag.
     * Declare it with HELIX_CONTEXT_MENU_KIND(Self).
     */
    [[nodiscard]] virtual std::size_t kind_tag() const = 0;

    /**
     * @brief The menu currently on screen, if it is a `T`
     *
     * The downcast every subclass callback needs: the registry holds a base
     * pointer, but a menu's own XML callbacks act on their own type. One helper
     * rather than a `dynamic_cast` open-coded at each of the ~40 callback sites.
     *
     * **Exact-type match, unlike `dynamic_cast`.** A menu whose
     * kind tag is a *derived* type's does not answer to its base's `active_as<>`.
     * Every subclass today is a direct leaf of ContextMenu, so the two agree; if
     * an intermediate class is ever introduced, code must ask for the leaf type
     * (or the intermediate must dispatch on the tag itself).
     */
    template <typename T> [[nodiscard]] static T* active_as() {
        ContextMenu* a = active();
        return (a != nullptr && a->kind_tag() == helix::type_tag<T>()) ? static_cast<T*>(a)
                                                                       : nullptr;
    }

    /**
     * @brief Register the shared XML event callbacks
     *
     * Wires `context_menu_backdrop_cb` and `context_menu_close_cb`, which every
     * menu's XML references instead of declaring a per-menu pair. Call once at
     * startup, before any menu XML is parsed.
     *
     * Deliberately not named `register_xml_callbacks` — that is a free helper in
     * this namespace (ui_callback_helpers.h) which the subclasses call, and a
     * member of the same name would hide it inside every one of them.
     */
    static void register_shared_callbacks();

    ContextMenu(const ContextMenu&) = delete;
    ContextMenu& operator=(const ContextMenu&) = delete;

    ContextMenu(ContextMenu&& other) noexcept;
    ContextMenu& operator=(ContextMenu&& other) noexcept;

    /**
     * @brief Show context menu near a widget
     * @param parent Parent screen for the menu
     * @param item_index Index of the item this menu is for
     * @param near_widget Widget to position menu near
     * @return true if menu was shown successfully
     */
    bool show_near_widget(lv_obj_t* parent, int item_index, lv_obj_t* near_widget);

    /**
     * @brief Show the menu under a widget, flipping above it when it would overflow
     *
     * The `AnchorMode::BelowAnchor` counterpart to show_near_widget(). Use it when
     * the menu is raised by a button or a card whose rectangle — not the exact
     * pixel tapped — is what the menu should hang off.
     *
     * @param parent      Parent screen for the backdrop
     * @param item_index  Index of the item this menu is for, or -1
     * @param anchor      Widget whose rectangle the card is placed against
     * @param align       Horizontal placement against that rectangle
     */
    bool show_below_widget(lv_obj_t* parent, int item_index, lv_obj_t* anchor,
                           AnchorAlign align = AnchorAlign::Center);

    /**
     * @brief Show the menu beside a widget without covering it
     *
     * The `AnchorMode::AroundAnchor` counterpart to show_below_widget(), for a
     * menu about the widget it is anchored to, which must stay in view.
     */
    bool show_around_widget(lv_obj_t* parent, int item_index, lv_obj_t* anchor);

    /** @brief show_below_widget() for a menu that is not about an indexed item */
    bool show_below_widget(lv_obj_t* parent, lv_obj_t* anchor,
                           AnchorAlign align = AnchorAlign::Center) {
        return show_below_widget(parent, -1, anchor, align);
    }

    /**
     * @brief Set the click point for positioning (call before show)
     * Captures the display-coordinate click point from the triggering event.
     * It serves the next show only: hide() clears it.
     */
    void set_click_point(lv_point_t point) {
        click_point_ = point;
        has_click_point_ = true;
    }

    /**
     * @brief Hide the context menu
     *
     * The widget is deleted asynchronously, but `menu_` is cleared synchronously —
     * `safe_delete_deferred()` takes its pointer by reference. So is_visible() is
     * false the moment this returns, which is what the `show_*()` guards rely on.
     */
    void hide();

    /**
     * @brief Check if menu is currently visible
     */
    [[nodiscard]] bool is_visible() const {
        return menu_ != nullptr;
    }

    /**
     * @brief Get item index the menu is currently shown for
     */
    [[nodiscard]] int get_item_index() const {
        return item_index_;
    }

    /**
     * @brief Set callback for menu actions
     */
    void set_action_callback(ActionCallback callback);

  protected:
    /**
     * @brief Get the XML component name for this menu
     * Subclasses must override to provide their menu's XML component.
     */
    virtual const char* xml_component_name() const = 0;

    /**
     * @brief Get the name of the card widget inside the XML for positioning
     * Default: "context_menu"
     */
    virtual const char* menu_card_name() const {
        return "context_menu";
    }

    /**
     * @brief Called after the menu XML is created, before positioning
     *
     * Subclasses override to configure menu-specific widgets (dropdowns, headers,
     * generated rows). The argument is the **backdrop**, not the card — reach the
     * card and everything under it with `lv_obj_find_by_name()`.
     *
     * The backdrop has been laid out by the time this runs, so measuring against it
     * is safe. The card has not been positioned yet, and its final height is not
     * known until the rows added here have been measured.
     */
    virtual void on_created(lv_obj_t* backdrop) {
        (void)backdrop;
    }

    /**
     * @brief Called by hide() while the menu is still up, on every path that hides it
     *
     * A row pick, the backdrop, the close button and an owner's teardown go through hide(). A
     * menu that holds resources beside its widgets (preview canvases) frees them here. Two
     * paths do not reach a subclass's override: ~ContextMenu() calls hide() after the subclass
     * is gone, so a subclass frees its own in its destructor; and a screen swap deletes the
     * menu without hide(), which only an LV_EVENT_DELETE handler on the menu sees.
     */
    virtual void on_hide() {}

    /**
     * @brief Card width policy, applied before the card's children resolve
     * Default: leave the width the XML declared.
     */
    virtual CardWidth card_width() const {
        return {};
    }

    /**
     * @brief Width the card's rows need, inside the card's padding
     *
     * Read only under a `fit_content` policy, after on_created(), so a menu that
     * builds its rows there can measure them. Default: nothing to fit.
     */
    virtual int32_t content_width() const {
        return 0;
    }

    /**
     * @brief How wide @p row must be to show @p text in @p label without dots
     *
     * A dotted label reports its clipped width, and its own text may already
     * carry the dots, so the text is measured from the caller's copy. The label
     * may be the row's child or nested in one (a text column); every other
     * visible child counts at its laid-out width, plus the row's padding, the
     * padding from the label out to the row and the flex gaps between children.
     * The caller lays the row out first (once, for a whole set of rows).
     */
    [[nodiscard]] static int32_t row_width_for_text(lv_obj_t* row, lv_obj_t* label,
                                                    const char* text);

    /**
     * @brief Called when the backdrop is clicked (before hide)
     *
     * This is where a menu states what a tap outside it means. The default is
     * cancel — dispatch `kActionCancelled` and take no action — which is right
     * for a menu whose whole job is choosing one item.
     *
     * A *configure* menu whose controls already apply live has nothing to cancel,
     * so it overrides this to commit and hide instead. Getting that wrong is not
     * cosmetic: a configure menu that cancels here silently discards the user's
     * changes on a tap outside it.
     */
    virtual void on_backdrop_clicked();

    /**
     * @brief Called when the card's own close/Done control is clicked
     * Default: same as a backdrop click, so a menu need only override one of them.
     */
    virtual void on_close_clicked();

    /**
     * @brief Dispatch an action and hide the menu
     * Captures callback, hides, then invokes with action + item_index.
     */
    void dispatch_action(int action);

    // Accessors for subclass use
    /** @brief The backdrop — the whole menu, card included */
    [[nodiscard]] lv_obj_t* menu() const {
        return menu_;
    }
    /** @brief The card inside the backdrop, or nullptr if the XML has no such name */
    [[nodiscard]] lv_obj_t* card() const;
    [[nodiscard]] lv_obj_t* parent() const {
        return parent_;
    }

    /**
     * @brief `pct` percent of the height of the screen this menu is on
     *
     * The measurement every picker needs to cap a scrolling list, and one that is
     * easy to get wrong: the backdrop's own height reads 0 until it has been laid
     * out, so the fraction must come off the screen.
     */
    [[nodiscard]] int32_t screen_height_pct(int pct) const;

  private:
    WidgetRef menu_;
    lv_obj_t* parent_ = nullptr;
    int item_index_ = -1;
    lv_point_t click_point_ = {0, 0};
    bool has_click_point_ = false;
    AnchorMode anchor_mode_ = AnchorMode::ClickPoint;
    AnchorAlign anchor_align_ = AnchorAlign::Center;
    WidgetRef anchor_widget_;
    ActionCallback action_callback_;

    /** @brief The menu currently on screen — see active() */
    static inline ContextMenu* s_active_ =
        nullptr; // ACTIVE_INSTANCE_OK: registry behind active_as<T>()

    /** @brief Shared body behind the show_*_widget() calls */
    bool show_impl(lv_obj_t* parent, int item_index, lv_obj_t* anchor, AnchorMode mode,
                   AnchorAlign align);

    /** @brief Take over another menu's widgets (move ctor/assign) */
    void adopt_from(ContextMenu& other);

    /** @brief The two XML callbacks every menu shares; both route through active() */
    static void backdrop_cb(lv_event_t* e);
    static void close_cb(lv_event_t* e);

    /** @brief Apply card_width() to the card, before its children resolve */
    void apply_card_width(lv_obj_t* menu_card);

    /** @brief Apply a `fit_content` card_width() once on_created() has built the rows */
    void apply_fit_card_width(lv_obj_t* menu_card);

    /**
     * @brief Name of the optional column-group container inside a menu card
     *
     * A card that wants the side-by-side fallback wraps its action groups in a
     * container with this name, one child per group. Cards without it are simply
     * never reflowed.
     */
    static constexpr const char* kColumnsName = "menu_columns";

    /**
     * @brief Name of the optional column of plugin rows inside a menu card
     *
     * When the card is taller than the screen allows, this column gives up the
     * excess and scrolls on its own, so the app's own columns stay in view.
     */
    static constexpr const char* kPluginColumnName = "col_plugins";

    /// Shortest a scrolling plugin column gets: its heading and two rows.
    static constexpr int32_t kPluginColumnMinRows = 3;

    /** @brief Name of a column group's heading block (label + rule), if it has one */
    static constexpr const char* kColumnHeadingName = "col_heading";

    /** @brief Shortest a row can be and still plausibly be a tap target, in px */
    static constexpr int32_t kMinTappableH = 8;

    /**
     * @brief Widen every tappable row to the width of the container holding it
     * Makes a row clickable across the full menu width rather than only across the
     * width of its own text. Runs after on_created() so it sees the final row set.
     */
    static void stretch_rows_to_card(lv_obj_t* menu_card);

    /** @brief stretch_rows_to_card() for one container's direct children */
    static void stretch_rows_in(lv_obj_t* container);

    /**
     * @brief Keep the card inside the screen, going side-by-side if it must
     *
     * Stacked column groups are the default. If the stacked card would not fit the
     * backdrop (less a margin top and bottom), the group container flips to a row so
     * the groups sit side by side, wrapping the groups that do not fit the width
     * onto a second line (decide_column_flow()); if even that overflows, the card is
     * capped and made scrollable.
     */
    static void fit_card_to_screen(lv_obj_t* menu_card);

    /**
     * @brief Hide column groups left with no visible action, and lone headings
     *
     * A group whose actions were all hidden becomes a heading over nothing. And a
     * group heading only earns its space when a sibling group is showing too —
     * alone it just restates the card header.
     */
    static void tidy_column_groups(lv_obj_t* columns);

    /**
     * @brief Place the card against whichever anchor show_impl() was given
     */
    void position_card(lv_obj_t* menu_card);

  public:
    /// How a card's column groups flow.
    enum class ColumnFlow {
        Stacked, ///< one list, top to bottom
        Row,     ///< side by side
        RowWrap, ///< side by side, the groups that do not fit wrapping to a second line
    };

    /**
     * @brief The flow fit_card_to_screen() gives a card's column groups
     *
     * Stacked while the stacked card fits @p avail_h; else side by side while the
     * row of groups fits @p avail_w; else side by side and wrapping, so a third
     * group on a narrow portrait screen goes under the first two rather than off
     * the edge.
     *
     * @param stacked_h The card's height with its groups stacked
     * @param row_w     The card's width with its groups side by side
     * @param avail_w   The backdrop's width, less the margin each side
     * @param avail_h   The backdrop's height, less the margin top and bottom
     */
    static ColumnFlow decide_column_flow(int32_t stacked_h, int32_t row_w, int32_t avail_w,
                                         int32_t avail_h);

    /**
     * @brief Card width for @p policy, factored out so it can be tested
     *
     * Without `fit_content`: `pct` of @p screen_w clamped to [min, max].
     * With it: @p content_w, raised to `min`, then capped at `pct` of the screen
     * (`portrait_pct` when @p portrait and it is set), at `max` when set, and at
     * the screen less @p margin each side. The cap wins over `min`, so the card
     * never leaves the screen.
     */
    static int32_t compute_card_width(const CardWidth& policy, int32_t screen_w, int32_t content_w,
                                      int32_t margin, bool portrait);

    /**
     * @brief Geometry of position_card(), factored out so it can be tested
     *
     * Pure arithmetic in backdrop-local coordinates — no LVGL state — so the
     * placement rules can be exercised without building a screen.
     *
     * @param card    Card size
     * @param anchor  Anchor rect (BelowAnchor) or a zero-size rect at the click
     *                point (ClickPoint), both backdrop-local
     * @param bounds  Backdrop size
     * @param margin  Smallest gap between card and backdrop edge
     * @param gap     Gap between card and anchor in BelowAnchor and AroundAnchor mode
     * @param side    Optional; receives the side of the anchor the placed card
     *                ended up on, read off the final rectangle (side_of_anchor(),
     *                preferring the side it was placed on) so a clamp that pushes
     *                the card over its anchor reports Over. ClickPoint always
     *                reports Over: its card has no caret
     */
    static lv_point_t compute_card_pos(lv_point_t card, lv_area_t anchor, lv_point_t bounds,
                                       int32_t margin, int32_t gap, AnchorMode mode,
                                       AnchorAlign align, AnchorSide* side = nullptr);

    /**
     * @brief Which side of @p anchor the @p card rectangle lies on
     *
     * @p prefer when the card clears the anchor on that side: a card placed to
     * the right of a small anchor and clamped down past it clears it on two
     * sides, and the one it was placed on is the edge its caret belongs on. Otherwise the
     * first side it clears of Below, Above, Right, Left, else Over. Both
     * rectangles are inclusive LVGL areas in one coordinate space; a click point
     * is a zero-size area.
     */
    static AnchorSide side_of_anchor(lv_area_t card, lv_area_t anchor,
                                     AnchorSide prefer = AnchorSide::Over);

    /**
     * @brief Where a card's caret sits, the small triangle pointing at its anchor
     *
     * `side` is the card's side of its anchor, which names the edge: Below puts
     * the caret on the card's top edge, Above on its bottom, Right on its left,
     * Left on its right. Over means no caret.
     */
    struct CaretPlacement {
        AnchorSide side = AnchorSide::Over;
        /// Caret centre along its edge, from the card's left (top/bottom edge)
        /// or top (left/right edge), in card-local px
        int32_t offset = 0;

        [[nodiscard]] bool visible() const {
            return side != AnchorSide::Over;
        }
    };

    /**
     * @brief Place the caret on @p card's edge facing @p anchor
     *
     * Centred on the anchor's midpoint along that edge, then clamped so the
     * caret's base (2 x @p caret_h wide, its sides at 45 degrees) stays clear of
     * the card's corner radius. An edge too short for that gets the caret at its
     * middle. Pure arithmetic, so it is tested without rendering.
     *
     * @param card    The placed card, inclusive area
     * @param anchor  The anchor rectangle, or a zero-size area at the click point
     * @param side    The card's side of the anchor (side_of_anchor())
     * @param radius  The card's corner radius
     * @param caret_h How far the caret's tip stands off the card edge
     */
    static CaretPlacement compute_caret(lv_area_t card, lv_area_t anchor, AnchorSide side,
                                        int32_t radius, int32_t caret_h);

  private:
    /**
     * @brief Draw @p caret on @p menu_card from now on, in the card's own colours
     *
     * The geometry lives on the card (freed with it), so the caret redraws with
     * the card and never reads a menu object that may have moved or gone.
     */
    static void attach_caret(lv_obj_t* menu_card, CaretPlacement caret, int32_t caret_h);
};

/**
 * @brief Declare a context menu's concrete kind, for ContextMenu::active_as()
 *
 * One line in every concrete subclass body: `HELIX_CONTEXT_MENU_KIND(MyMenu)`,
 * where the argument is the class being declared. Emits no access specifier, so
 * it can sit anywhere in the body without moving the section it lands in. The
 * override may therefore be private — harmless, because every call goes through
 * ContextMenu's own public declaration, which is what active_as<>() holds.
 */
#define HELIX_CONTEXT_MENU_KIND(T)                                                                 \
    std::size_t kind_tag() const override {                                                        \
        return helix::type_tag<T>();                                                               \
    }

} // namespace helix::ui
