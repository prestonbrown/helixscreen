// SPDX-License-Identifier: GPL-3.0-or-later
#include "spool_source_history.h"

#include "i_moonraker_api.h"

namespace helix {

namespace {

constexpr const char* kReadOnly = "The lane history cannot be changed";

} // namespace

const SpoolSourceCaps& LaneHistorySpoolSource::caps() const {
    static constexpr SpoolSourceCaps kCaps{};
    return kCaps;
}

void LaneHistorySpoolSource::list(ListDone ok, Fail /*fail*/) {
    if (!api_) {
        ok({});
        return;
    }
    lane_spool_history::load(
        *api_, [ok = std::move(ok)](std::vector<lane_spool_history::Entry> read) {
            SpoolListing listing;
            for (size_t i = 0; i < read.size(); ++i) {
                listing.spools.push_back(lane_spool_history::as_spool(read[i]));
                listing.spools.back().id = -static_cast<int>(i) - 1;
                listing.catalog_ids.push_back(std::move(read[i].catalog_id));
            }
            ok(std::move(listing));
        });
}

void LaneHistorySpoolSource::edit(const SpoolInfo&, const SpoolInfo&, Done, Fail fail) {
    fail(kReadOnly);
}

void LaneHistorySpoolSource::archive(int, Done, Fail fail) {
    fail(kReadOnly);
}

void LaneHistorySpoolSource::remove(int, Done, Fail fail) {
    fail(kReadOnly);
}

} // namespace helix
