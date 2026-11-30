// SPDX-License-Identifier: GPL-3.0-or-later
#include "helix_lvgl_anomaly.h"

#include <spdlog/sinks/stdout_sinks.h>
#include <spdlog/spdlog.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>

// Stack trace support (glibc Linux / macOS only).
// Android NDK and musl libc (Creality K1) don't ship execinfo.h.
#if defined(__APPLE__) || (defined(__linux__) && defined(__GLIBC__) && !defined(__ANDROID__))
#include <execinfo.h>
#define HELIX_ANOMALY_HAS_BACKTRACE 1
#endif

#include "system/telemetry_manager.h"

namespace {
// Capture the caller's backtrace and format as a comma-separated list of hex PCs.
// The telemetry resolver pipeline (scripts/telemetry-crashes.py) can symbolize
// hex PCs against the binary's symbol cache the same way it resolves crash frames.
// Skip 2 frames: this helper + helix_lvgl_anomaly itself.
std::string capture_backtrace_hex() {
#ifdef HELIX_ANOMALY_HAS_BACKTRACE
    constexpr int kMaxFrames = 24;
    constexpr int kSkipFrames = 2;
    void* frames[kMaxFrames];
    int n = ::backtrace(frames, kMaxFrames);
    std::string out;
    out.reserve(kMaxFrames * 16);
    for (int i = kSkipFrames; i < n; ++i) {
        char buf[24];
        std::snprintf(buf, sizeof(buf), "%s0x%lx", i == kSkipFrames ? "" : ",",
                      reinterpret_cast<unsigned long>(frames[i]));
        out += buf;
    }
    return out;
#else
    return std::string{};
#endif
}

std::atomic<helix_lvgl_anomaly_observer_fn> g_observer{nullptr};
} // namespace

// NAMESPACE_OK: C-linkage API beside helix_lvgl_anomaly(), declared in a C header
extern "C" void helix_lvgl_anomaly_set_observer(helix_lvgl_anomaly_observer_fn observer) {
    g_observer.store(observer, std::memory_order_release);
}

extern "C" void helix_lvgl_anomaly(const char* code, const char* context) {
    if (auto observer = g_observer.load(std::memory_order_acquire)) {
        observer(code, context);
    }
    // HELIX_LOG_ANOMALIES=1 also writes each anomaly to the log. Telemetry drops them in
    // tests and rate-limits them in the app, so this is how a run counts them.
    static const bool log_anomalies = [] {
        const char* v = std::getenv("HELIX_LOG_ANOMALIES");
        return v != nullptr && v[0] == '1';
    }();
    if (log_anomalies) {
        // Its own stderr logger, not the default one: the default can be a null sink (the
        // test binary installs one). Held for good: an anomaly can be reported from the
        // atexit chain, after spdlog's registry is gone.
        static const auto* logger =
            new std::shared_ptr<spdlog::logger>(std::make_shared<spdlog::logger>(
                "lvgl_anomaly", std::make_shared<spdlog::sinks::stderr_sink_mt>()));
        (*logger)->warn("[LvglAnomaly] {}: {}", code ? code : "unknown_anomaly",
                        context ? context : "");
    }
    // Use "display" category: it passes TelemetryManager's identifier check
    // and is semantically correct for LVGL/render-layer anomalies. Per-category
    // rate limit (1/5min) applies, so we share the budget with other display
    // errors.
    std::string ctx;
    ctx.reserve(384);
    if (context && *context) {
        ctx = context;
        ctx += " | ";
    }
    // Stable anchor: runtime address of helix_lvgl_anomaly itself.
    // Python-side resolver uses this to compute load_base directly
    // (base = runtime_anchor - file_offset_of_helix_lvgl_anomaly), avoiding
    // the heuristic guesswork that fails on PIE binaries. Bundles from older
    // builds lack this field and the resolver falls back to raw hex.
    {
        char anchor_buf[40];
        std::snprintf(anchor_buf, sizeof(anchor_buf), "runtime_anchor=0x%lx | ",
                      reinterpret_cast<unsigned long>(&helix_lvgl_anomaly));
        ctx += anchor_buf;
    }
    ctx += "bt=";
    ctx += capture_backtrace_hex();
    TelemetryManager::instance().record_error("display", code ? code : "unknown_anomaly", ctx);
}
