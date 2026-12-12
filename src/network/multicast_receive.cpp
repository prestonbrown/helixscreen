// SPDX-License-Identifier: GPL-3.0-or-later

#include "multicast_receive.h"

#include <spdlog/spdlog.h>

#include <mutex>

#ifdef __ANDROID__
#include "system/android_jni.h"

#include <SDL_system.h>
#include <jni.h>
#endif

namespace helix {

namespace {

#ifdef __ANDROID__
/// HelixActivity.setMulticastReceiveWanted(boolean): it holds the MulticastLock while
/// the app is in the foreground and some hold wants it.
void platform_sink(bool wanted) {
    JNIEnv* env = static_cast<JNIEnv*>(SDL_AndroidGetJNIEnv());
    if (!env) {
        return;
    }
    jclass cls = helix::android::helix_activity_class(env);
    if (!cls) {
        return;
    }
    jmethodID method = env->GetStaticMethodID(cls, "setMulticastReceiveWanted", "(Z)V");
    if (!method) {
        env->ExceptionClear();
        spdlog::warn("[Multicast] HelixActivity.setMulticastReceiveWanted not found");
        return;
    }
    env->CallStaticVoidMethod(cls, method, static_cast<jboolean>(wanted));
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        spdlog::warn("[Multicast] setMulticastReceiveWanted({}) threw", wanted);
    }
}
#else
void platform_sink(bool /*wanted*/) {}
#endif

std::mutex g_mutex;
int g_holds = 0;
std::function<void(bool)> g_test_sink;

/// Called under g_mutex, so the sink sees changes in the order they happened.
void notify(bool wanted) {
    spdlog::debug("[Multicast] Inbound multicast {}", wanted ? "wanted" : "released");
    if (g_test_sink) {
        g_test_sink(wanted);
    } else {
        platform_sink(wanted);
    }
}

} // namespace

MulticastReceiveHold::MulticastReceiveHold() {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_holds++ == 0) {
        notify(true);
    }
}

MulticastReceiveHold::~MulticastReceiveHold() {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (--g_holds == 0) {
        notify(false);
    }
}

void set_multicast_receive_sink_for_test(std::function<void(bool wanted)> sink) {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_test_sink = std::move(sink);
}

} // namespace helix
