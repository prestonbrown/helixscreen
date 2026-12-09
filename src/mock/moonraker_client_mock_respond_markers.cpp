// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// The mock's echo of a print file's RESPOND lines. Klipper's [respond] answers
// each one as the print reaches it; the mock has no file reader, so it places
// each line by its byte position and echoes it once the simulated progress
// passes that fraction of the file.

#include "core/text_io.h"
#include "mock/moonraker_client_mock_impl.h"

#include <spdlog/spdlog.h>

#include <fstream>

void MoonrakerClientMock::Impl::load_respond_markers(const std::string& path) {
    std::vector<RespondMarker> found;
    std::ifstream file(path, std::ios::binary);
    if (file.is_open()) {
        file.seekg(0, std::ios::end);
        const auto size = static_cast<double>(file.tellg());
        file.seekg(0, std::ios::beg);
        std::string line;
        std::streamoff at = 0;
        while (std::getline(file, line)) {
            const std::string_view trimmed = helix::text_io::trim(line);
            if (size > 0.0 && trimmed.substr(0, 8) == "RESPOND ") {
                found.push_back({static_cast<double>(at) / size, std::string(trimmed)});
            }
            at += static_cast<std::streamoff>(line.size()) + 1;
        }
    }
    if (!found.empty()) {
        spdlog::debug("[MoonrakerClientMock] {} RESPOND lines in '{}' to echo as the print "
                      "passes them",
                      found.size(), path);
    }
    std::lock_guard<std::mutex> lock(respond_markers_mutex_);
    respond_markers_ = std::move(found);
    respond_marker_next_ = 0;
}

void MoonrakerClientMock::Impl::service_respond_markers() {
    const double progress = print_progress_.load();
    std::vector<std::string> due;
    {
        std::lock_guard<std::mutex> lock(respond_markers_mutex_);
        while (respond_marker_next_ < respond_markers_.size() &&
               respond_markers_[respond_marker_next_].fraction <= progress) {
            due.push_back(respond_markers_[respond_marker_next_].line);
            ++respond_marker_next_;
        }
    }
    // Echoed outside the lock: a response observer may send gcode back.
    for (const auto& line : due) {
        gcode_respond(line);
    }
}
