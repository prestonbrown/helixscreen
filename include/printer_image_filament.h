// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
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

using PrinterImageFilamentPalette = std::array<PrinterImageFilamentSlot, 4>;

/// Empty for artwork without authored filament regions, including custom pictures.
std::string printer_image_filament_mask(const std::string& source);

/// Stable cache identity for known slots; unknown slots retain the shipped artwork.
std::string printer_image_filament_key(const PrinterImageFilamentPalette& palette);

/// Recolor only authored filament pixels. The mask's red channel is a one-based
/// slot, green is its shading, and alpha is coverage. Blue labels an optional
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
