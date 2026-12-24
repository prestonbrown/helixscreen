// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <string>

namespace helix::ams {

/// How a filament system copes with skew correction, which shifts its cutter, brush and
/// bin moves along with the print's.
struct SkewSupport {
    enum class Kind {
        Unknown,          ///< nothing says it copes
        CorrectsOwnMoves, ///< aims its own moves where correction will land them
        TurnsOff,         ///< switches correction off around its moves, once @c option is True
        NeedsMargin,      ///< keeps inside the travel by the distance written to @c option
    };
    Kind kind = Kind::Unknown;
    /// The config section and option to set, for TurnsOff and NeedsMargin. The section is
    /// as configfile.settings names it, lowercased.
    std::string section;
    std::string option;
};

} // namespace helix::ams

namespace helix {

/// Implemented by a filament system whose config says how it copes with skew, reached with
/// AmsBackend::as<ISkewSupport>(). One without it is SkewSupport::Kind::Unknown.
class ISkewSupport {
  public:
    [[nodiscard]] virtual ams::SkewSupport skew_support() const = 0;

  protected:
    ~ISkewSupport() = default;
};

} // namespace helix
