// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "json_fwd.h"
#include "spdlog/spdlog.h"

#include <mutex>
#include <random>
#include <string>
#include <vector>

#include "hv/json.hpp" // JSON_HPP_OK: data held by value

namespace helix {

/**
 * @brief Printing tip data structure
 *
 * Represents a single tip from the tips database with all metadata.
 */
struct PrintingTip {
    std::string id;
    std::string title;
    std::string content;
    std::vector<std::string> tags;
    std::string difficulty; // "beginner", "intermediate", "advanced"
    std::string priority;   // "high", "medium", "low"
    std::vector<std::string> related_settings;
    std::string category; // Category name for easy reference
    std::string heading;  // Detail dialog title when it differs from `title`; empty uses `title`
};

/**
 * @brief Manager for 3D printing tips database
 *
 * Thread-safe singleton that loads and retrieves printing tips from a JSON
 * database. Picks random tips without repeats for "tip of the day" features.
 */
class TipsManager {
  private:
    static TipsManager* instance;
    std::string path;
    json data;
    std::vector<PrintingTip> tips_cache;
    std::vector<std::string> viewed_tip_ids_; // Session tracking for unique tips
    bool load_attempted_ = false;             // ensure_loaded() runs once, pass or fail
    // Derived from `data` at load so the DOM can be released. Categories are
    // stored rather than re-derived from tips_cache because a category whose
    // tips array is missing or empty contributes no cache entries but must
    // still appear in the list.
    std::vector<std::string> categories_;
    std::string version_ = "unknown";
    std::mutex tips_mutex;
    std::mt19937 random_generator;

    /**
     * @brief Parse JSON and build tips cache
     *
     * Converts JSON structure to vector of PrintingTip structs for fast access.
     */
    void build_tips_cache();

    /**
     * @brief Parse the tips database on first use.
     *
     * Boot does not parse the 105 KB JSON file, since many sessions never
     * display the widget. Idempotent, and takes no lock itself -- init() does.
     */
    void ensure_loaded();

    /**
     * @brief Convert JSON tip object to PrintingTip struct
     */
    PrintingTip json_to_tip(const json& tip_json, const std::string& category);

  public:
    TipsManager();
    TipsManager(TipsManager& o) = delete;
    void operator=(const TipsManager&) = delete;

    /**
     * @brief Initialize tips manager from JSON file
     *
     * Loads and parses the tips database. Call this once at startup.
     *
     * @param tips_path Path to printing_tips.json file
     * @return true if loaded successfully, false on error
     */
    bool init(const std::string& tips_path);

    /**
     * @brief Get a random unique tip (session-aware, no repeats)
     *
     * Returns a random tip that hasn't been shown yet in this session.
     * Automatically resets viewed list when all tips have been shown.
     *
     * @return Random PrintingTip not previously viewed, or empty tip if database is empty
     */
    PrintingTip get_random_unique_tip();

    /**
     * @brief Get all tips in a category
     *
     * @param category Category name
     * @return Vector of tips in category (empty if category not found)
     */
    std::vector<PrintingTip> get_tips_by_category(const std::string& category);

    /**
     * @brief Get all category names
     *
     * @return Vector of category names
     */
    std::vector<std::string> get_all_categories();

    /**
     * @brief Get total number of tips
     *
     * @return Total tips in database
     */
    size_t get_total_tips();

    /**
     * @brief Get every tip's title, in database order
     */
    std::vector<std::string> get_all_titles();

    /**
     * @brief Get database version
     *
     * @return Version string from JSON
     */
    std::string get_version();

    /**
     * @brief Singleton accessor
     *
     * @return Pointer to TipsManager instance
     */
    static TipsManager* get_instance();

    /// Lets the shared test fixture return the singleton, once a case has used
    /// it, to its never-loaded state (tests/test_helpers/tips_manager_test_access.h).
    friend struct TipsManagerTestAccess;
};

} // namespace helix
