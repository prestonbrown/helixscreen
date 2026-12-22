// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The live side of Z offset by material (prestonbrown/helixscreen#2142): the
// table read from status, the per-printer setting, which material the current
// print uses, and the writes. What each storage scheme looks like is
// material_z_offset.h's business; this class only asks it.

#include "async_lifetime_guard.h"
#include "core/observer_guard.h"
#include "helix_shared_callback.h"
#include "json_fwd.h"
#include "material_pa.h"
#include "material_z_offset.h"

#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

typedef struct _lv_subject_t lv_subject_t;

namespace helix {
class IMoonrakerAPI;
class PrinterDiscovery;
} // namespace helix

namespace helix::material_zoffset {

/// What Settings shows. Published as `material_zoffset_status`.
enum class Status : int {
    None = 0,       ///< No row: the one-time setup explanation
    NeedsSetup = 1, ///< HelixScreen's macro without [save_variables]: update the macros
    Ready = 2,
};

/// Where a per-material Save writes.
struct SaveTarget {
    std::string material;      ///< As the user reads it: "PETG", or "DEFAULT"
    std::optional<int> stored; ///< What the start macro applies for it now
};

class MaterialZOffsetState {
  public:
    static MaterialZOffsetState& instance();

    /// Publishes material_zoffset_status, material_zoffset_enabled,
    /// material_pa_ready, material_pa_enabled and material_zoffset_rev. Main thread, before XML
    /// binds them.
    void init_subjects();

    /// A new discovery: drop the last printer's table and re-read the row.
    void on_discovery(const PrinterDiscovery& hw);

    /// The printer this state served is gone (a switch, a reconnect): expire
    /// every pending callback, drop queued saves and the file the search
    /// found, so nothing of the old printer reaches the next one.
    void reset_printer_scope();

    /// Fold a status frame in. Main thread.
    void update_from_status(const nlohmann::json& status);

    [[nodiscard]] Status status() const;
    [[nodiscard]] bool enabled() const;
    /// Store the setting and switch the start macro to match, where it has a
    /// printer-side switch.
    void set_enabled(IMoonrakerAPI* api, bool on);
    /// Send the setting to the start macro's printer-side switch when the two
    /// disagree, either way (a fresh [save_variables] file, a switch written
    /// elsewhere, or a send that never landed).
    void reconcile(IMoonrakerAPI* api);
    /// The owner said the slicer passes the material to the print start
    /// macro, so the setup's slicer step is done. Per printer, persisted.
    [[nodiscard]] bool slicer_step_done() const;
    void mark_slicer_step_done();
    /// The printer-side switch is on while this screen's setting is off.
    [[nodiscard]] bool switch_disagrees() const;
    /// The start macro applies per-material offsets at print start whatever
    /// the setting says, so a save folds only the user's adjustment into the
    /// probe, never the whole live offset.
    [[nodiscard]] bool start_macro_applies() const;
    /// The setting is on and the row can write: Saves go per material.
    [[nodiscard]] bool active() const;
    [[nodiscard]] const Table& table() const {
        return table_;
    }

    /// The screen is starting @p filename (gcodes-relative), which prints
    /// @p material most by weight. Sends the row's hint, where it has one, so
    /// the start macro applies that material instead of the slicer's first
    /// filament; the clearing form when the feature is off or there is no
    /// material, so a hint never outlives the start it was for.
    void note_screen_start(IMoonrakerAPI* api, const std::string& material,
                           const std::string& filename);
    /// The screen's start did not go ahead: clear any hint it sent.
    void note_screen_start_failed(IMoonrakerAPI* api);
    /// Whether the print's material is only known from what its file passes the
    /// start macro: the row's macro applies an offset without reporting which.
    [[nodiscard]] bool material_from_print_file() const;
    /// The start macro of the print running now is given @p material (empty =
    /// none, so it applies DEFAULT).
    void note_print_file(const std::string& material);
    /// A new print's material is still being read: no save is offered under the
    /// last print's.
    void note_print_file_pending();
    /// The print's file could not be read: its material stays unknown, and a
    /// Save says so rather than guessing whose entry to write.
    void note_print_file_unreadable();
    /// A Save cannot name the print's material because its file could not be read.
    [[nodiscard]] bool material_unreadable() const;

    /// Where a Save writes now, or nullopt for the machine-wide save. While
    /// active() and no material can be named, an empty optional's
    /// sibling save_withheld() is true and no save is offered at all.
    [[nodiscard]] std::optional<SaveTarget> save_target() const;
    [[nodiscard]] bool save_withheld() const;

    /// Persist @p microns for @p material (empty = DEFAULT). @p done runs on the
    /// main thread with a user-facing message: success, or why it failed.
    /// Saves run one at a time, in the order asked, whichever surface asked.
    using Done = helix::SharedCallback<void(bool ok, const std::string& message)>;
    void save_offset(const std::string& material, int microns, Done done);

    /// Offsets written to the config file this session that Klipper has not read
    /// back yet (a material its macro does not declare takes effect at the next
    /// restart), by storage key. They stay out of table(), whose entries the
    /// write path treats as live; the screen lists them so a saved material
    /// does not vanish. An entry goes once the table gains its key.
    [[nodiscard]] const std::map<std::string, int>& restart_pending() const {
        return restart_pending_;
    }

    /// The table holds the printer's entries: a status frame arrived since the last
    /// printer scope reset. Until then an empty table means "not read yet", not "none".
    [[nodiscard]] bool table_loaded() const {
        return table_loaded_;
    }

    // Pressure advance by material (material_pa.h)

    /// The printer's start macro applies pressure advance per material and
    /// can store it: a tuner's "Save for <material>" is offered.
    [[nodiscard]] bool pa_ready() const;
    /// The per-printer setting; off until a result is saved for a material.
    [[nodiscard]] bool pa_enabled() const;
    /// Store the setting and switch the macro to match.
    void set_pa_enabled(IMoonrakerAPI* api, bool on);
    /// The K the saved entry for @p material holds, while pressure advance by material is on
    /// and the entry runs a linear model; nullopt otherwise.
    [[nodiscard]] std::optional<float> pa_k_for(const std::string& material) const;
    /// Persist @p entry for @p material through @p api and turn the feature
    /// on. @p done runs on the main thread with a user-facing message.
    void save_pa(IMoonrakerAPI* api, const std::string& material, const material_pa::Entry& entry,
                 Done done);

    /// The bed mesh profile a fresh mesh is offered under after a calibration:
    /// {material, profile} for the material whose usual bed temperature is
    /// closest to @p bed_c among @p materials, or nullopt when the feature is
    /// off or the row stores no mesh. Klipper keeps mesh profiles in
    /// printer.cfg, so saving one is the mesh panel's usual SAVE_CONFIG.
    [[nodiscard]] std::optional<std::pair<std::string, std::string>>
    mesh_offer(const std::vector<std::string>& materials, int bed_c) const;

    /// Bumped on every change the UI shows: the table, the setting, the target.
    /// nullptr before init_subjects().
    lv_subject_t* rev_subject();
    /// The token an observer of rev_subject() carries.
    [[nodiscard]] SubjectLifetime rev_lifetime() const;

  private:
    MaterialZOffsetState() = default;
    void publish();
    void bump();
    [[nodiscard]] std::string print_material() const;
    [[nodiscard]] bool material_known() const;
    void send_enable(IMoonrakerAPI* api, bool on);
    void send_pa_enable(IMoonrakerAPI* api, bool on);
    void run_next_save();
    void run_save(const std::string& material, int microns, Done done);
    void write_config_file(const std::string& material, int microns, const std::string& message,
                           Done done);
    void edit_and_upload(const std::string& path, const std::string& section,
                         const std::string& material, int microns, const std::string& message,
                         Done done, helix::SharedCallback<void(const std::string&)> fail,
                         int attempts);
    void locate_config_file(
        helix::SharedCallback<void(const std::string& path, const std::string& error)> then);

    Table table_;
    std::map<std::string, int> restart_pending_;
    /// The material the current or last print's file gives the start macro;
    /// known while print_seen_.
    std::string print_material_;
    bool print_seen_ = false;
    bool print_unreadable_ = false;
    /// The config file holding the section, once found this session.
    std::string config_file_;
    /// Saves waiting for the one running to finish.
    /// A save asked for, and its answer, given exactly once: by the save, or by
    /// reset_printer_scope() when the printer goes before it finishes.
    struct QueuedSave {
        std::string material;
        int microns = 0;
        std::shared_ptr<Done> done;
    };
    std::deque<QueuedSave> pending_saves_;
    /// The running save's answer; empty when none runs.
    std::shared_ptr<Done> running_done_;
    bool save_running_ = false;
    /// A status frame has filled table_ since the last reset.
    bool table_loaded_ = false;
    AsyncLifetimeGuard lifetime_;
};

} // namespace helix::material_zoffset
