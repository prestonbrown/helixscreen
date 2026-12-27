// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#if HELIX_HAS_LABEL_PRINTER

#include "tspl_protocol.h"

#include <spdlog/fmt/fmt.h>

#include <string>

namespace helix::label {

std::vector<uint8_t> tspl_build_job(const LabelBitmap& bitmap, const LabelSize& size) {
    const int row_bytes = bitmap.row_byte_width();
    const std::string header =
        fmt::format("SIZE {} mm, {} mm\r\n"
                    "GAP {} mm, 0 mm\r\n"
                    "DIRECTION 0\r\n"
                    "DENSITY {}\r\n"
                    "SET RIBBON OFF\r\n"
                    "CLS\r\n"
                    "BITMAP 0,0,{},{},0,",
                    static_cast<int>(size.width_mm), static_cast<int>(size.length_mm),
                    kTsplDefaultGapMm, kTsplDefaultDensity, row_bytes, bitmap.height());
    const std::string footer = "\r\nPRINT 1\r\n";

    std::vector<uint8_t> job;
    job.reserve(header.size() + bitmap.data_size() + footer.size());
    job.insert(job.end(), header.begin(), header.end());
    // A 0 bit is black in TSPL, the reverse of LabelBitmap. The padding bits past
    // the width are 0 in LabelBitmap, so inverting leaves them white.
    for (size_t i = 0; i < bitmap.data_size(); ++i) {
        job.push_back(static_cast<uint8_t>(~bitmap.data()[i]));
    }
    job.insert(job.end(), footer.begin(), footer.end());
    return job;
}

} // namespace helix::label

#endif // HELIX_HAS_LABEL_PRINTER
