// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "core/text_io.h"
#include "filament_variants.h"

#include <string>
#include <string_view>

namespace helix::filament_picker {

/// Whether a catalog row shows in the Filament panel under the search text and the
/// material filter.
///
/// Every whitespace-separated word of @p query must appear, in any case, in the brand
/// or the product name ("polylite petg" finds Polymaker PolyLite PETG). A non-empty
/// @p material keeps only rows of that family (PLA keeps PLA-CF and Silk PLA). A blank query and an
/// empty material keep everything. A row with no product (the brand's "Other" entry) passes empty
/// @p product and @p type, so a material filter hides it.
inline bool row_visible(std::string_view query, std::string_view material, std::string_view brand,
                        std::string_view product, std::string_view type) {
    if (!material.empty() &&
        !text_io::equals_ignore_case(::filament::display_family(type), material)) {
        return false;
    }
    const std::string haystack = std::string(brand) + ' ' + std::string(product);
    for (std::string_view word : text_io::split_ws(query)) {
        if (!text_io::contains_ignore_case(haystack, word)) {
            return false;
        }
    }
    return true;
}

} // namespace helix::filament_picker
