// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_panel_print_select.h"

#include "../test_helpers/print_select_panel_fixture.h"
#include "../test_helpers/print_select_panel_test_access.h"
#include "../ui_test_utils.h"
#include "connection_state.h"
#include "moonraker_auth.h"
#include "moonraker_error.h"
#include "moonraker_file_api.h"
#include "moonraker_file_transfer_api.h"
#include "printer_network_state.h"

#include <atomic>
#include <chrono>
#include <memory>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;
using namespace std::chrono_literals;

// The connection observer re-lists on a reconnect, never on its own
//        registration
//
// On the K-Touch the panel is set up on its first visit, already connected, and
// activated before the observer's queued registration fire drains. A listing
// from that fire supersedes the first visit's, so the first fill waits for a
// second round trip.

namespace {

void set_connection(ConnectionState s) {
    lv_subject_set_int(get_printer_state().network_state().get_printer_connection_state_subject(),
                       static_cast<int>(s));
}

/// Counts directory listings and answers them through the mock client.
class CountingFileAPI : public MoonrakerFileAPI {
  public:
    explicit CountingFileAPI(helix::IMoonrakerClient& client) : MoonrakerFileAPI(client) {}

    void get_directory(const std::string& root, const std::string& path,
                       FileListCallback on_success, ErrorCallback on_error) override {
        // The panel's API also serves the PRINT_START walk over the config root.
        if (root == "gcodes")
            ++listings;
        MoonrakerFileAPI::get_directory(root, path, std::move(on_success), std::move(on_error));
    }

    std::atomic<int> listings{0};
};

class CountingAPI : public MoonrakerAPI {
  public:
    CountingAPI(helix::IMoonrakerClient& client, PrinterState& state)
        : MoonrakerAPI(client, state) {
        file_api_ = std::make_unique<CountingFileAPI>(client);
    }
    CountingFileAPI& counting_files() {
        return static_cast<CountingFileAPI&>(*file_api_);
    }
};

class ConnectionRefreshFixture : private PrintSelectGlobalStateReset,
                                 public PrintSelectPanelFixture {
  public:
    ConnectionRefreshFixture()
        : PrintSelectPanelFixture(PrintSelectFilelistHandler::Unregistered,
                                  PrintSelectVisit::Deferred, PrintSelectApi::Real,
                                  PrintSelectConnectionAtSetup::Connected) {
        auto counting = std::make_unique<CountingAPI>(mock_client_, get_printer_state());
        counting_ = counting.get();
        panel_->set_api(counting_);
        api_ = std::move(counting);
    }

    int listings() const {
        return counting_->counting_files().listings.load();
    }

    CountingAPI* counting_ = nullptr;
};

/// Set up but never visited, connection state left as initialized.
class UnvisitedFixture : private PrintSelectGlobalStateReset, public PrintSelectPanelFixture {
  public:
    UnvisitedFixture()
        : PrintSelectPanelFixture(PrintSelectFilelistHandler::Unregistered,
                                  PrintSelectVisit::Deferred) {}
};

} // namespace

TEST_CASE_METHOD(ConnectionRefreshFixture,
                 "Print select: the first visit lists once and a reconnect lists again",
                 "[print_select][refresh][connection]") {
    // The observer's registration fire is still queued: the first visit activates ahead of it,
    // as the deferred build on the K-Touch does.
    NavigationManager::instance().set_active(PanelId::PrintSelect);
    REQUIRE(listings() == 1);
    drain();
    REQUIRE(listings() == 1);

    set_connection(ConnectionState::RECONNECTING);
    drain();
    set_connection(ConnectionState::CONNECTED);
    drain();
    REQUIRE(listings() == 2);
}

TEST_CASE_METHOD(UnvisitedFixture,
                 "Print select: a first visit with no connection shows the empty state",
                 "[print_select][refresh][connection]") {
    // Reached from Home's Print Status tile before any printer was connected:
    // nothing will be listed, so the panel must not open on a bare card grid.
    mock_client_.disconnect();
    NavigationManager::instance().set_active(PanelId::PrintSelect);
    drain();

    lv_obj_t* cards = lv_obj_find_by_name(panel_obj_, "card_view_container");
    REQUIRE(cards != nullptr);
    CHECK(lv_obj_has_flag(cards, LV_OBJ_FLAG_HIDDEN));
}

// Lock in PrintSelectPanel's directory-error self-heal behavior.
//
// The stuck-refresh self-heal decision (#911) is helix::InFlightGuard; see
// test_main_loop.cpp ([inflight]) for that coverage. This file covers
// dir_error_should_reset_to_root(), the phantom-directory fallback, a pure
// predicate on the panel.

// dir_error_should_reset_to_root: recover from a phantom current directory.
//
// FlashForge's Moonraker returned a doubled folder segment
// ("Feinkost/Feinkost/Gridfinity") that the server reports as missing; the panel
// retried it every refresh forever. When get_directory
// fails because the directory is gone, the panel should fall back to root rather
// than loop. Resetting only when NOT already at root prevents an infinite
// reset->refresh->fail cycle if root itself ever errors.

TEST_CASE("dir_error_should_reset_to_root resets on a missing subfolder only",
          "[print_select][refresh][regression]") {
    const struct {
        const char* error;
        bool at_root;
        bool reset;
    } cases[] = {
        {"Directory does not exist (/usr/data/gcodes/Feinkost/Feinkost/Gridfinity)", false, true},
        {"DIRECTORY DOES NOT EXIST (/x)", false, true},               // case-insensitive
        {"Directory does not exist (/usr/data/gcodes)", true, false}, // at root: no loop
        {"Klippy disconnected", false, false},
        {"", false, false},
    };
    for (const auto& c : cases) {
        INFO(c.error);
        CHECK(dir_error_should_reset_to_root(c.error, c.at_root) == c.reset);
    }
}

// connection_change_should_refresh: re-list on a reconnect, not on registration.
//
// The connection observer's first notification fires when it is registered and
// reports the state the panel was built in. On the K-Touch the panel is built on
// its first visit, already connected, and on_activate() lists right after; a
// forced refresh here supersedes that request and the first fill waits for a
// second listing.

namespace {
constexpr int kNoneYet = -1;
constexpr int state(helix::ConnectionState s) {
    return static_cast<int>(s);
}
} // namespace

// A file list that fails because Moonraker refused the login raises no
//        refresh error of its own: the refusal already says why.

namespace {

class LoginRefusedListFixture : private PrintSelectGlobalStateReset,
                                public PrintSelectPanelFixture {
  public:
    LoginRefusedListFixture() {
        helix::ui::set_test_notification_event_hook(
            [errors = errors_](const helix::ui::NotificationEvent& e) {
                if (e.severity == ToastSeverity::ERROR) {
                    errors->push_back(e.message);
                }
            });
    }

    ~LoginRefusedListFixture() override {
        helix::ui::set_test_notification_event_hook(nullptr);
        moonraker_auth::set_credential({});
    }

    /// Fails the next directory listing the way a refused login does, then refreshes.
    void refresh_with_failed_listing() {
        mock_client_.fail_next("server.files.get_directory",
                               MoonrakerError::unknown("Unauthorized"));
        panel_->refresh_files(/*force=*/true);
        drain();
        REQUIRE(mock_client_.call_count("server.files.get_directory") > 0);
    }

    std::shared_ptr<std::vector<std::string>> errors_ =
        std::make_shared<std::vector<std::string>>();
};

} // namespace

TEST_CASE_METHOD(LoginRefusedListFixture, "Print select: a failed listing reports a refresh error",
                 "[print_select][api-key]") {
    errors_->clear();
    refresh_with_failed_listing();
    CHECK(*errors_ == std::vector<std::string>{"Failed to refresh file list"});
}

TEST_CASE_METHOD(LoginRefusedListFixture,
                 "Print select: a listing failed by a refused login adds no refresh error",
                 "[print_select][api-key]") {
    moonraker_auth::set_credential({"printer.lan", 7125, ""});
    moonraker_auth::mark_unauthorized();
    REQUIRE(moonraker_auth::unauthorized());

    errors_->clear();
    refresh_with_failed_listing();
    CHECK(errors_->empty());
}

// A metadata request lost with the connection is fetched again, never
//        answered by downloading the gcode head
//
// When a file's metadata request fails, the panel falls back to a metascan and
// then to extracting a thumbnail from the first bytes of the gcode. A request
// failed because the connection dropped says nothing about the file, and on a
// flapping link every card on screen would otherwise start a download into the
// moment the link is weakest.

namespace {

/// Answers metadata and metascan requests the way each case configures.
class FailingMetadataFileAPI : public MoonrakerFileAPI {
  public:
    enum class Answer { ConnectionLost, NotFound, Unscanned };

    explicit FailingMetadataFileAPI(helix::IMoonrakerClient& client) : MoonrakerFileAPI(client) {}

    void get_file_metadata(const std::string& filename, FileMetadataCallback on_success,
                           ErrorCallback on_error, bool) override {
        ++metadata_calls;
        answer(metadata_answer, filename, on_success, on_error);
    }

    void metascan_file(const std::string& filename, FileMetadataCallback on_success,
                       ErrorCallback on_error, bool) override {
        ++metascan_calls;
        answer(metascan_answer, filename, on_success, on_error);
    }

    Answer metadata_answer = Answer::ConnectionLost;
    Answer metascan_answer = Answer::ConnectionLost;
    std::atomic<int> metadata_calls{0};
    std::atomic<int> metascan_calls{0};

  private:
    static void answer(Answer a, const std::string& filename,
                       const FileMetadataCallback& on_success, const ErrorCallback& on_error) {
        switch (a) {
        case Answer::ConnectionLost:
            on_error(MoonrakerError::connection_lost("server.files.metadata"));
            break;
        case Answer::NotFound:
            on_error(MoonrakerError::file_not_found("server.files.metadata", filename));
            break;
        case Answer::Unscanned:
            // No thumbnails and no estimate: Moonraker has not scanned the file yet.
            on_success(FileMetadata{});
            break;
        }
    }
};

/// Records partial downloads, the request gcode thumbnail extraction makes.
class CountingTransferAPI : public MoonrakerFileTransferAPI {
  public:
    explicit CountingTransferAPI(helix::IMoonrakerClient& client)
        : MoonrakerFileTransferAPI(client, "") {}

    void download_file_partial(const std::string&, const std::string&, size_t, StringCallback,
                               ErrorCallback on_error, CancelFlag = nullptr) override {
        ++partial_calls;
        on_error(MoonrakerError::connection_lost("download_file_partial"));
    }

    std::atomic<int> partial_calls{0};
};

class FailingMetadataAPI : public MoonrakerAPI {
  public:
    FailingMetadataAPI(helix::IMoonrakerClient& client, PrinterState& state)
        : MoonrakerAPI(client, state) {
        file_api_ = std::make_unique<FailingMetadataFileAPI>(client);
        file_transfer_api_ = std::make_unique<CountingTransferAPI>(client);
    }

    FailingMetadataFileAPI& failing_files() {
        return static_cast<FailingMetadataFileAPI&>(*file_api_);
    }
    CountingTransferAPI& counting_transfers() {
        return static_cast<CountingTransferAPI&>(*file_transfer_api_);
    }
};

class MetadataLossFixture : public PrintSelectPanelFixture {
  public:
    MetadataLossFixture()
        : PrintSelectPanelFixture(PrintSelectFilelistHandler::Unregistered,
                                  PrintSelectVisit::Immediate) {
        auto failing = std::make_unique<FailingMetadataAPI>(mock_client_, get_printer_state());
        failing_ = failing.get();
        panel_->set_api(failing_);
        api_ = std::move(failing);
        drain();
    }

    /// Lists @p file, then asks for its metadata once more from a clean state.
    void fetch(const PlantedGcode& file) {
        panel_->refresh_files(true);
        drain();
        REQUIRE(PrintSelectPanelTestAccess::list_contains(*panel_, file.name()));
        PrintSelectPanelTestAccess::forget_metadata(*panel_, file.name());
        failing_->failing_files().metadata_calls = 0;
        failing_->failing_files().metascan_calls = 0;
        failing_->counting_transfers().partial_calls = 0;
        PrintSelectPanelTestAccess::fetch_metadata(*panel_, file.name());
        drain();
        REQUIRE(failing_->failing_files().metadata_calls == 1);
    }

    FailingMetadataAPI* failing_ = nullptr;
};

} // namespace

// An entry left unfetched is asked again by the refresh after reconnecting.
TEST_CASE_METHOD(MetadataLossFixture,
                 "Print select: extraction follows missing metadata, never a lost connection",
                 "[print_select][metadata][connection_loss]") {
    using Answer = FailingMetadataFileAPI::Answer;
    struct Row {
        Answer metadata, metascan;
        int metascans, extractions;
    };
    const Row row = GENERATE(Row{Answer::ConnectionLost, Answer::ConnectionLost, 0, 0},
                             Row{Answer::NotFound, Answer::ConnectionLost, 1, 0},
                             Row{Answer::Unscanned, Answer::ConnectionLost, 1, 0},
                             Row{Answer::NotFound, Answer::NotFound, 1, 1});
    CAPTURE(static_cast<int>(row.metadata), static_cast<int>(row.metascan));
    PlantedGcode file("metadata_connection_loss.gcode");
    failing_->failing_files().metadata_answer = row.metadata;
    failing_->failing_files().metascan_answer = row.metascan;
    fetch(file);

    CHECK(failing_->failing_files().metascan_calls == row.metascans);
    CHECK(failing_->counting_transfers().partial_calls == row.extractions);
    if (row.metascan == Answer::ConnectionLost) {
        const PrintFileData* entry = PrintSelectPanelTestAccess::find_file(*panel_, file.name());
        REQUIRE(entry != nullptr);
        CHECK_FALSE(entry->metadata_fetched);
    }
}
