// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file ams_tip_forming.h
 * @brief Capability of a filament system whose unloads form a filament tip the
 *        screen can tune: read its values, try values at runtime, run the lane
 *        operations a test pass needs, and keep the values in its config.
 *
 * Reached with AmsBackend::as<ITipForming>(). AFC implements it for [AFC_form_tip].
 */

#pragma once

#include "tip_forming.h"

#include <functional>
#include <string>

namespace helix {

class ITipForming {
  public:
    using Done = std::function<void(bool ok, const std::string& error)>;

    /// A lane operation of one test pass.
    enum class Step : int { Load = 0, Unload = 1, Eject = 2 };

    /// Empty when tuning can run; otherwise why not, translated for the user.
    [[nodiscard]] virtual std::string tip_forming_unavailable_reason() const = 0;
    /// Unloads cut the strand at the toolhead, so a formed tip never reaches the user.
    [[nodiscard]] virtual bool tip_forming_cutter_on() const = 0;
    /// Whether unloads form a tip now.
    [[nodiscard]] virtual bool tip_forming_enabled() const = 0;
    /// Whether the firmware's config turns tip forming on, whatever the screen
    /// switched at runtime since.
    [[nodiscard]] virtual bool tip_forming_enabled_in_config() const = 0;
    /// Reads the firmware's values and switches again; @p done runs on the main thread
    /// once they are in, or once reading them failed.
    virtual void refresh_tip_forming(std::function<void()> done) = 0;
    /// The values the firmware started with, as far as the screen knows.
    [[nodiscard]] virtual tip::TipFormValues tip_forming_values() const = 0;
    /// The system's name as the user knows it ("AFC").
    [[nodiscard]] virtual std::string tip_forming_system_name() const = 0;
    /// The config file a save writes, as the user knows it ("AFC.cfg").
    [[nodiscard]] virtual std::string tip_forming_config_file() const = 0;

    /// Runtime only: lost on a firmware restart. @p done runs on the main thread with
    /// the firmware's answer.
    virtual void apply_tip_forming(const tip::TipFormValues& v, Done done) = 0;
    virtual void set_tip_forming_enabled(bool on, Done done) = 0;
    /// Runs one lane operation of a test pass; @p done runs on the main thread once
    /// the firmware has finished it or refused it.
    virtual void run_tip_forming_step(Step step, int slot_index, Done done) = 0;
    /// Writes @p v to the config file that holds the tip forming section, and the
    /// switch that turns tip forming on with it when @p turn_on, reading the file
    /// fresh so edits made elsewhere since are kept. Nothing else is written, and a
    /// failure leaves nothing staged. @p done runs on the main thread; a failure's
    /// text tells the user what to add by hand.
    virtual void save_tip_forming(const tip::TipFormValues& v, bool turn_on, Done done) = 0;

  protected:
    ~ITipForming() = default;
};

} // namespace helix
