// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "spool_tag_pairings.h"

#include <map>
#include <string>

namespace helix::test {

/// A pairing store that keeps its pairings in a map and answers at once, on
/// the calling thread. `reachable = false` makes every call fail unanswered;
/// `refuse_pairs` answers every pair with that result and writes nothing.
class InMemorySpoolTagPairings : public helix::ams::ISpoolTagPairings {
  public:
    void lookup(const std::string& uid, LookupCallback on_done) override {
        ++lookups;
        helix::ams::TagPairingLookup result;
        result.answered = reachable;
        if (reachable) {
            if (const auto it = pairings.find(uid); it != pairings.end()) {
                result.spool_id = it->second;
            }
        }
        on_done(result);
    }

    void pair(const std::string& uid, int spool_id, DoneCallback on_done) override {
        ++pair_calls;
        if (!reachable) {
            on_done(helix::ams::PairResult::Failed, "unreachable");
            return;
        }
        if (refuse_pairs != helix::ams::PairResult::Done) {
            on_done(refuse_pairs, "refused");
            return;
        }
        pairings[uid] = spool_id;
        on_done(helix::ams::PairResult::Done, {});
    }

    void unpair(const std::string& uid, DoneCallback on_done) override {
        if (!reachable) {
            on_done(helix::ams::PairResult::Failed, "unreachable");
            return;
        }
        pairings.erase(uid);
        on_done(helix::ams::PairResult::Done, {});
    }

    std::map<std::string, int> pairings;
    bool reachable = true;
    helix::ams::PairResult refuse_pairs = helix::ams::PairResult::Done;
    int lookups = 0;
    int pair_calls = 0;
};

} // namespace helix::test
