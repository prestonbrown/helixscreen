// SPDX-License-Identifier: GPL-3.0-or-later

#include "printer_image_filament.h"

#include "core/data_root_resolver.h"
#include "helix_fs.h"
#include "printer_image_regions.h"

#include <algorithm>
#include <array>
#include <limits>

namespace helix {

std::string printer_image_filament_mask(const std::string& source) {
    // An authored mask is the capability: adding artwork needs no C++ branch.
    const std::string key = printer_image_region_key(source);
    if (key.empty() || key.compare(0, 7, "custom:") == 0) {
        return {};
    }
    const std::string mask = asset_path("assets/images/printer_filament/" + key + ".png");
    return helix::fs::exists(mask) ? mask : std::string{};
}

PrinterImageFilamentPalette::PrinterImageFilamentPalette(
    std::initializer_list<PrinterImageFilamentSlot> slots) {
    size_t index = 0;
    for (const auto& slot : slots) {
        set(index++, slot);
    }
}

const PrinterImageFilamentSlot& PrinterImageFilamentPalette::operator[](size_t index) const {
    static const PrinterImageFilamentSlot kUnknown{};
    return index < slots_.size() ? slots_[index] : kUnknown;
}

bool PrinterImageFilamentPalette::set(size_t index, const PrinterImageFilamentSlot& slot) {
    if (index >= kMaxSlots) {
        return false;
    }
    if (index >= slots_.size()) {
        if (!slot.known) {
            return true;
        }
        slots_.resize(index + 1);
    }
    slots_[index] = slot;
    while (!slots_.empty() && !slots_.back().known) {
        slots_.pop_back();
    }
    return true;
}

std::string printer_image_filament_key(const PrinterImageFilamentPalette& palette) {
    // Unknown and empty slots carry no color, so the longest key is 7 bytes a slot.
    constexpr char kHex[] = "0123456789abcdef";
    std::string key;
    for (size_t i = 0; i < palette.size(); ++i) {
        const auto& slot = palette[i];
        if (!slot.known) {
            key += 'u';
        } else if (!slot.present) {
            // An unloaded lane's remembered color must not create another cache entry.
            key += 'e';
        } else {
            key += 'p';
            for (int shift = 20; shift >= 0; shift -= 4) {
                key += kHex[(slot.color >> shift) & 15];
            }
        }
    }
    return key;
}

namespace {
bool valid_buffer(size_t bytes, int width, int height) {
    return width > 0 && height > 0 &&
           static_cast<size_t>(width) <= std::numeric_limits<size_t>::max() / 4 / height &&
           bytes == static_cast<size_t>(width) * height * 4;
}
} // namespace

bool recolor_printer_image_filament(std::vector<uint8_t>& rgba, int width, int height,
                                    const uint8_t* mask, size_t mask_bytes, int mask_width,
                                    int mask_height, const PrinterImageFilamentPalette& palette) {
    if (!mask || !valid_buffer(rgba.size(), width, height) ||
        !valid_buffer(mask_bytes, mask_width, mask_height)) {
        return false;
    }
    // Integer contain resizes can round the aspect by a pixel at the small tier.
    const int64_t aspect_error =
        static_cast<int64_t>(width) * mask_height - static_cast<int64_t>(height) * mask_width;
    const int64_t tolerance =
        static_cast<int64_t>(std::max(width, mask_width)) + std::max(height, mask_height);
    if (aspect_error > tolerance || aspect_error < -tolerance) {
        return false;
    }
    for (size_t i = 0; i < mask_bytes; i += 4) {
        if (mask[i] > PrinterImageFilamentPalette::kMaxSlots ||
            mask[i + 2] > PrinterImageFilamentPalette::kMaxSlots) {
            return false;
        }
    }
    // A flat table: the per-pixel lookups stay inline, and every valid label indexes it.
    std::array<PrinterImageFilamentSlot, PrinterImageFilamentPalette::kMaxSlots> slots{};
    for (size_t i = 0; i < palette.size(); ++i) {
        slots[i] = palette[i];
    }
    for (int y = 0; y < height; ++y) {
        const size_t my = static_cast<size_t>(y) * mask_height / height;
        for (int x = 0; x < width; ++x) {
            const size_t mx = static_cast<size_t>(x) * mask_width / width;
            const size_t m = (my * mask_width + mx) * 4;
            const unsigned empty_lane = mask[m + 2];
            const size_t p = (static_cast<size_t>(y) * width + x) * 4;
            if (empty_lane != 0 && slots[empty_lane - 1].known && !slots[empty_lane - 1].present) {
                rgba[p] = rgba[p + 1] = rgba[p + 2] = rgba[p + 3] = 0;
                continue;
            }
            const unsigned lane = mask[m];
            if (lane == 0 || mask[m + 3] == 0 || !slots[lane - 1].known) {
                continue;
            }
            const auto& slot = slots[lane - 1];
            if (!slot.present) {
                rgba[p + 3] = static_cast<uint8_t>((rgba[p + 3] * (255 - mask[m + 3]) + 127) / 255);
                if (rgba[p + 3] == 0) {
                    // The resize must not blend the removed winding's old color into its edge.
                    rgba[p] = rgba[p + 1] = rgba[p + 2] = 0;
                }
                continue;
            }
            const uint32_t color = slot.color;
            for (int channel = 0; channel < 3; ++channel) {
                const unsigned target = ((color >> (16 - 8 * channel)) & 255) * mask[m + 1] / 255;
                const unsigned coverage = mask[m + 3];
                rgba[p + channel] = static_cast<uint8_t>(
                    (target * coverage + rgba[p + channel] * (255 - coverage) + 127) / 255);
            }
        }
    }
    return true;
}

} // namespace helix
