// SPDX-License-Identifier: GPL-3.0-or-later
//
// Records which app code each test case reaches (make COVMAP=1). Read by
// scripts/test_covmap.py, which documents the file format.
// TEST_MIRROR_OK: a Catch2 listener for COVMAP builds, no test case and no app code
#ifdef HELIX_COVMAP

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unistd.h>
#include <vector>

#include "../catch_amalgamated.hpp"

extern "C" char __executable_start;

namespace {
struct Range {
    uint8_t* begin;
    uint8_t* end;
};
std::vector<Range>& counters() {
    static std::vector<Range> v;
    return v;
}
std::vector<std::pair<const uintptr_t*, const uintptr_t*>>& pcs() {
    static std::vector<std::pair<const uintptr_t*, const uintptr_t*>> v;
    return v;
}
void put_varint(std::string& out, uint64_t v) {
    while (v >= 0x80) {
        out.push_back(static_cast<char>((v & 0x7f) | 0x80));
        v >>= 7;
    }
    out.push_back(static_cast<char>(v));
}
void put_string(std::string& out, const std::string& s) {
    put_varint(out, s.size());
    out += s;
}
} // namespace

extern "C" void __sanitizer_cov_8bit_counters_init(uint8_t* begin, uint8_t* end) {
    if (begin != end && (counters().empty() || counters().back().begin != begin)) {
        counters().push_back({begin, end});
    }
}
extern "C" void __sanitizer_cov_pcs_init(const uintptr_t* begin, const uintptr_t* end) {
    if (begin != end && (pcs().empty() || pcs().back().first != begin)) {
        pcs().emplace_back(begin, end);
    }
}

#ifdef HELIX_MUTANTS
unsigned char helix_mutant_hits[kMutantSlots];
int helix_mutant_active = 0;
#endif

namespace {
class CovmapListener : public Catch::EventListenerBase {
  public:
    using Catch::EventListenerBase::EventListenerBase;

    void testRunStarting(Catch::TestRunInfo const& /*info*/) override {
#ifdef HELIX_MUTANTS
        counters().assign(1, {helix_mutant_hits, helix_mutant_hits + kMutantSlots});
        const char* active = std::getenv("HELIX_MUTANT");
        mutant_ = active ? std::atoi(active) : 0;
#endif
        const char* dir = std::getenv("HELIX_COVMAP_OUT");
        if (!dir) {
            return;
        }
        const std::string stem = std::string(dir) + "/" + std::to_string(getpid());
        out_ = std::fopen((stem + ".cov").c_str(), "wb");
        if (std::FILE* f = std::fopen((stem + ".pcs").c_str(), "wb")) {
            const auto base = reinterpret_cast<uintptr_t>(&__executable_start);
            for (const auto& [b, e] : pcs()) {
                for (const uintptr_t* p = b; p != e; p += 2) {
                    const uint64_t rec[2] = {p[0] - base, p[1]};
                    std::fwrite(rec, sizeof rec, 1, f);
                }
            }
            std::fclose(f);
        }
    }

    void testCaseStarting(Catch::TestCaseInfo const& /*info*/) override {
        for (const Range& r : counters()) {
            std::memset(r.begin, 0, static_cast<size_t>(r.end - r.begin));
        }
        start_ = std::chrono::steady_clock::now();
#ifdef HELIX_MUTANTS
        helix_mutant_active = mutant_;
#endif
    }

    void testCaseEnded(Catch::TestCaseStats const& stats) override {
#ifdef HELIX_MUTANTS
        helix_mutant_active = 0;
#endif
        if (!out_) {
            return;
        }
        const auto us = std::chrono::duration_cast<std::chrono::microseconds>(
                            std::chrono::steady_clock::now() - start_)
                            .count();
        std::string hits;
        uint64_t n = 0;
        uint64_t index = 0;
        uint64_t last = 0;
        for (const Range& r : counters()) {
            for (const uint8_t* p = r.begin; p != r.end; ++p, ++index) {
                if (*p) {
                    put_varint(hits, index - last);
                    last = index;
                    ++n;
                }
            }
        }
        std::string rec;
        put_string(rec, stats.testInfo->name);
        put_string(rec, stats.testInfo->lineInfo.file);
        put_varint(rec, stats.testInfo->lineInfo.line);
        put_string(rec, stats.testInfo->tagsAsString());
        put_varint(rec, static_cast<uint64_t>(us));
        put_varint(rec, stats.totals.assertions.total());
        put_varint(rec, stats.totals.assertions.failed);
        put_varint(rec, n);
        rec += hits;
        std::fwrite(rec.data(), 1, rec.size(), out_);
        std::fflush(out_);
    }

  private:
    std::FILE* out_ = nullptr;
    std::chrono::steady_clock::time_point start_;
#ifdef HELIX_MUTANTS
    int mutant_ = 0;
#endif
};
} // namespace
CATCH_REGISTER_LISTENER(CovmapListener)

#endif
