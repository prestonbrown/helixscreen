// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "subject_debug_registry.h"

#include "helix/xml/scoped_subject_registry.h"
#include "subject_managed_panel.h"

#include <spdlog/spdlog.h>

#include <atomic>

/// True between the singleton's construction and destruction.
///
/// SubjectManager::deinit_all() unregisters through this registry, and panels in
/// static storage run that during static destruction — potentially after this
/// singleton is gone, where locking a destroyed mutex_ aborts the process with
/// "mutex lock failed: Invalid argument".
///
/// Zero-initialized before any dynamic initialization and never destroyed (it is
/// trivially destructible), so it stays readable for the whole process, including
/// after ~SubjectDebugRegistry. That makes a late unregister a no-op instead of an
/// abort — correct, because nothing can look the entry up after the registry dies
/// either. Preferred over leaking the singleton: the lifetime stays honest.
static std::atomic<bool> g_registry_alive{false};

SubjectDebugRegistry::SubjectDebugRegistry() {
    g_registry_alive.store(true, std::memory_order_release);
}

SubjectDebugRegistry::~SubjectDebugRegistry() {
    g_registry_alive.store(false, std::memory_order_release);
}

SubjectDebugRegistry& SubjectDebugRegistry::instance() {
    static SubjectDebugRegistry instance;
    return instance;
}

void SubjectDebugRegistry::register_subject(lv_subject_t* subject, std::string_view name,
                                            lv_subject_type_t type, const char* file, int line) {
    if (subject == nullptr) {
        return;
    }
    helix::SubjectName interned(name);
    std::lock_guard<std::mutex> lock(mutex_);
    subjects_[subject] = SubjectDebugInfo{interned, type, file != nullptr ? file : "", line};
    name_to_subject_[std::move(interned)] = subject;
}

void SubjectDebugRegistry::unregister_subject(lv_subject_t* subject) {
    if (subject == nullptr) {
        return;
    }
    // See g_registry_alive: a panel destroyed after this singleton would otherwise
    // lock a destroyed mutex_ and abort. Nothing can query the entry at that point
    // either, so dropping the work is the correct outcome, not a papered-over bug.
    if (!g_registry_alive.load(std::memory_order_acquire)) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = subjects_.find(subject);
    if (it == subjects_.end()) {
        return;
    }
    // Drop the reverse mapping only when it still points at THIS subject. A newer
    // instance may already have re-registered the same name at a different address
    // (panels are destroyed and rebuilt); erasing blindly would strip the live
    // entry and leave lookup_by_name() answering for a subject that is going away.
    auto name_it = name_to_subject_.find(it->second.name);
    if (name_it != name_to_subject_.end() && name_it->second == subject) {
        name_to_subject_.erase(name_it);
    }
    subjects_.erase(it);
}

const SubjectDebugInfo* SubjectDebugRegistry::lookup(lv_subject_t* subject) {
    if (subject == nullptr) {
        return nullptr;
    }
    // Mirrors unregister_subject(): a caller running during static destruction
    // (SubjectManager::deinit_all) would otherwise lock a destroyed mutex_.
    if (!g_registry_alive.load(std::memory_order_acquire)) {
        return nullptr;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    auto it = subjects_.find(subject);
    if (it == subjects_.end()) {
        return nullptr;
    }
    return &it->second;
}

std::string SubjectDebugRegistry::type_name(lv_subject_type_t type) {
    switch (type) {
    case LV_SUBJECT_TYPE_INVALID:
        return "INVALID";
    case LV_SUBJECT_TYPE_NONE:
        return "NONE";
    case LV_SUBJECT_TYPE_INT:
        return "INT";
    case LV_SUBJECT_TYPE_FLOAT:
        return "FLOAT";
    case LV_SUBJECT_TYPE_POINTER:
        return "POINTER";
    case LV_SUBJECT_TYPE_COLOR:
        return "COLOR";
    case LV_SUBJECT_TYPE_GROUP:
        return "GROUP";
    case LV_SUBJECT_TYPE_STRING:
        return "STRING";
    default:
        return "UNKNOWN";
    }
}

lv_subject_t* SubjectDebugRegistry::lookup_by_name(std::string_view name) {
    // Same late-caller safety as lookup(): deinit_all() consults this during
    // static destruction and must not lock a destroyed mutex_.
    if (!g_registry_alive.load(std::memory_order_acquire)) {
        return nullptr;
    }
    // A name no live handle holds was never registered, or is registered no more.
    const helix::SubjectName key = helix::SubjectName::find(name);
    if (key == helix::SubjectName()) {
        return nullptr;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = name_to_subject_.find(key);
    if (it == name_to_subject_.end()) {
        return nullptr;
    }
    return it->second;
}

std::vector<std::pair<std::string, SubjectDebugInfo>> SubjectDebugRegistry::list_all() {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<std::pair<std::string, SubjectDebugInfo>> result;
    result.reserve(subjects_.size());
    for (const auto& [ptr, info] : subjects_) {
        result.emplace_back(std::string(info.name.view()), info);
    }
    return result;
}

void SubjectDebugRegistry::dump_all_subjects() {
    std::lock_guard<std::mutex> lock(mutex_);
    spdlog::debug("[SubjectDebugRegistry] Registered subjects: {}", subjects_.size());

    for (const auto& [ptr, info] : subjects_) {
        spdlog::debug("[SubjectDebugRegistry]   {} ({}): {} @ {}:{}", static_cast<void*>(ptr),
                      type_name(info.type), info.name.view(), info.file, info.line);
    }
}

void SubjectDebugRegistry::clear() {
    std::lock_guard<std::mutex> lock(mutex_);
    subjects_.clear();
    name_to_subject_.clear();
}

namespace helix {

void publish_subject(lv_subject_t* subject, const char* name, lv_subject_type_t type,
                     const char* file, int line) {
    helix::xml::register_subject_in_current_scope(name, subject);
#if HELIX_SUBJECT_DEBUG_REGISTRY_ENABLED
    SubjectDebugRegistry::instance().register_subject(subject, name != nullptr ? name : "", type,
                                                      file, line);
#else
    (void)type;
    (void)file;
    (void)line;
#endif
}

void publish_managed_subject(SubjectManager& manager, lv_subject_t* subject, const char* xml_name,
                             lv_subject_type_t type, const char* file, int line) {
    helix::xml::register_subject_in_current_scope(xml_name, subject);
    manager.register_subject(subject, xml_name);
#if HELIX_SUBJECT_DEBUG_REGISTRY_ENABLED
    SubjectDebugRegistry::instance().register_subject(subject, xml_name != nullptr ? xml_name : "",
                                                      type, file, line);
#else
    (void)type;
    (void)file;
    (void)line;
#endif
}

// The helpers' own file and line parameters, passed on: as the two trailing
// arguments of publish_managed_subject(), and as a sibling helper's tail.
#if HELIX_SUBJECT_DEBUG_REGISTRY_ENABLED
#define HELIX_SUBJECT_SITE_FORWARD file, line
#define HELIX_SUBJECT_SITE_TAIL_FORWARD , file, line
#else
#define HELIX_SUBJECT_SITE_FORWARD nullptr, 0
#define HELIX_SUBJECT_SITE_TAIL_FORWARD
#endif

void managed_subject_int(SubjectManager& manager, Subject& subject, int32_t value,
                         const char* xml_name HELIX_SUBJECT_SITE_PARAMS) {
    subject_init_int(subject, value);
    publish_managed_subject(manager, &subject, xml_name, LV_SUBJECT_TYPE_INT,
                            HELIX_SUBJECT_SITE_FORWARD);
}

void managed_subject_pointer(SubjectManager& manager, Subject& subject, void* value,
                             const char* xml_name HELIX_SUBJECT_SITE_PARAMS) {
    subject_init_pointer(subject, value);
    publish_managed_subject(manager, &subject, xml_name, LV_SUBJECT_TYPE_POINTER,
                            HELIX_SUBJECT_SITE_FORWARD);
}

void managed_subject_color(SubjectManager& manager, Subject& subject, lv_color_t value,
                           const char* xml_name HELIX_SUBJECT_SITE_PARAMS) {
    subject_init_color(subject, value);
    publish_managed_subject(manager, &subject, xml_name, LV_SUBJECT_TYPE_COLOR,
                            HELIX_SUBJECT_SITE_FORWARD);
}

void managed_subject_string(SubjectManager& manager, Subject& subject, char* buf, size_t size,
                            const char* value, const char* xml_name HELIX_SUBJECT_SITE_PARAMS) {
    subject_init_string(subject, buf, nullptr, size, value);
    publish_managed_subject(manager, &subject, xml_name, LV_SUBJECT_TYPE_STRING,
                            HELIX_SUBJECT_SITE_FORWARD);
}

void managed_subject_string_n(SubjectManager& manager, Subject& subject, char* buf, size_t size,
                              const char* value, const char* xml_name HELIX_SUBJECT_SITE_PARAMS) {
    snprintf(buf, size, "%s", value);
    managed_subject_string(manager, subject, buf, size, buf,
                           xml_name HELIX_SUBJECT_SITE_TAIL_FORWARD);
}

#undef HELIX_SUBJECT_SITE_FORWARD
#undef HELIX_SUBJECT_SITE_TAIL_FORWARD

} // namespace helix
