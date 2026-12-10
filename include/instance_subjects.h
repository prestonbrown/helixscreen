// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "core/subject.h"
#include "subject_managed_panel.h"

#include <cstddef>
#include <deque>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace helix {

/// @p id made usable as a subject-name prefix inside an XML expression: `cond`
/// identifiers take only `[A-Za-z0-9_]`, so `fan:2` becomes `fan_2`. Keep the
/// whole name under 64 characters too; the expression tokenizer truncates past it.
inline std::string expr_safe_prefix(std::string_view id) {
    std::string prefix(id);
    for (char& c : prefix) {
        const bool ok =
            (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
        if (!ok)
            c = '_';
    }
    return prefix;
}

/**
 * Subjects one instance of a surface publishes under names no other instance
 * shares, handed to its component as props.
 *
 * For a surface that can exist twice (two modals of one class kept alive, two
 * maps on screen): each instance's XML binds its own subjects, whichever
 * instance published last. publish() names a subject "<prefix>_<suffix>" and
 * records the prop that carries the name; attrs() is the prop list for
 * lv_xml_create() or Modal::show(). Destroying this object (or reset())
 * withdraws the names and deinits the subjects, so declare it AFTER the
 * helix::Subject members it publishes: members die in reverse order.
 */
class InstanceSubjects {
  public:
    /// @param base Readable stem for this instance's names, e.g. "exclude_map".
    explicit InstanceSubjects(const char* base)
        : base_(base), prefix_(next_instance_prefix(base)) {}

    /// Tag for an owner that already has a unique, stable name.
    struct ExactPrefix {};
    /// Names are "<prefix>_<suffix>" with @p prefix as given: an owner whose
    /// XML composes the names itself (`${inst}_rung`) from a prefix it passes.
    InstanceSubjects(std::string prefix, ExactPrefix)
        : base_(prefix), prefix_(std::move(prefix)), exact_(true) {}
    ~InstanceSubjects() {
        subjects_.deinit_all();
    }

    InstanceSubjects(const InstanceSubjects&) = delete;
    InstanceSubjects& operator=(const InstanceSubjects&) = delete;

    /// Publish an initialised @p subject as "<prefix>_<suffix>" and pass that
    /// name to the component as prop @p prop.
    void publish(lv_subject_t* subject, const char* prop, const char* suffix) {
        names_.push_back(prefix_ + "_" + suffix);
        subjects_.publish(names_.back().c_str(), subject);
        props_.emplace_back(prop);
    }

    /// Withdraw every name and deinit the subjects, then take a fresh prefix
    /// (an exact prefix is kept): for an owner that rebuilds its view and
    /// publishes again.
    void reset() {
        subjects_.deinit_all();
        owned_ints_.clear();
        owned_strings_.clear();
        names_.clear();
        props_.clear();
        if (!exact_)
            prefix_ = next_instance_prefix(base_.c_str());
    }

    /// prop/name pairs for publish()ed subjects, nullptr-terminated. Valid until
    /// the next publish() or reset().
    const char** attrs() {
        attrs_.clear();
        for (size_t i = 0; i < names_.size(); ++i) {
            if (props_[i].empty())
                continue;
            attrs_.push_back(props_[i].c_str());
            attrs_.push_back(names_[i].c_str());
        }
        attrs_.push_back(nullptr);
        return attrs_.data();
    }

    /// Create an int subject this object owns, published as "<prefix>_<suffix>"
    /// with no prop of its own: the component composes the name from the prefix.
    lv_subject_t* add_int(const char* suffix, int32_t initial) {
        Subject& subject = owned_ints_.emplace_back();
        names_.push_back(prefix_ + "_" + suffix);
        UI_MANAGED_SUBJECT_INT(subject, initial, names_.back().c_str(), subjects_);
        props_.emplace_back();
        return subject.get();
    }

    /// add_int() for a color subject.
    lv_subject_t* add_color(const char* suffix, lv_color_t initial) {
        Subject& subject = owned_ints_.emplace_back();
        names_.push_back(prefix_ + "_" + suffix);
        UI_MANAGED_SUBJECT_COLOR(subject, initial, names_.back().c_str(), subjects_);
        props_.emplace_back();
        return subject.get();
    }

    /// add_int() for a string of up to @p capacity - 1 characters.
    lv_subject_t* add_string(const char* suffix, size_t capacity, const char* initial) {
        OwnedString& owned = owned_strings_.emplace_back();
        owned.buf.assign(capacity, '\0');
        names_.push_back(prefix_ + "_" + suffix);
        UI_MANAGED_SUBJECT_STRING_N(owned.subject, owned.buf.data(), owned.buf.size(),
                                    initial ? initial : "", names_.back().c_str(), subjects_);
        props_.emplace_back();
        return owned.subject.get();
    }

    [[nodiscard]] bool empty() const {
        return names_.empty();
    }

    const std::string& prefix() const {
        return prefix_;
    }

    /// Death signal for the subjects this object owns: pass it when observing them.
    [[nodiscard]] SubjectLifetime lifetime() const {
        return subjects_.get_subjects_lifetime();
    }

  private:
    struct OwnedString {
        Subject subject;
        std::vector<char> buf;
    };

    std::string base_;
    std::string prefix_;
    bool exact_ = false;
    /// Storage for add_int()/add_color()/add_string(). Declared before subjects_, so the
    /// names are withdrawn before the storage goes.
    std::deque<Subject> owned_ints_;
    std::deque<OwnedString> owned_strings_;
    SubjectManager subjects_;
    // attrs() rebuilds its pointers on each call, so names_ may reallocate freely.
    std::vector<std::string> names_;
    std::vector<std::string> props_;
    std::vector<const char*> attrs_;
};

} // namespace helix
