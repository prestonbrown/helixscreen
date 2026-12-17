// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "json_fwd.h"
#include "mock_persona.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

/**
 * @file moonraker_client_mock_happy_hare.h
 * @brief Happy Hare 4 on one ERCF-style unit, as the objects its Klipper plugin publishes.
 *
 * The state `printer.mmu` and `mmu_machine` report, and the MMU_* / T<n> commands that
 * change it, so --test runs the production AmsBackendHappyHare. Pure: no locks, no
 * client, no timers. MoonrakerClientMock owns one behind a mutex, plays an operation's
 * steps on a timer and dispatches status() after each.
 */
namespace helix::mock {

/// One gate's spool, as MMU_GATE_MAP holds it.
struct HappyHareGate {
    int status = 1; ///< -1 unknown, 0 empty, 1 available, 2 from buffer
    uint32_t rgb = 0;
    std::string material;
    std::string vendor;
    std::string name; ///< gate_name: the filament's name
    int spool_id = -1;
    int temperature = 0;
    int remaining_weight = -1; ///< gate_remaining_weight (4.2): net grams, -1 unknown
    int initial_weight = -1;   ///< gate_initial_weight (4.2)
    double td = -1;            ///< gate_td: the TD-1 measurement, < 0 unmeasured
    std::string td1_color;     ///< gate_td1_color: RRGGBB, "" unmeasured
};

/// One frame of an operation in progress: what printer.mmu reads while it runs.
struct HappyHareStep {
    std::string action;
    int filament_pos = 0;
    int gate = -1;
    int tool = -1;
    int emptied_gate = -1;    ///< MMU_EJECT: the gate that reads empty from this step on
    int bowden_progress = -1; ///< Share of the bowden holding filament mid bowden move, else -1
    int next_tool = -1;       ///< T<n>: the tool the change is loading, until its last step
};

/// What a command did.
struct HappyHareReply {
    bool handled = false;             ///< false: not a Happy Hare command, the line goes on
    std::string error;                ///< non-empty: refused, with Happy Hare's message
    std::vector<HappyHareStep> steps; ///< a move to play, one frame per step
    /// What the command prints in the console, one respond_info message each (lines
    /// separated by '\n'), the way every client receives it whoever sent the command.
    std::vector<std::string> console;
};

/// A drying cycle as Happy Hare's environment manager runs it on a shared heater.
struct HappyHareDryCycle {
    float temp_c = 0.0f;
    int minutes = 0;
    float humidity_target = 0.0f;
    double start_s = 0.0; ///< the sim's clock at the start, Klipper's reactor time
};

class HappyHareSim {
  public:
    /// filament_pos values from Happy Hare's mmu.py.
    static constexpr int kPosUnloaded = 0;
    static constexpr int kPosLoaded = 10;
    static constexpr int kGateBypass = -2;

    /// @p gates gates (clamped to 1..16) filled from the mock Spoolman's spools 1-8 in
    /// turn, gate 0 loaded in the toolhead and gate 3 empty.
    /// @p environment_sensor the unit's environment_sensor object, "" for none.
    /// @p development also publishes what only Happy Hare's development branch has:
    /// `drying` and `endless_spool_auto_groups`.
    /// @p unit the hardware the one unit reports: vendor, name and selector.
    HappyHareSim(int gates, std::string environment_sensor, bool development = false,
                 const HappyHareMockUnit& unit = kHappyHareErcf);

    /// The whole printer.mmu object.
    [[nodiscard]] nlohmann::json status() const;
    /// The live mmu_machine object (happy_hare_version and unit_0).
    [[nodiscard]] nlohmann::json machine_status() const;
    /// save_variables' `variables`: the statistics and counters Happy Hare persists,
    /// and each unit's calibrated bowden lengths.
    [[nodiscard]] nlohmann::json save_variables() const;
    /// The configfile.settings sections a v4 install declares.
    [[nodiscard]] nlohmann::json config_sections() const;

    /// Handle one G-code line. A move comes back as steps to play; anything else has
    /// already changed the state.
    HappyHareReply command(const std::string& gcode);
    /// Whether @p gcode is a command that moves the selector or filament, which
    /// Happy Hare answers only when the move ends.
    [[nodiscard]] static bool is_move_command(const std::string& gcode);
    /// Apply one step of a move. The last step of a move clears busy().
    void apply(const HappyHareStep& step, bool last);
    /// A move is playing: Happy Hare refuses another until it ends.
    [[nodiscard]] bool busy() const {
        return busy_;
    }
    /// The print's starting tool, selected and loaded in one go, the way a print's
    /// first T<n> leaves the MMU before the status reaches the screen.
    void load_tool_now(int tool);
    /// A print starts with @p total_toolchanges expected (the slicer's count, the first
    /// tool's load among them): the loaded tool, if any, is change 1.
    void begin_print(int total_toolchanges);
    /// The tool a print changes to next: the first after the current one whose gate holds
    /// filament, -1 when no other does.
    [[nodiscard]] int next_print_tool() const;
    /// @p gate ran out at its entry sensor mid print with no alternative gate: the print
    /// pauses locked with Happy Hare 4.2's reason, the gate selected and reading empty.
    void prep_runout(int gate);
    /// HELIX_MOCK_HH_DISABLED / HELIX_MOCK_HH_UNHOMED: the MMU starts switched off, or
    /// with its selector not homed.
    void set_enabled(bool enabled) {
        enabled_ = enabled;
    }
    void set_homed(bool homed) {
        homed_ = homed;
    }
    /// HELIX_MOCK_HH_FILAMENT_POS: filament from @p gate standing at Happy Hare's
    /// @p filament_pos, as an interrupted load leaves it.
    void place_filament(int gate, int filament_pos);
    /// A drying cycle started without HelixScreen seeing its command: from another
    /// client's console or a macro before HelixScreen connected. Nothing is printed;
    /// drying_state shows every gate drying, as Happy Hare's status does.
    void start_external_drying(float temp_c, int minutes, float humidity_target);
    /// The unit has a filament heater: the persona has a dryer sensor.
    [[nodiscard]] bool has_heater() const {
        return !environment_sensor_.empty();
    }
    /// Seconds on Klipper's reactor clock; the drying cycle runs on it.
    void set_clock(std::function<double()> clock) {
        clock_ = std::move(clock);
    }

    [[nodiscard]] int gate() const {
        return gate_;
    }
    [[nodiscard]] int tool() const {
        return tool_;
    }
    [[nodiscard]] int filament_pos() const {
        return filament_pos_;
    }
    [[nodiscard]] const std::vector<HappyHareGate>& gates() const {
        return gates_;
    }

  private:
    [[nodiscard]] int gate_for_tool(int tool) const;
    [[nodiscard]] int tool_for_gate(int gate) const;
    [[nodiscard]] bool loaded() const {
        return filament_pos_ != kPosUnloaded;
    }
    void append_unload(std::vector<HappyHareStep>& steps) const;
    void append_load(std::vector<HappyHareStep>& steps, int gate, int tool) const;
    HappyHareReply move(std::vector<HappyHareStep> steps);
    HappyHareReply gate_map(const std::string& gcode);
    HappyHareReply endless_spool(const std::string& gcode);
    HappyHareReply heater(const std::string& gcode);
    /// The path sensors the position puts filament at, in Happy Hare 4's names.
    void add_path_sensors(nlohmann::json& sensors) const;
    /// `homing` (Happy Hare 4.3): the sensor a load's homing move seeks, or null.
    [[nodiscard]] nlohmann::json homing_status() const;
    /// MMU_HEATER's status block for the running cycle, under @p header.
    [[nodiscard]] std::string drying_report(const char* header) const;

    std::vector<HappyHareGate> gates_;
    std::vector<int> ttg_map_;
    std::vector<int> endless_spool_groups_;
    std::string environment_sensor_;
    bool development_ = false;
    HappyHareMockUnit unit_;
    int gate_ = 0;
    int tool_ = 0;
    int filament_pos_ = kPosLoaded;
    std::string action_ = "Idle";
    std::string print_state_ = "idle";
    std::string reason_for_pause_;
    bool endless_spool_enabled_ = true;
    bool enabled_ = true; ///< MMU ENABLE=0 turns it off; every other command is refused then
    bool homed_ = true;   ///< is_homed: MMU_MOTORS_OFF loses the selector's position
    int bowden_progress_ = -1;
    int next_tool_ = -1;
    int num_toolchanges_ = 0;
    int total_toolchanges_ = -1; ///< -1: the slicer named none (published as null)
    bool sync_feedback_enabled_ = true;
    bool flowguard_enabled_ = true; ///< MMU_FLOWGUARD ENABLE=
    /// MMU_GATE_MAP NEXT_SPOOLID=: the spool the next load takes, -1 none, and
    /// (development) the clock time it lapses at.
    int pending_spool_id_ = -1;
    std::optional<double> pending_spool_timeout_;
    bool fan_enabled_ = true;
    int fan_mode_ = 2; ///< MMU_FAN FAN_FORCED: 0 off, 1 on, 2 auto
    bool busy_ = false;
    std::optional<HappyHareDryCycle> drying_;
    /// When the print paused on the clock_ (reactor) time line; nullopt while not paused.
    std::optional<double> paused_at_;
    /// MMU_STATS counters, as Happy Hare's own macros keep them.
    struct Counter {
        std::string id;
        int count = 0;
        int limit = -1; ///< -1: none
        std::string warning;
    };
    std::vector<Counter> counters_;
    std::function<double()> clock_;
};

} // namespace helix::mock
