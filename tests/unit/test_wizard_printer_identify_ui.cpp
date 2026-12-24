// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_selector_model.h"
#include "ui_wizard.h"
#include "ui_wizard_printer_identify.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/printer_capture.h"
#include "../test_helpers/printer_state_test_access.h"
#include "../test_helpers/wizard_printer_identify_test_access.h"
#include "app_globals.h"
#include "config.h"
#include "lvgl/lvgl.h"
#include "moonraker_api.h"
#include "printer_detector.h"
#include "printer_discovery.h"
#include "wizard_config_paths.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <string>
#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::ui::filter_selector_entries;
using helix::ui::group_selector_entries;
using helix::ui::selector_group_name;
using helix::ui::SelectorEntry;
using helix::wizard::StepId;

namespace {

constexpr int kViewTiles = 0;

constexpr int kViewVendor = 1;

constexpr int kViewSearch = 2;

constexpr int kViewCandidates = 3;

std::vector<helix::ui::SelectorEntry> detector_entries() {
    std::vector<helix::ui::SelectorEntry> entries;
    const auto& list = PrinterDetector::get_list_entries("");
    entries.reserve(list.size());
    for (size_t i = 0; i < list.size(); ++i) {
        entries.push_back({list[i].name, list[i].manufacturer, static_cast<int>(i)});
    }
    return entries;
}

class WizardPrinterIdentifyUIFixture : public LVGLUITestFixture {
  public:
    WizardPrinterIdentifyUIFixture() {
        open();
    }

  protected:
    // For fixtures that prepare what the step detects before it opens.
    struct DeferOpen {};
    explicit WizardPrinterIdentifyUIFixture(DeferOpen) {}

    void open() {
        wizard = ui_wizard_create(test_screen());
        if (!wizard) {
            spdlog::error("[WizardPrinterIdentifyUIFixture] Failed to create wizard!");
            return;
        }
        lv_obj_t* content = lv_obj_find_by_name(wizard, "wizard_content");
        if (!content) {
            spdlog::warn(
                "[WizardPrinterIdentifyUIFixture] XML components not loaded, skipping navigation");
            return;
        }

        ui_wizard_navigate_to_step(StepId::PrinterIdentify);
        ready_ = (lv_obj_find_by_name(wizard, "printer_type_list") != nullptr) &&
                 (lv_obj_find_by_name(wizard, "vendor_tiles") != nullptr) &&
                 (lv_obj_find_by_name(wizard, "printer_search_input") != nullptr);
        step_root = wizard;
    }

  public:
    ~WizardPrinterIdentifyUIFixture() {
        if (ready_) {
            get_wizard_printer_identify_step()->cleanup();
        }
        // Do NOT call lv_obj_delete(wizard) - lv_deinit() in LVGLTestFixture
        // handles widget tree cleanup.
        wizard = nullptr;
    }

    void require_ready() {
        if (!ready_) {
            SKIP("XML infrastructure not available (ui_integration test)");
        }
    }

    // The step root the helpers search below. Tests that re-create the step
    // onto their own parent repoint this first.
    lv_obj_t* step_root = nullptr;

    lv_obj_t* rows_container() {
        return lv_obj_find_by_name(step_root, "printer_type_list");
    }

    lv_obj_t* tiles_container() {
        return lv_obj_find_by_name(step_root, "vendor_tiles");
    }

    lv_obj_t* search_input() {
        return lv_obj_find_by_name(step_root, "printer_search_input");
    }

    int view() {
        lv_subject_t* subject = lv_xml_get_subject(nullptr, "wizard_printer_view");
        REQUIRE(subject != nullptr);
        return lv_subject_get_int(subject);
    }

    // Rows of printer_type_list in list order.
    std::vector<lv_obj_t*> rows() {
        std::vector<lv_obj_t*> result;
        lv_obj_t* container = rows_container();
        REQUIRE(container != nullptr);
        const uint32_t count = lv_obj_get_child_count(container);
        for (uint32_t i = 0; i < count; ++i) {
            result.push_back(lv_obj_get_child(container, static_cast<int32_t>(i)));
        }
        return result;
    }

    std::string row_name(lv_obj_t* row) {
        lv_obj_t* label = lv_obj_get_child(row, 0);
        REQUIRE(label != nullptr);
        return lv_label_get_text(label);
    }

    // Rows not hidden by the active view filter.
    std::vector<lv_obj_t*> visible_rows() {
        auto all = rows();
        all.erase(std::remove_if(all.begin(), all.end(),
                                 [](lv_obj_t* row) { return lv_obj_is_hidden(row); }),
                  all.end());
        return all;
    }

    lv_obj_t* tile_for(const std::string& vendor) {
        lv_obj_t* tiles = tiles_container();
        REQUIRE(tiles != nullptr);
        const uint32_t count = lv_obj_get_child_count(tiles);
        for (uint32_t i = 0; i < count; ++i) {
            lv_obj_t* tile = lv_obj_get_child(tiles, static_cast<int32_t>(i));
            lv_obj_t* label = lv_obj_get_child(tile, 0);
            if (label && lv_streq(lv_label_get_text(label), vendor.c_str())) {
                return tile;
            }
        }
        return nullptr;
    }

    lv_obj_t* wizard = nullptr;
    bool ready_ = false;
};

// The step opened against a connected printer: the discovery it detects and
// the type the config holds when it opens.
class WizardPrinterIdentifyDetectFixture : public WizardPrinterIdentifyUIFixture {
  protected:
    WizardPrinterIdentifyDetectFixture(const std::vector<std::string>& objects,
                                       const std::string& hostname, const std::string& kinematics,
                                       const std::string& saved_type, float bed = 0)
        : WizardPrinterIdentifyUIFixture(DeferOpen{}) {
        Config* config = Config::get_instance();
        saved_type_ = config->get<std::string>(config->df() + helix::wizard::PRINTER_TYPE, "");
        saved_name_ = config->get<std::string>(config->df() + helix::wizard::PRINTER_NAME, "");
        config->set<std::string>(config->df() + helix::wizard::PRINTER_TYPE, saved_type);

        helix::PrinterDiscovery& hardware = helix::writable_hardware(*api());
        hardware.parse_objects(nlohmann::json(objects));
        hardware.set_printer_objects(objects);
        hardware.set_hostname(hostname);
        hardware.parse_config_keys(nlohmann::json{{"printer", {{"kinematics", kinematics}}}});
        if (bed > 0) {
            const nlohmann::json axis = {{"position_min", 0.0}, {"position_max", bed}};
            REQUIRE(hardware.parse_build_volume({{"stepper_x", axis}, {"stepper_y", axis}}));
        }
        set_moonraker_api(api());

        // The step detects once per printer; make it detect this one. A saved
        // type survives only a first detection, which a printer change is not.
        WizardPrinterIdentifyStepTestAccess::forget_printer(*get_wizard_printer_identify_step(),
                                                            !saved_type.empty());
        open();
    }

  public:
    ~WizardPrinterIdentifyDetectFixture() {
        close_step();
        set_moonraker_api(nullptr);
        // The next fixture opens without a printer and must list every machine.
        WizardPrinterIdentifyStepTestAccess::forget_printer(*get_wizard_printer_identify_step());
        Config* config = Config::get_instance();
        config->set<std::string>(config->df() + helix::wizard::PRINTER_TYPE, saved_type_);
        config->set<std::string>(config->df() + helix::wizard::PRINTER_NAME, saved_name_);
    }

    // Leaves the step once, the way Back or Next does.
    void close_step() {
        if (ready_) {
            get_wizard_printer_identify_step()->cleanup();
            ready_ = false;
        }
    }

    int selected_index() {
        lv_subject_t* subject = lv_xml_get_subject(nullptr, "printer_type_selected");
        REQUIRE(subject != nullptr);
        return lv_subject_get_int(subject);
    }

    bool next_enabled() {
        lv_subject_t* subject = lv_xml_get_subject(nullptr, "connection_test_passed");
        REQUIRE(subject != nullptr);
        return lv_subject_get_int(subject) == 1;
    }

    std::string saved_type_;
    std::string saved_name_;
};

// A K2 whose hostname names neither model and whose config declares no bed:
// the detector cannot tell the K2 Plus from the K2 Pro.
class WizardPrinterIdentifyTiedFixture : public WizardPrinterIdentifyDetectFixture {
  public:
    WizardPrinterIdentifyTiedFixture() : WizardPrinterIdentifyTiedFixture({}, "") {}

  protected:
    /// @p extra_objects join the K2 discovery; @p saved_type is the type the
    /// config holds when the step opens.
    WizardPrinterIdentifyTiedFixture(const std::vector<std::string>& extra_objects,
                                     const std::string& saved_type)
        : WizardPrinterIdentifyDetectFixture(k2_objects(extra_objects), "creality-k2", "corexy",
                                             saved_type) {}

  private:
    static std::vector<std::string> k2_objects(const std::vector<std::string>& extra_objects) {
        std::vector<std::string> objects = {"extruder",
                                            "heater_bed",
                                            "box",
                                            "motor_control",
                                            "fan_feedback",
                                            "load_ai",
                                            "filament_rack",
                                            "heater_generic chamber_heater",
                                            "temperature_sensor chamber_temp"};
        objects.insert(objects.end(), extra_objects.begin(), extra_objects.end());
        return objects;
    }
};

// A Kobra X saved as the Kobra 3 V2 it was set up as before the database knew
// it, opened from the type mismatch review's Choose Model.
class WizardPrinterIdentifyKobraXFixture : public WizardPrinterIdentifyDetectFixture {
  public:
    WizardPrinterIdentifyKobraXFixture()
        : WizardPrinterIdentifyDetectFixture(capture_objects(), "kobrian-kx-000000", "cartesian",
                                             "Anycubic Kobra 3 V2") {}

  private:
    static std::vector<std::string> capture_objects() {
        const nlohmann::json capture =
            helix::test::load_printer_capture("anycubic_kobra_x_kobrian");
        std::vector<std::string> objects;
        for (const auto& name : capture.at("printer_objects")) {
            objects.push_back(name.get<std::string>());
        }
        return objects;
    }
};

// A K1 Max capture: a 308 mm bed, no hostname and no CFS box leave detection naming a
// printer below the autosave bar.
class WizardPrinterIdentifyWeakFixture : public WizardPrinterIdentifyDetectFixture {
  public:
    WizardPrinterIdentifyWeakFixture()
        : WizardPrinterIdentifyDetectFixture(capture_objects(), "localhost", "corexy", "", 308) {}

  private:
    static std::vector<std::string> capture_objects() {
        const nlohmann::json capture =
            helix::test::load_printer_capture("creality_k1_max_generic_host");
        std::vector<std::string> objects;
        for (const auto& name : capture.at("printer_objects")) {
            objects.push_back(name.get<std::string>());
        }
        return objects;
    }
};

// The same K2 on k2-improvements, opened from the type mismatch review with the
// stock K2 Plus saved: the mod entries tie, and the saved model names one.
class WizardPrinterIdentifySavedTieFixture : public WizardPrinterIdentifyTiedFixture {
  public:
    WizardPrinterIdentifySavedTieFixture()
        : WizardPrinterIdentifyTiedFixture(
              {"gcode_macro _START_PRINT_VARS", "gcode_macro START_PRINT"}, "Creality K2 Plus") {}
};

// A slice of the real printer list shape: real machines carry a manufacturer,
// the pseudo-machines ("Custom/Other", "Unknown") carry none. "PFA Micron"
// stands in for the vendors whose model names do not contain the vendor
// string (PrintersForAnts, Positron3D): label-only matching misses those.
std::vector<SelectorEntry> sample_entries() {
    return {
        {"Anycubic Kobra 2", "Anycubic", 0},
        {"Creality K1 Max", "Creality", 1},
        {"Creality K2 Plus", "Creality", 2},
        {"FlashForge Adventurer 5M", "FlashForge", 3},
        {"PFA Micron", "PrintersForAnts", 4},
        {"Qidi X-Max 3", "Qidi", 5},
        {"Custom/Other", "", 6},
        {"Unknown", "", 7},
    };
}

std::vector<std::string> labels_of(const std::vector<const SelectorEntry*>& entries) {
    std::vector<std::string> labels;
    labels.reserve(entries.size());
    for (const auto* e : entries) {
        labels.push_back(e->label);
    }
    return labels;
}

} // namespace

// Wiring tests for the printer-identify step's selector: search filtering,
// vendor drill-in and the auto-drill that lands a prior selection inside its
// vendor bucket. The filter/group rules themselves are pinned headless in
// the selector model cases below; these pin that the step's widgets follow them.

TEST_CASE_METHOD(WizardPrinterIdentifyUIFixture,
                 "Wizard printer search lists the matches and clearing returns to the tiles",
                 "[wizard][selector]") {
    require_ready();

    lv_obj_t* input = search_input();
    REQUIRE(input != nullptr);
    lv_textarea_set_text(input, "kobra 2");

    std::vector<std::string> expected;
    for (const auto& e : detector_entries()) {
        if (helix::ui::selector_entry_matches(e, "kobra 2")) {
            expected.push_back(e.label);
        }
    }
    REQUIRE_FALSE(expected.empty());

    REQUIRE(view() == kViewSearch);
    std::vector<std::string> shown;
    for (lv_obj_t* row : visible_rows()) {
        shown.push_back(row_name(row));
        // The flat match list shows the vendor beside the model.
        CHECK_FALSE(lv_obj_is_hidden(lv_obj_get_child(row, 1)));
    }
    CHECK(shown == expected);

    lv_textarea_set_text(input, "zzz-no-such-machine");
    CHECK(lv_subject_get_int(lv_xml_get_subject(nullptr, "wizard_printer_match_count")) == 0);
    CHECK(visible_rows().empty());

    lv_textarea_set_text(input, "");
    CHECK(view() == kViewTiles);
    CHECK_FALSE(lv_obj_is_hidden(tiles_container()));
}

TEST_CASE_METHOD(WizardPrinterIdentifyUIFixture, "Wizard printer name gates Next on a blank name",
                 "[wizard][selector]") {
    require_ready();
    lv_obj_t* name = lv_obj_find_by_name(step_root, "printer_name_input");
    REQUIRE(name != nullptr);
    lv_textarea_set_text(search_input(), "");
    lv_obj_t* tile = tile_for("Anycubic");
    REQUIRE(tile != nullptr);
    lv_obj_send_event(tile, LV_EVENT_CLICKED, nullptr);
    lv_obj_t* first = visible_rows().at(0);
    lv_obj_send_event(first, LV_EVENT_CLICKED, nullptr);

    lv_textarea_set_text(name, "Bench V0");
    CHECK(get_wizard_printer_identify_step()->is_validated());
    lv_textarea_set_text(name, "   ");
    CHECK_FALSE(get_wizard_printer_identify_step()->is_validated());
}

// Vendor drill-in

TEST_CASE_METHOD(WizardPrinterIdentifyUIFixture,
                 "Wizard vendor tiles drill into their own rows, one-machine buckets included",
                 "[wizard][selector]") {
    require_ready();

    // An empty query always lands on the browse level, whatever auto-detection picked.
    lv_textarea_set_text(search_input(), "");
    REQUIRE(view() == kViewTiles);

    const auto entries = detector_entries();
    for (const std::string bucket : {"Anycubic", "Custom/Other", "Unknown"}) {
        CAPTURE(bucket);
        std::vector<std::string> expected;
        for (const auto& e : entries) {
            // A pseudo-machine has no group and is a bucket of its own.
            if ((e.group.empty() ? e.label : e.group) == bucket) {
                expected.push_back(e.label);
            }
        }
        const bool singleton = bucket != "Anycubic";
        REQUIRE((expected.size() == 1) == singleton);

        lv_obj_t* tile = tile_for(bucket);
        REQUIRE(tile != nullptr);
        lv_obj_send_event(tile, LV_EVENT_CLICKED, nullptr);
        REQUIRE(view() == kViewVendor);
        const auto shown = visible_rows();
        std::vector<std::string> names;
        for (lv_obj_t* row : shown) {
            names.push_back(row_name(row));
        }
        CHECK(names == expected);

        // An unsupported printer still picks Custom/Other from its own tile.
        if (singleton) {
            REQUIRE(shown.size() == 1);
            lv_obj_send_event(shown[0], LV_EVENT_CLICKED, nullptr);
            lv_subject_t* selected = lv_xml_get_subject(nullptr, "printer_type_selected");
            REQUIRE(selected != nullptr);
            CHECK(PrinterDetector::get_list_name_at(lv_subject_get_int(selected), "") == bucket);
        }

        lv_obj_t* back = lv_obj_find_by_name(step_root, "vendor_back_btn");
        REQUIRE(back != nullptr);
        lv_obj_send_event(back, LV_EVENT_CLICKED, nullptr);
        REQUIRE(view() == kViewTiles);
    }
}

// Prior selection: auto-drill through the revisit (cached) path

TEST_CASE_METHOD(WizardPrinterIdentifyUIFixture,
                 "Wizard re-entry opens the selected machine's vendor at the machine",
                 "[wizard][selector]") {
    require_ready();

    const std::string machine = "FlashForge Adventurer 5M";

    // Select the machine the way a user does: search it, click its row.
    lv_textarea_set_text(search_input(), "Adventurer 5M");
    REQUIRE(view() == kViewSearch);

    lv_obj_t* target = nullptr;
    for (lv_obj_t* row : visible_rows()) {
        if (row_name(row) == machine) {
            target = row;
            break;
        }
    }
    REQUIRE(target != nullptr);
    lv_obj_send_event(target, LV_EVENT_CLICKED, nullptr);

    lv_subject_t* selected = lv_xml_get_subject(nullptr, "printer_type_selected");
    REQUIRE(selected != nullptr);
    const int index = lv_subject_get_int(selected);
    REQUIRE(PrinterDetector::get_list_name_at(index, "") == machine);

    // Leave and re-enter the step: cleanup() caches the rows, create() must
    // restore them AND land inside the machine's vendor bucket.
    auto* step = get_wizard_printer_identify_step();
    step->cleanup();
    // Screen-sized, as the wizard content area is: the vendor title holds one
    // dotted line and would ellipsize in a default-sized box.
    lv_obj_t* parent = lv_obj_create(test_screen());
    lv_obj_set_size(parent, lv_pct(100), lv_pct(100));
    REQUIRE(step->create(parent) != nullptr);
    step_root = parent;

    REQUIRE(view() == kViewVendor);

    const auto entries = detector_entries();
    size_t expected = 0;
    for (const auto& e : entries) {
        if (e.group == "FlashForge") {
            ++expected;
        }
    }
    REQUIRE(expected > 1);
    CHECK(visible_rows().size() == expected);

    lv_obj_t* title = lv_obj_find_by_name(step_root, "vendor_title_label");
    REQUIRE(title != nullptr);
    CHECK(lv_streq(lv_label_get_text(title), "FlashForge"));

    // The selected machine's row survived the cache round-trip and is showing.
    bool found = false;
    for (lv_obj_t* row : visible_rows()) {
        found = found || (row_name(row) == machine);
    }
    CHECK(found);

    step->cleanup();
}

// Ambiguous detection hands the choice to the user (#1606, #1607)

TEST_CASE_METHOD(WizardPrinterIdentifyTiedFixture,
                 "Wizard opens a tied detection on its candidates with nothing selected",
                 "[wizard][selector][1606]") {
    require_ready();

    // The step reads this discovery, and the detector calls it a tie.
    const PrinterDetectionResult detection = PrinterDetector::auto_detect(api()->hardware());
    CAPTURE(detection.type_name, detection.runner_up_type_name, detection.margin());
    REQUIRE(detection.ambiguous());

    SECTION("the tied candidates are listed and nothing is selected") {
        CHECK(view() == kViewCandidates);
        std::vector<std::string> shown;
        for (lv_obj_t* row : visible_rows()) {
            shown.push_back(row_name(row));
        }
        // Rows keep the printer list's own order.
        CHECK(shown ==
              std::vector<std::string>{"Creality K2", "Creality K2 Plus", "Creality K2 Pro"});
        CHECK(selected_index() < 0);
        CHECK_FALSE(next_enabled());

        // The header says why the list is short, and the status names no
        // machine as the detected one.
        lv_obj_t* candidates_title = lv_obj_find_by_name(step_root, "candidates_title_label");
        lv_obj_t* vendor_title = lv_obj_find_by_name(step_root, "vendor_title_label");
        REQUIRE(candidates_title != nullptr);
        REQUIRE(vendor_title != nullptr);
        CHECK_FALSE(lv_obj_is_hidden(lv_obj_get_parent(candidates_title)));
        CHECK_FALSE(lv_obj_is_hidden(candidates_title));
        CHECK(lv_obj_is_hidden(vendor_title));
        CHECK(std::string(get_wizard_printer_identify_step()->get_detection_status()) ==
              lv_tr("Several printers match - choose yours"));
    }

    SECTION("leaving without a pick persists no printer type") {
        close_step();
        Config* config = Config::get_instance();
        // cleanup() ran: it saved the name it filled in from the hostname.
        CHECK(config->get<std::string>(config->df() + helix::wizard::PRINTER_NAME, "") ==
              "creality-k2");
        CHECK(config->get<std::string>(config->df() + helix::wizard::PRINTER_TYPE, "").empty());
    }

    SECTION("picking a candidate selects it and enables Next") {
        lv_obj_t* pro = nullptr;
        for (lv_obj_t* row : visible_rows()) {
            if (row_name(row) == "Creality K2 Pro") {
                pro = row;
            }
        }
        REQUIRE(pro != nullptr);
        lv_obj_send_event(pro, LV_EVENT_CLICKED, nullptr);
        CHECK(PrinterDetector::get_list_name_at(selected_index(), "corexy") == "Creality K2 Pro");
        CHECK(next_enabled());
        // Leave without a printer so cleanup() only records the pick; applying
        // the K2 preset is the detector tests' business.
        set_moonraker_api(nullptr);
    }
}

TEST_CASE_METHOD(WizardPrinterIdentifyWeakFixture,
                 "Wizard offers a guess below the autosave bar best first and selects nothing",
                 "[wizard][selector][weak]") {
    require_ready();
    const PrinterDetectionResult detection = PrinterDetector::auto_detect(api()->hardware());
    CAPTURE(detection.type_name, detection.confidence, detection.margin());
    REQUIRE(detection.detected());
    REQUIRE(detection.confidence < PrinterDetector::kAutosaveMinConfidence);
    REQUIRE_FALSE(detection.ambiguous());

    CHECK(view() == kViewCandidates);
    std::vector<std::string> shown;
    for (lv_obj_t* row : visible_rows()) {
        shown.push_back(row_name(row));
    }
    // The detector's ranking, not the printer list's order (where the winner is last).
    REQUIRE(shown.size() == detection.shortlist.size());
    CHECK(shown == detection.shortlist);
    CHECK(shown.front() == detection.type_name);
    CHECK(selected_index() < 0);
    CHECK_FALSE(next_enabled());

    // A row still selects its own machine.
    lv_obj_send_event(visible_rows().front(), LV_EVENT_CLICKED, nullptr);
    CHECK(PrinterDetector::get_list_name_at(selected_index(), "corexy") == detection.type_name);
    set_moonraker_api(nullptr);
}

TEST_CASE_METHOD(WizardPrinterIdentifySavedTieFixture,
                 "Wizard preselects the tied printer the saved model names",
                 "[wizard][selector][mismatch]") {
    require_ready();
    const PrinterDetectionResult detection = PrinterDetector::auto_detect(api()->hardware());
    CAPTURE(detection.type_name, detection.runner_up_type_name, detection.margin());
    REQUIRE(detection.ambiguous());

    const std::string offered = "Creality K2 Plus (k2-improvements)";
    REQUIRE(PrinterDetector::mismatch_subject("Creality K2 Plus", detection) == offered);
    CHECK(PrinterDetector::get_list_name_at(selected_index(), "corexy") == offered);
    CHECK(next_enabled());
    CHECK(std::string(get_wizard_printer_identify_step()->get_detection_status()) == offered);
}

// Accepting the switch is the Choose Model path: the identify step opens on
// the detected machine, and leaving it saves that type in place of the old one
// (prestonbrown/helixscreen#2075).
TEST_CASE_METHOD(WizardPrinterIdentifyKobraXFixture,
                 "Wizard opened from the type mismatch review switches to the detected type",
                 "[wizard][selector][mismatch][2075]") {
    require_ready();
    const std::string kobra_x = "Anycubic Kobra X";
    CHECK(PrinterDetector::get_list_name_at(selected_index(), "cartesian") == kobra_x);
    CHECK(next_enabled());

    close_step();
    Config* config = Config::get_instance();
    CHECK(config->get<std::string>(config->df() + helix::wizard::PRINTER_TYPE, "") == kobra_x);
}

// Matching

TEST_CASE("Selector: a query matches label, vendor or description, ignoring case", "[selector]") {
    auto entries = sample_entries();
    CHECK(filter_selector_entries(entries, "").size() == entries.size());
    CHECK(filter_selector_entries(entries, "   ").size() == entries.size());

    // The widget catalog's entries carry a description.
    entries.push_back({"Camera", "Print & Status", 8, "Live view from your webcam"});
    const struct {
        const char* query;
        std::vector<std::string> labels;
    } rows[] = {
        {"K2 PLUS", {"Creality K2 Plus"}},
        {"5m", {"FlashForge Adventurer 5M"}}, // substring, not prefix
        {"creality", {"Creality K1 Max", "Creality K2 Plus"}},
        {"ants", {"PFA Micron"}}, // only in the vendor
        {"custom", {"Custom/Other"}},
        {"webcam", {"Camera"}}, // only in the description
        {"prusa xl", {}},
    };
    for (const auto& row : rows) {
        CAPTURE(row.query);
        CHECK(labels_of(filter_selector_entries(entries, row.query)) == row.labels);
    }
}

// Grouping and the prior-selection drill-in target

TEST_CASE("Selector: entries group by vendor, in alphabetical buckets", "[selector]") {
    using Grouping = std::vector<std::pair<std::string, std::vector<std::string>>>;
    Grouping grouping;
    // The groups point into the entries, so those outlive the loop.
    const auto entries = sample_entries();
    for (const auto& g : group_selector_entries(entries)) {
        grouping.emplace_back(g.name, labels_of(g.entries));
    }
    // An entry with no vendor is a bucket of its own, named for itself.
    CHECK(grouping == Grouping{{"Anycubic", {"Anycubic Kobra 2"}},
                               {"Creality", {"Creality K1 Max", "Creality K2 Plus"}},
                               {"Custom/Other", {"Custom/Other"}},
                               {"FlashForge", {"FlashForge Adventurer 5M"}},
                               {"PrintersForAnts", {"PFA Micron"}},
                               {"Qidi", {"Qidi X-Max 3"}},
                               {"Unknown", {"Unknown"}}});
    CHECK(group_selector_entries({}).empty());
}

TEST_CASE("Selector: a label resolves to the bucket that holds it", "[selector]") {
    const struct {
        const char* label;
        const char* bucket;
    } rows[] = {
        {"Creality K2 Plus", "Creality"},
        {"FlashForge Adventurer 5M", "FlashForge"},
        {"PFA Micron", "PrintersForAnts"},
        {"Custom/Other", "Custom/Other"},
        {"Unknown", "Unknown"},
        {"Bambu X1C", ""}, // absent
    };
    const auto entries = sample_entries();
    for (const auto& row : rows) {
        CAPTURE(row.label);
        CHECK(selector_group_name(entries, row.label) == row.bucket);
    }
    CHECK(selector_group_name({}, "Creality K1").empty());
}
