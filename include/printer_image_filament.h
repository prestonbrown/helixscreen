// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <string>
#include <vector>

namespace helix {

/// A snapshot, not a reference to a backend: workers may keep it across a reconnect.
struct PrinterImageFilamentSlot {
    uint32_t color = 0;
    bool present = false;
    bool known = false;

    bool operator==(const PrinterImageFilamentSlot& other) const {
        return color == other.color && present == other.present && known == other.known;
    }
};

/// Slot snapshots indexed by global slot index; mask label = index + 1.
/// Sized to the highest known slot: slots past the end are unknown, and
/// trailing unknown slots are never stored, so equal palettes mean equal art.
class PrinterImageFilamentPalette {
  public:
    /// The most slots a mask may label. Each present slot costs 7 bytes of the
    /// cache key in the cache filename, which NAME_MAX limits to 255 bytes; 16
    /// covers four 4-spool units, more than any printer picture shows.
    static constexpr size_t kMaxSlots = 16;

    PrinterImageFilamentPalette() = default;
    PrinterImageFilamentPalette(std::initializer_list<PrinterImageFilamentSlot> slots);

    /// An unknown slot for any index past the end.
    const PrinterImageFilamentSlot& operator[](size_t index) const;
    /// False, changing nothing, for an index at or past kMaxSlots.
    bool set(size_t index, const PrinterImageFilamentSlot& slot);
    /// One past the highest known slot.
    size_t size() const {
        return slots_.size();
    }

    bool operator==(const PrinterImageFilamentPalette& other) const {
        return slots_ == other.slots_;
    }
    bool operator!=(const PrinterImageFilamentPalette& other) const {
        return !(*this == other);
    }

  private:
    std::vector<PrinterImageFilamentSlot> slots_;
};

/// Empty for artwork without authored filament regions, including custom pictures.
std::string printer_image_filament_mask(const std::string& source);

/// Stable cache identity for known slots; unknown slots retain the shipped artwork.
std::string printer_image_filament_key(const PrinterImageFilamentPalette& palette);

/// Recolor only authored filament pixels. The mask's red channel is a one-based
/// slot (at most kMaxSlots), green is its shading, and alpha is coverage. Blue labels an optional
/// empty-only spool silhouette. Black flanges and the
/// printer itself have slot zero. Empty known slots have no visible winding,
/// rather than borrowing the lane's remembered color.
/// Mask and source may be different tiers, but must have the same aspect ratio.
/// False leaves pixels unchanged. No LVGL, filesystem access or backend calls.
bool recolor_printer_image_filament(std::vector<uint8_t>& rgba, int width, int height,
                                    const uint8_t* mask, size_t mask_bytes, int mask_width,
                                    int mask_height, const PrinterImageFilamentPalette& palette);

inline bool recolor_printer_image_filament(std::vector<uint8_t>& rgba, int width, int height,
                                           const std::vector<uint8_t>& mask, int mask_width,
                                           int mask_height,
                                           const PrinterImageFilamentPalette& palette) {
    return recolor_printer_image_filament(rgba, width, height, mask.data(), mask.size(), mask_width,
                                          mask_height, palette);
}

} // namespace helix
