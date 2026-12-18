// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "core/subject.h"
#include "overlay_base.h"
#include "subject_managed_panel.h"
#include "timelapse_local_installer.h"

#include <atomic>
#include <functional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

struct WebcamInfo;
struct TimelapseSettings;
struct MoonrakerError;
namespace helix {
class IMoonrakerAPI;
}

/**
 * @file ui_overlay_timelapse_install.h
 * @brief Step-progress wizard for installing moonraker-timelapse plugin
 *
 * Guides users through timelapse plugin installation with step progress:
 * 1. Check webcam availability
 * 2. Check if plugin is already installed
 * 3. Install the plugin: by itself when Moonraker runs on this host,
 *    through SSH instructions otherwise
 * 4. Configure moonraker.conf with [timelapse] section
 * 5. Restart Moonraker service
 * 6. Verify plugin is loaded, then get its Klipper macros loaded through the
 *    shared timelapse macro card (ui_timelapse_macro_card.h)
 */
class TimelapseInstallOverlay : public OverlayBase {
  public:
    explicit TimelapseInstallOverlay(helix::IMoonrakerAPI* api);
    ~TimelapseInstallOverlay() override;

    const char* get_name() const override {
        return "Timelapse Install";
    }
    const char* xml_component() const override {
        return "timelapse_install_overlay";
    }
    bool destroy_on_close() const override {
        return true;
    }

    void init_subjects() override;
    lv_obj_t* create(lv_obj_t* parent) override;
    void register_callbacks() override;

    void on_activate() override;
    void on_deactivating(DeactivateReason reason) override;
    void cleanup() override;

    lv_obj_t* get_panel() const {
        return overlay_root_;
    }
    void set_api(helix::IMoonrakerAPI* api) {
        api_ = api;
    }

    /// Run the footer action, the same as tapping its button
    void press_action();
    /// Replace the commands a local install runs
    void set_process_runner(helix::ProcessRunner runner) {
        runner_override_ = std::move(runner);
    }
    /// Look for moonraker-plugin/install.sh under @p root alone; empty means the
    /// installer's own search
    void set_plugin_script_root(std::string root) {
        plugin_script_root_ = std::move(root);
    }

    // Config file helpers (public for testability)
    static std::string append_timelapse_config(const std::string& content);
    static bool has_timelapse_section(const std::string& content);

  private:
    enum class Step {
        CHECKING_WEBCAM = 0,
        CHECKING_PLUGIN = 1,
        INSTALL_PLUGIN = 2,
        CONFIGURE_MOONRAKER = 3,
        RESTART_MOONRAKER = 4,
        VERIFY = 5
    };
    static constexpr int STEP_COUNT = 6;

    /// Start the wizard from the beginning
    void start_wizard();

    /// Set the active step in the progress indicator
    void set_step(Step step);

    /// Update the status text label
    void set_status(const char* text);

    /// Show the action button with a label and callback
    void show_action_button(const char* label, std::function<void()> callback);

    /// Hide the action button
    void hide_action_button();

    // Wizard step implementations
    void step_check_webcam();
    void step_check_plugin();
    void step_show_install_instructions();
    void step_configure_moonraker();
    void step_restart_moonraker();
    void step_verify();

    /// Take the route decide_timelapse_setup_path() picks for an absent plugin
    void step_install_plugin();

    /// Install the plugin on this host, on the install worker
    void step_install_locally();
    /// Main thread: the worker started by run @p gen ended with @p result
    void on_local_install_finished(unsigned gen, const helix::LocalPluginResult& result);
    void on_local_install_done(const helix::LocalPluginResult& result);
    /// Join a worker that has ended; never waits on one still running
    void join_finished_install_worker();
    /// End the worker's command and join it: well under a second
    void stop_install_worker();

    /// Whether a reply for run @p gen at @p step still belongs to the run on screen
    bool is_current(unsigned gen, Step step) const;

    /// While a job holds the machine, say the wizard waits for it and offer
    /// Check Again, which runs @p resume. Returns whether it is waiting.
    bool show_wait_for_print(std::function<void()> resume);

    /// Re-check plugin after user runs SSH install commands
    void recheck_after_install();

    /// Which instructions card shows (timelapse_install_card)
    enum class Card { None = 0, Ssh = 1, Ffmpeg = 2 };
    void show_card(Card card);
    /// Scroll the card on show into view
    void reveal_card();

    // Config file modification (private: requires API)
    void download_and_modify_config();
    /// Main thread: fetch helixscreen.conf and write the timelapse sections.
    /// `moonraker_found` is false when moonraker.conf was missing.
    void download_helix_config(const std::string& moonraker_content, bool moonraker_found);
    /// Main thread: add the [include helixscreen.conf] line to moonraker.conf.
    void upload_moonraker_include(const std::string& moonraker_content);
    /// Main thread: find the snapshot URL [timelapse] must pin
    /// (helix::timelapse_snapshot_pin), then write the sections.
    void resolve_snapshot_pin(const std::string& helix_content,
                              const std::string& moonraker_content);
    void write_timelapse_config(const std::string& helix_content,
                                const std::string& moonraker_content,
                                const std::string& snapshot_pin);

    helix::IMoonrakerAPI* api_;
    lv_obj_t* step_progress_ = nullptr;

    SubjectManager subjects_;
    helix::Subject status_subject_{};
    char status_buf_[384] = {};
    helix::Subject action_text_subject_{};
    char action_text_buf_[64] = {};
    helix::Subject action_visible_subject_{};
    helix::Subject card_subject_{};
    helix::Subject ffmpeg_command_subject_{};
    char ffmpeg_command_buf_[64] = {};

    /// The local install left ffmpeg missing; the last screen says how to add it
    bool ffmpeg_missing_ = false;

    /// The local install's commands. Owned and joined here, never detached:
    /// install_cancel_ ends its running command, so a join is short.
    std::thread install_thread_;
    /// Set by the worker itself, so no closed screen can leave it stuck true.
    std::atomic<bool> install_running_{false};
    std::atomic<bool> install_cancel_{false};
    /// A run that found an earlier run's install going starts its own when that ends
    bool waiting_on_earlier_install_ = false;
    /// The commands a local install runs; tests set it, empty means the real runner
    helix::ProcessRunner runner_override_;
    /// Where install.sh is looked for; tests set it, empty means the installer's search
    std::string plugin_script_root_;
    /// The install.sh a local install runs; empty when there is none
    std::string install_script_path() const;

    void on_ui_destroyed() override {
        step_progress_ = nullptr;
    }

    Step current_step_ = Step::CHECKING_WEBCAM;
    bool wizard_active_ = false;
    /// Bumped by every start_wizard(); a reply from an earlier run carries an older one
    unsigned run_generation_ = 0;
    std::function<void()> action_callback_;
};

TimelapseInstallOverlay& get_global_timelapse_install();
void init_global_timelapse_install(helix::IMoonrakerAPI* api);

/// Open the timelapse install wizard overlay (lazy-creates panel on first call)
void open_timelapse_install();
