// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_print_preparation_manager.h"
#include "ui_print_start_controller.h"

#include "../test_helpers/backend_harness.h"
#include "../test_helpers/print_select_panel_fixture.h"
#include "../test_helpers/print_select_panel_test_access.h"
#include "../test_helpers/scoped_env.h"
#include "../test_helpers/stored_zip.h"
#include "ams_backend_ad5x_ifs.h"
#include "ams_state.h"
#include "moonraker_types.h"
#include "print_3mf.h"
#include "printer_discovery.h"
#include "three_mf_reader.h"
#include "thumbnail_cache.h"
#include "thumbnail_load_context.h"

#include <filesystem>
#include <fstream>
#include <iterator>
#include <set>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

#include "../catch_amalgamated.hpp"

using namespace helix;
using namespace helix::print_3mf;

namespace {

std::string fixture_bytes(const char* name) {
    std::string dir = __FILE__;
    const auto pos = dir.rfind("/tests/unit/");
    dir = pos != std::string::npos ? dir.substr(0, pos) + "/tests/fixtures/three_mf/"
                                   : "tests/fixtures/three_mf/";
    std::ifstream in(dir + name, std::ios::binary);
    std::string bytes{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    REQUIRE(!bytes.empty());
    return bytes;
}

/// The panel over MoonrakerAPIMock: its transfers read the planted archives
/// byte range by byte range, and its client lists them with no metadata.
struct ArchivePanel : PrintSelectGlobalStateReset, PrintSelectPanelFixture {
    ArchivePanel()
        : PrintSelectPanelFixture(PrintSelectFilelistHandler::Unregistered,
                                  PrintSelectVisit::Immediate, PrintSelectApi::Mock) {}

    MoonrakerAPIMock& mock() {
        return static_cast<MoonrakerAPIMock&>(*api_);
    }

    // One panel accessor each, so the tests below read as the panel's own words.
    void select_file(const std::string& name) {
        PrintSelectPanelTestAccess::select_file(*panel_, name);
    }
    bool prepare_archive_start() {
        return PrintSelectPanelTestAccess::prepare_archive_start(*panel_);
    }
    std::string plate_text() {
        return PrintSelectPanelTestAccess::plate_text(*panel_);
    }
    void step_plate(int step) {
        PrintSelectPanelTestAccess::step_plate(*panel_, step);
    }
    std::string plate_position() {
        return PrintSelectPanelTestAccess::plate_position(*panel_);
    }
    int plate_count() {
        return PrintSelectPanelTestAccess::plate_count(*panel_);
    }
    std::optional<std::string> queueable_path() {
        return PrintSelectPanelTestAccess::queueable_path(*panel_);
    }
    ui::PrintPreparationManager* prep_manager() {
        return PrintSelectPanelTestAccess::prep_manager(*panel_);
    }
    const PrintFileData* find_file(const std::string& name) {
        return PrintSelectPanelTestAccess::find_file(*panel_, name);
    }
    std::vector<std::string> selected_colors() {
        return PrintSelectPanelTestAccess::selected_colors(*panel_);
    }
    std::string selected_print_time() {
        return PrintSelectPanelTestAccess::selected_print_time(*panel_);
    }
    void apply_metadata(const std::string& name, const FileMetadata& meta) {
        PrintSelectPanelTestAccess::apply_metadata(*panel_, name, meta);
    }

    /// List the planted files, then read @p name the way its card would.
    const PrintFileData& load(const std::string& name) {
        panel_->refresh_files(true);
        drain();
        REQUIRE(find_file(name) != nullptr);
        PrintSelectPanelTestAccess::fetch_metadata(*panel_, name);
        drain();
        const PrintFileData* row = find_file(name);
        REQUIRE(row != nullptr);
        return *row;
    }
};

} // namespace

TEST_CASE_METHOD(ArchivePanel, "a .3mf without printer metadata is described by its archive",
                 "[print_select][three_mf]") {
    PlantedGcode file("Door.gcode.3mf", "", fixture_bytes("single_plate.gcode.3mf"));
    const PrintFileData& row = load(file.name());

    REQUIRE(row.archive);
    CHECK(row.archive_extract);
    REQUIRE(row.archive->plates.size() == 1);
    CHECK(row.print_time_minutes == 5238 / 60);
    CHECK(row.filament_grams == Catch::Approx(23.73f));
    CHECK(row.filament_types == std::vector<std::string>{"ABS"});
    CHECK(row.filament_colors == std::vector<std::string>{"#000000"});
    // Its render is the card's thumbnail, prescaled like any other.
    CHECK(row.thumbnail_path.find(".bin") != std::string::npos);
    // The tail (central directory and slice_info) and the render: no metascan,
    // no whole-file read.
    CHECK(mock().transfers_mock().range_reads() == 2);
    CHECK(mock().transfers_mock().download_destinations().empty());
}

TEST_CASE_METHOD(ArchivePanel,
                 "the plate stepper walks the sliced plates and Print takes the shown one",
                 "[print_select][three_mf]") {
    PlantedGcode file("Set.gcode.3mf", "", fixture_bytes("multi_plate.gcode.3mf"));
    load(file.name());
    select_file(file.name());
    drain();

    CHECK(plate_count() == 2);
    CHECK(plate_text() == "Plate 2");
    CHECK(plate_position() == "1/2");
    const std::string first_time = selected_print_time();

    auto* prep = prep_manager();
    REQUIRE(prep);
    REQUIRE(prepare_archive_start());
    CHECK(prep->archive_route(file.name(), print_3mf::Rewrite::None).plate == 2);

    // The card is about the whole file: both plates added up.
    const PrintFileData* row = find_file(file.name());
    REQUIRE(row);
    CHECK(row->print_time_minutes == (5238 + 1800) / 60);
    CHECK(row->filament_grams == Catch::Approx(23.73f + 12.5f));

    step_plate(1);
    drain();
    CHECK(plate_text() == "Plate 5");
    CHECK(plate_position() == "2/2");
    row = find_file(file.name());
    REQUIRE(row);
    CHECK(row->print_time_minutes == (5238 + 1800) / 60);
    REQUIRE(row->filament_types.size() == 2);
    CHECK(row->filament_types[1] == "PLA");
    CHECK(selected_print_time() != first_time);
    // The plate's own filaments reach the mapping card and the start.
    CHECK(selected_colors() == std::vector<std::string>{"#000000", "#FF0000"});
    REQUIRE(prepare_archive_start());
    CHECK(prep->archive_route(file.name(), print_3mf::Rewrite::None).plate == 5);

    // Both ways round, wrapping.
    step_plate(1);
    CHECK(plate_text() == "Plate 2");
    CHECK(plate_position() == "1/2");
    step_plate(-1);
    CHECK(plate_text() == "Plate 5");
    CHECK(plate_position() == "2/2");
}

TEST_CASE_METHOD(ArchivePanel, "a reprint of a plate opens the archive already read on that plate",
                 "[print_select][three_mf][reprint]") {
    PlantedGcode file("Set.gcode.3mf", "", fixture_bytes("multi_plate.gcode.3mf"));
    load(file.name());
    select_file(file.name());
    drain();
    REQUIRE(plate_text() == "Plate 2");
    REQUIRE(plate_position() == "1/2");
    REQUIRE(selected_colors() != std::vector<std::string>{"#000000", "#FF0000"});

    REQUIRE(panel_->select_file_by_name(file.name(), 5));
    drain();
    CHECK(plate_text() == "Plate 5");
    CHECK(plate_position() == "2/2");
    CHECK(selected_colors() == std::vector<std::string>{"#000000", "#FF0000"});
    const PrintFileData* row = find_file(file.name());
    REQUIRE(row);
    REQUIRE(row->filament_types.size() == 2);
    CHECK(row->filament_types[1] == "PLA");
    auto* prep = prep_manager();
    REQUIRE(prep);
    REQUIRE(prepare_archive_start());
    CHECK(prep->archive_route(file.name(), print_3mf::Rewrite::None).plate == 5);
}

TEST_CASE_METHOD(ArchivePanel, "the plate stepper shows a plate's name from model_settings",
                 "[print_select][three_mf][model_settings]") {
    const std::string settings = R"(<config>
  <plate><metadata key="plater_id" value="1"/><metadata key="plater_name" value="Hull"/></plate>
  <plate><metadata key="plater_id" value="2"/><metadata key="plater_name" value=""/></plate>
</config>)";
    PlantedGcode file("Named.gcode.3mf", "",
                      helix::test::stored_zip({{"Metadata/plate_1.gcode", "G28\n"},
                                               {"Metadata/plate_2.gcode", "G28\n"},
                                               {"Metadata/model_settings.config", settings}}));
    load(file.name());
    select_file(file.name());
    drain();
    CHECK(plate_text() == "Hull");
    CHECK(plate_position() == "1/2");
    // A plate with an empty name keeps its number.
    step_plate(1);
    CHECK(plate_text() == "Plate 2");
    CHECK(plate_position() == "2/2");
}

TEST_CASE_METHOD(ArchivePanel, "a second size of a .3mf render keeps the card's prescaled image",
                 "[print_select][three_mf][thumbnail]") {
    PlantedGcode file("Door.gcode.3mf", "", fixture_bytes("single_plate.gcode.3mf"));
    const PrintFileData& row = load(file.name());
    REQUIRE(row.archive);
    const std::string card = row.thumbnail_path;
    REQUIRE(card.rfind("A:", 0) == 0);
    REQUIRE(std::filesystem::exists(card.substr(2)));
    const int reads = mock().transfers_mock().range_reads();

    // Print status asks for the same render at its own, larger size.
    std::string detail;
    const auto* plate = three_mf::find_plate(*row.archive, 0);
    REQUIRE(plate);
    auto alive = std::make_shared<std::atomic<bool>>(true);
    std::atomic<uint32_t> gen{0};
    helix::fetch_thumbnail_from_archive(
        file.name(), *three_mf::plate_thumbnail(*plate), row.modified_timestamp, api_.get(),
        helix::ThumbnailProcessor::get_target_for_display(helix::ThumbnailSize::Detail),
        ThumbnailLoadContext::capture(alive, &gen),
        [&detail](const std::string& path, bool) { detail = path; }, nullptr);
    drain();

    CHECK_FALSE(detail.empty());
    CHECK(detail != card);
    CHECK(std::filesystem::exists(card.substr(2)));
    // Prescaled from the cached PNG, not read again.
    CHECK(mock().transfers_mock().range_reads() == reads);
}

TEST_CASE_METHOD(
    ArchivePanel,
    "the file panel prints a converted plate from its output and extracts a pending one",
    "[print_select][three_mf][conversions]") {
    PlantedGcode archive("Set.gcode.3mf", "", fixture_bytes("multi_plate.gcode.3mf"));
    PlantedGcode output("Set_plate2.gcode", "", "; converted\nG28\n");
    struct stat st {};
    REQUIRE(::stat(archive.path().c_str(), &st) == 0);
    const std::string json_path = std::filesystem::temp_directory_path().string() +
                                  "/helix_3mf_outputs_" + std::to_string(::getpid()) + ".json";
    {
        const std::string mtime = std::to_string(static_cast<double>(st.st_mtime));
        const std::string size = std::to_string(st.st_size);
        std::ofstream out(json_path);
        out << R"({"conversions":[{"source":"Set.gcode.3mf","source_mtime":)" << mtime
            << R"(,"source_size":)" << size
            << R"(,"plate":2,"output":"Set_plate2.gcode","state":"done"},)"
            << R"({"source":"Set.gcode.3mf","source_mtime":)" << mtime << R"(,"source_size":)"
            << size << R"(,"plate":5,"output":"","state":"pending"}]})";
    }
    ScopedEnv conversions("HELIX_MOCK_3MF_CONVERSIONS", json_path.c_str());

    // Plate 5 is not converted yet, so the archive stays listed.
    load(archive.name());
    select_file(archive.name());
    auto* prep = prep_manager();
    REQUIRE(prep);

    SECTION("the converted plate needs no local copy") {
        mock().transfers_mock().mock_no_local_copies();
        REQUIRE(prepare_archive_start());
        CHECK(prep->printable_path(archive.name()) == "Set_plate2.gcode");
        CHECK(prep->archive_route(archive.name(), print_3mf::Rewrite::None).plate == 0);
    }
    SECTION("the plate still pending is extracted") {
        step_plate(1);
        REQUIRE(prepare_archive_start());
        CHECK(prep->printable_path(archive.name()) == archive.name());
        CHECK(prep->archive_route(archive.name(), print_3mf::Rewrite::None).plate == 5);
    }
    SECTION("the queue takes the converted plate's output, and refuses the pending one") {
        CHECK(queueable_path() == std::optional<std::string>("Set_plate2.gcode"));
        step_plate(1);
        CHECK_FALSE(queueable_path());
    }
    std::remove(json_path.c_str());
}

TEST_CASE_METHOD(ArchivePanel,
                 "a .3mf the printer describes keeps its metadata and gets only "
                 "what it left out",
                 "[print_select][three_mf][native]") {
    // A printer that answers metadata for its .3mf files.
    ScopedEnv native("HELIX_MOCK_3MF_METADATA", "1");
    PlantedGcode file("Q2.gcode.3mf", "", fixture_bytes("single_plate.gcode.3mf"));
    panel_->refresh_files(true);
    drain();
    REQUIRE(find_file(file.name()));

    FileMetadata meta;
    meta.filename = file.name();
    SECTION("time present, thumbnails empty") {
        meta.estimated_time = 600;
        meta.filament_weight_total = 5.0;
        meta.filament_type = "PETG";
        meta.filament_colors = {"#123456"};
        apply_metadata(file.name(), meta);
        drain();
        const PrintFileData* row = find_file(file.name());
        REQUIRE(row);
        CHECK(row->thumbnail_path.find(".bin") != std::string::npos);
        CHECK(row->print_time_minutes == 10);
        CHECK(row->filament_grams == Catch::Approx(5.0f));
        CHECK(row->filament_type == "PETG");
        // A printer that starts the archive itself keeps its own palette.
        CHECK(row->filament_colors == std::vector<std::string>{"#123456"});
        CHECK(row->filament_types == std::vector<std::string>{"PETG"});
        CHECK_FALSE(row->archive_extract);
    }
    SECTION("no time either") {
        apply_metadata(file.name(), meta);
        drain();
        const PrintFileData* row = find_file(file.name());
        REQUIRE(row);
        CHECK(row->thumbnail_path.find(".bin") != std::string::npos);
        CHECK(row->print_time_minutes == 5238 / 60);
        CHECK(row->filament_grams == Catch::Approx(23.73f));
        CHECK(row->filament_type == "ABS");
        CHECK_FALSE(row->archive_extract);
    }
    // Either way it prints as the .3mf itself.
    select_file(file.name());
    REQUIRE(prepare_archive_start());
    auto* prep = prep_manager();
    REQUIRE(prep);
    CHECK(prep->archive_route(file.name(), print_3mf::Rewrite::None).plate == 0);
    CHECK(prep->printable_path(file.name()) == file.name());
}

TEST_CASE_METHOD(ArchivePanel,
                 "a .3mf whose printer lists its plates steps them and Print names the shown one",
                 "[print_select][three_mf][native_3mf]") {
    ScopedEnv plates("HELIX_MOCK_3MF_PLATES", "1");
    PlantedGcode file("Set.gcode.3mf", "", fixture_bytes("multi_plate.gcode.3mf"));
    const PrintFileData& row = load(file.name());
    CHECK(row.archive_native);
    CHECK_FALSE(row.archive_extract);
    // The plate the printer's metadata describes (its first sliced one) shows first.
    CHECK(row.archive_native_plate == 2);

    select_file(file.name());
    drain();
    CHECK(plate_count() == 2);
    CHECK(plate_text() == "Plate 2");

    auto* prep = prep_manager();
    REQUIRE(prep);
    REQUIRE(prepare_archive_start());
    CHECK(prep->archive_route(file.name(), print_3mf::Rewrite::None).plate == 2);
    CHECK(prep->archive_route(file.name(), print_3mf::Rewrite::None).kind ==
          print_3mf::RouteKind::NativePlate);
    // The default plate is what a queued start, which names none, prints.
    CHECK(queueable_path() == std::optional<std::string>(file.name()));

    step_plate(1);
    drain();
    CHECK(plate_text() == "Plate 5");
    CHECK(selected_colors() == std::vector<std::string>{"#000000", "#FF0000"});
    REQUIRE(prepare_archive_start());
    CHECK(prep->archive_route(file.name(), print_3mf::Rewrite::None).plate == 5);
    CHECK(prep->archive_route(file.name(), print_3mf::Rewrite::None).kind ==
          print_3mf::RouteKind::NativePlate);
    CHECK_FALSE(queueable_path());
}

TEST_CASE_METHOD(ArchivePanel, "the plate stepper offers only the plates the printer lists",
                 "[print_select][three_mf][native_3mf]") {
    ScopedEnv native("HELIX_MOCK_3MF_METADATA", "1");
    PlantedGcode file("Set.gcode.3mf", "", fixture_bytes("multi_plate.gcode.3mf"));
    panel_->refresh_files(true);
    drain();
    FileMetadata meta;
    meta.filename = file.name();
    meta.estimated_time = 600;
    meta.sliced_plates = std::vector<int>{5};
    meta.plate_index = 5;
    apply_metadata(file.name(), meta);
    drain();
    select_file(file.name());
    drain();

    // The archive holds plates 2 and 5; the printer starts only 5, its default.
    CHECK(plate_count() == 1);
    CHECK(plate_text() == "Plate 5");
    step_plate(1);
    drain();
    CHECK(plate_text() == "Plate 5");
    REQUIRE(prepare_archive_start());
    auto* prep = prep_manager();
    REQUIRE(prep);
    const print_3mf::Route route = prep->archive_route(file.name(), print_3mf::Rewrite::None);
    CHECK(route.kind == print_3mf::RouteKind::NativePlate);
    CHECK(route.plate == 5);
}

namespace {

/// A plate using filaments 2-4, so its G-code sends T1-T3.
std::string card_plate_archive() {
    const std::string info = R"(<config><plate><metadata key="index" value="1"/>
<filament id="2" type="PLA" color="#FF0000" used_m="1" used_g="3"/>
<filament id="3" type="PETG" color="#00FF00" used_m="1" used_g="3"/>
<filament id="4" type="ABS" color="#0000FF" used_m="1" used_g="3"/>
</plate></config>)";
    return helix::test::stored_zip(
        {{"Metadata/plate_1.gcode", "T1\nT2\nT3\n"}, {"Metadata/slice_info.config", info}});
}

/// What Z-Mod's Moonraker reports for that plate: the three filaments in
/// order with their ids dropped, which reads as T0-T2.
FileMetadata card_plate_zmod_metadata(const std::string& name) {
    FileMetadata meta;
    meta.filename = name;
    meta.estimated_time = 600;
    meta.sliced_plates = std::vector<int>{1};
    meta.plate_index = 1;
    meta.filament_colors = {"#FF0000", "#00FF00", "#0000FF"};
    meta.filament_type = "PLA;PETG;ABS";
    return meta;
}

} // namespace

TEST_CASE_METHOD(ArchivePanel,
                 "a .3mf the printer starts by plate numbers its tools by the slicer's filament id",
                 "[print_select][three_mf][native_3mf]") {
    ScopedEnv native("HELIX_MOCK_3MF_METADATA", "1");
    PlantedGcode file("Card.gcode.3mf", "", card_plate_archive());
    panel_->refresh_files(true);
    drain();
    SECTION("the archive is read once the metadata names the plates") {
        REQUIRE(find_file(file.name()));
        PrintFileData unread = *find_file(file.name());
        unread.archive.reset();
        unread.archive_requested = false;
        PrintSelectPanelTestAccess::set_files(*panel_, {unread});
    }
    SECTION("the metadata lands on an archive already read") {
        REQUIRE(find_file(file.name()));
        REQUIRE(find_file(file.name())->archive);
    }
    apply_metadata(file.name(), card_plate_zmod_metadata(file.name()));
    drain();

    const PrintFileData* row = find_file(file.name());
    REQUIRE(row);
    REQUIRE(row->archive_native);
    CHECK(row->filament_colors == std::vector<std::string>{"", "#FF0000", "#00FF00", "#0000FF"});
    CHECK(row->filament_types == std::vector<std::string>{"", "PLA", "PETG", "ABS"});

    // T0 is no tool of this plate: the plate's filaments name every tool it uses.
    select_file(file.name());
    PrintSelectPanelTestAccess::show_detail_view(*panel_);
    drain();
    auto* detail = PrintSelectPanelTestAccess::detail_view(*panel_);
    REQUIRE(detail);
    CHECK(detail->get_tools_used() == std::set<int>{1, 2, 3});
}

namespace {

/// An AD5X whose Moonraker takes the print's map as `tools`: index the G-code
/// tool, value the 1-based IFS port.
struct ZmodAd5x {
    ZmodAd5x() {
        AmsState::instance().init_subjects(true);
        PrinterDiscovery hw;
        hw.parse_objects(json::array({"zmod", "zmod_color", "zmod_ifs"}));
        hw.set_server_takes_print_start_tools(true);
        (*backend).set_discovery(hw);
    }
    helix::test::RegisteredWired<AmsBackendAd5xIfs> backend;
};

} // namespace

TEST_CASE_METHOD(ArchivePanel,
                 "an open .3mf on a Z-Mod AD5X starts with no map until its archive lands",
                 "[print_select][three_mf][native_3mf][print_start_params]") {
    ZmodAd5x ad5x;
    ScopedEnv native("HELIX_MOCK_3MF_METADATA", "1");
    PlantedGcode file("Card.gcode.3mf", "", card_plate_archive());
    panel_->refresh_files(true);
    drain();
    REQUIRE(find_file(file.name()));
    PrintFileData unread = *find_file(file.name());
    unread.archive.reset();
    unread.archive_requested = false;
    PrintSelectPanelTestAccess::set_files(*panel_, {unread});

    // Print tapped while the archive is still being read: the palette is the
    // printer's, which does not number the plate's tools, so the printer maps
    // them itself.
    apply_metadata(file.name(), card_plate_zmod_metadata(file.name()));
    PrintSelectPanelTestAccess::open_file(*panel_, file.name());
    auto* controller = PrintSelectPanelTestAccess::print_controller(*panel_);
    REQUIRE(controller);
    REQUIRE(PrintSelectPanelTestAccess::selected_colors(*panel_) ==
            std::vector<std::string>{"#FF0000", "#00FF00", "#0000FF"});
    CHECK(controller->print_start_params().count("tools") == 0);

    // The archive lands on the open view: its palette and tools take over.
    drain();
    CHECK(PrintSelectPanelTestAccess::selected_colors(*panel_) ==
          std::vector<std::string>{"", "#FF0000", "#00FF00", "#0000FF"});
    auto* detail = PrintSelectPanelTestAccess::detail_view(*panel_);
    REQUIRE(detail);
    CHECK(detail->get_tools_used() == std::set<int>{1, 2, 3});
    const helix::PrintStartParams params = controller->print_start_params();
    const auto tools = params.find("tools");
    REQUIRE(tools != params.end());
    CHECK(tools->second == ",2,3,4");
}

namespace {

/// One row of the route spec. The shown plate is 5 when `shown`, the
/// printer's default plate 2, and Plates printers list plates 2 and 5 unless
/// `unlisted` drops 5.
struct Row {
    PrinterReads reads;
    bool shown;
    bool unlisted;
    bool converted;
    bool local;
    Rewrite rewrite;
    Purpose purpose;
    RouteKind kind;
    Refusal refusal;
    int plate;
};

constexpr auto N = PrinterReads::Nothing;
constexpr auto A = PrinterReads::Archive;
constexpr auto P = PrinterReads::Plates;
constexpr auto None = Rewrite::None;
constexpr auto Steps = Rewrite::Steps;
constexpr auto Remap = Rewrite::Remap;
constexpr auto Pr = Purpose::Print;
constexpr auto Q = Purpose::Queue;

// clang-format off
const Row kRows[] = {
    // reads shown unlisted converted local  rewrite purpose  kind                        refusal                         plate
    // A printer that reads nothing: extracted, or the converter's output.
    {N, true,  false, false, true,  None,  Pr, RouteKind::ExtractPlate,    Refusal::None,                 5},
    {N, true,  false, false, true,  Steps, Pr, RouteKind::ExtractPlate,    Refusal::None,                 5},
    {N, true,  false, false, false, None,  Pr, RouteKind::Refuse,          Refusal::NeedsLocalCopies,     0},
    {N, false, false, false, true,  None,  Pr, RouteKind::Refuse,          Refusal::NoSlicedPlate,        0},
    {N, true,  false, true,  false, Steps, Pr, RouteKind::ConvertedOutput, Refusal::None,                 0},
    {N, true,  false, true,  true,  None,  Q,  RouteKind::ConvertedOutput, Refusal::None,                 0},
    {N, true,  false, false, true,  None,  Q,  RouteKind::Refuse,          Refusal::QueueNeedsConversion, 0},
    // A printer that picks the plate: the archive as itself; nothing to rewrite.
    {A, true,  false, false, true,  None,  Pr, RouteKind::AsFile,          Refusal::None,                 0},
    {A, true,  false, false, true,  Steps, Pr, RouteKind::Refuse,          Refusal::StepsNeedPlate,       0},
    {A, false, false, false, true,  Remap, Pr, RouteKind::Refuse,          Refusal::RemapNeedsPlate,      0},
    {A, true,  false, false, true,  Steps, Q,  RouteKind::AsFile,          Refusal::None,                 0},
    // A printer that starts the plate it is named.
    {P, true,  false, false, true,  None,  Pr, RouteKind::NativePlate,     Refusal::None,                 5},
    {P, true,  false, false, false, None,  Pr, RouteKind::NativePlate,     Refusal::None,                 5},
    {P, true,  false, true,  true,  None,  Pr, RouteKind::NativePlate,     Refusal::None,                 5},
    {P, true,  false, false, true,  Steps, Pr, RouteKind::ExtractPlate,    Refusal::None,                 5},
    {P, true,  false, false, true,  Remap, Pr, RouteKind::ExtractPlate,    Refusal::None,                 5},
    {P, true,  false, false, false, Steps, Pr, RouteKind::Refuse,          Refusal::NeedsLocalCopies,     0},
    {P, true,  true,  false, true,  None,  Pr, RouteKind::ExtractPlate,    Refusal::None,                 5},
    {P, true,  true,  true,  true,  None,  Pr, RouteKind::ExtractPlate,    Refusal::None,                 5},
    {P, false, false, false, true,  None,  Pr, RouteKind::AsFile,          Refusal::None,                 0},
    {P, false, false, false, true,  Steps, Pr, RouteKind::Refuse,          Refusal::PlateNotLoaded,       0},
    {P, false, false, false, true,  Remap, Pr, RouteKind::Refuse,          Refusal::PlateNotLoaded,       0},
    {P, true,  false, false, true,  None,  Q,  RouteKind::Refuse,          Refusal::QueueNotDefaultPlate, 0},
    {P, false, false, false, true,  None,  Q,  RouteKind::AsFile,          Refusal::None,                 0},
};
// clang-format on

RouteInputs inputs_of(const Row& r) {
    RouteInputs in;
    in.reads = r.reads;
    if (r.shown) {
        in.shown_plate = 5;
    }
    in.printer_plates = r.unlisted ? std::vector<int>{2} : std::vector<int>{2, 5};
    in.default_plate = 2;
    if (r.converted) {
        in.converted_output = "Set_plate5.gcode";
    }
    in.keeps_local_copies = r.local;
    in.rewrite = r.rewrite;
    in.purpose = r.purpose;
    return in;
}

} // namespace

TEST_CASE("every .3mf route follows the spec table", "[print_3mf][native_3mf]") {
    std::set<RouteKind> kinds;
    std::set<Refusal> refusals;
    int row = 0;
    for (const Row& r : kRows) {
        CAPTURE(row++);
        const Route route = classify(inputs_of(r));
        CHECK(route.kind == r.kind);
        CHECK(route.refusal == r.refusal);
        CHECK(route.plate == r.plate);
        CHECK(route.print_path ==
              (r.kind == RouteKind::ConvertedOutput ? "Set_plate5.gcode" : std::string()));
        kinds.insert(route.kind);
        refusals.insert(route.refusal);
    }
    // The table reaches every outcome.
    CHECK(kinds.size() == 5);
    CHECK(refusals.size() == 8);
}

TEST_CASE("the stepper offers only plates a printer that starts them lists", "[print_3mf]") {
    const std::vector<int> archive{2, 5, 7};
    CHECK(offered_plates(PrinterReads::Nothing, archive, {}) == archive);
    CHECK(offered_plates(PrinterReads::Plates, archive, {5, 7, 9}) == std::vector<int>{5, 7});
    CHECK(offered_plates(PrinterReads::Plates, archive, {}).empty());
}

TEST_CASE("the printing plate is the one this screen knows started", "[print_3mf][2063]") {
    CHECK(printing_plate(0, 5) == 5);
    CHECK(printing_plate(3, std::nullopt) == 3);
    CHECK(printing_plate(3, 5) == 3);
    // A start that named no plate, or none recorded: the printer picked it.
    CHECK_FALSE(printing_plate(0, 0));
    CHECK_FALSE(printing_plate(0, std::nullopt));
}
