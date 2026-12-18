// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "core/text_io.h"

#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <optional>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include "hv/json.hpp" // JSON_HPP_OK: the json helpers are inline and templated

namespace helix::json_util {

/// Serialize @p j with invalid UTF-8 replaced instead of thrown on.
///
/// nlohmann defaults to error_handler_t::strict, which raises
/// json::type_error.316 for any string holding bytes UTF-8 cannot decode.
/// The text that reaches a save path is the text nothing validates — SSIDs,
/// printer and tool names, file names, macro text, gcode responses — so under
/// strict a single stray byte costs the whole document: the write either
/// terminates the process or, behind a catch, silently drops a change the user
/// made. ::replace substitutes U+FFFD for the offending bytes and keeps
/// everything else, so the save still lands.
///
/// Serialization can still run out of memory on a RAM-constrained target; this
/// removes the one failure free-form text makes routine.
///
/// @param indent  As json::dump(): -1 is compact, >= 0 pretty-prints.
inline std::string safe_dump(const nlohmann::json& j, int indent = -1) {
    return j.dump(indent, ' ', false, nlohmann::json::error_handler_t::replace);
}

// Every reader below is non-throwing: a missing key, a JSON null, a value of the
// wrong type or one out of range for the result yields the caller's default.
// nlohmann's own get<T>() and value() throw on all of those, and the ESP32
// build has no exceptions to catch them with, so a throwing read there is an
// abort. The as_* forms read a value already in hand (an array element, a
// found iterator); the safe_* forms look a key up in an object first.

namespace detail {

/// Convert a JSON value to int64_t. Returns false (leaving `out` untouched) if
/// the value is not a number/numeric-string or does not fit in an int64_t.
inline bool to_i64(const nlohmann::json& v, std::int64_t& out) {
    if (v.is_number_unsigned()) {
        const std::uint64_t u = v.get<std::uint64_t>();
        if (u > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
            return false;
        }
        out = static_cast<std::int64_t>(u);
        return true;
    }
    if (v.is_number_integer()) {
        out = v.get<std::int64_t>();
        return true;
    }
    if (v.is_number_float()) {
        const double d = v.get<double>();
        // -2^63 is exactly representable as a double; 2^63 is too, hence the
        // asymmetric comparison (values >= 2^63 do not fit).
        if (!std::isfinite(d) || d < -9223372036854775808.0 || d >= 9223372036854775808.0) {
            return false;
        }
        out = static_cast<std::int64_t>(d);
        return true;
    }
    if (v.is_string()) {
        const auto parsed = text_io::parse_leading<long long>(v.get_ref<const std::string&>());
        if (!parsed) {
            return false;
        }
        out = *parsed;
        return true;
    }
    return false;
}

/// Convert a JSON value to uint64_t. Returns false (leaving `out` untouched) if
/// the value is not a number/numeric-string, is negative, or overflows.
inline bool to_u64(const nlohmann::json& v, std::uint64_t& out) {
    if (v.is_number_unsigned()) {
        out = v.get<std::uint64_t>();
        return true;
    }
    if (v.is_number_integer()) {
        const std::int64_t i = v.get<std::int64_t>();
        if (i < 0) {
            return false;
        }
        out = static_cast<std::uint64_t>(i);
        return true;
    }
    if (v.is_number_float()) {
        const double d = v.get<double>();
        // 2^64 is exactly representable as a double; values >= it do not fit.
        if (!std::isfinite(d) || d < 0.0 || d >= 18446744073709551616.0) {
            return false;
        }
        out = static_cast<std::uint64_t>(d);
        return true;
    }
    if (v.is_string()) {
        const std::string& s = v.get_ref<const std::string&>();
        // strtoull silently WRAPS a negative literal ("-1" -> 2^64-1), so
        // reject a sign explicitly before parsing.
        for (char c : s) {
            if (std::isspace(static_cast<unsigned char>(c))) {
                continue;
            }
            if (c == '-') {
                return false;
            }
            break;
        }
        const auto parsed = text_io::parse_leading<unsigned long long>(s);
        if (!parsed) {
            return false;
        }
        out = *parsed;
        return true;
    }
    return false;
}

/// An object key given as a literal or a std::string, so find_* callers need no
/// `.c_str()`. Only valid for the duration of the call it is passed to.
struct KeyRef {
    const char* c_str;
    KeyRef(const char* key) : c_str(key) {}
    KeyRef(const std::string& key) : c_str(key.c_str()) {}
};

} // namespace detail

/// The value under @p key, or nullptr when @p j is not an object or lacks it.
///
/// Defined out of line: `find` and `end` inline a tree walk and two iterator
/// constructions into every caller, and every parser calls it.
const nlohmann::json* find_member(const nlohmann::json& j, detail::KeyRef key);

/// Whether @p j is an object holding @p key, whatever its value.
inline bool has_member(const nlohmann::json& j, detail::KeyRef key) {
    return find_member(j, key) != nullptr;
}

/// The value under @p key when it is a JSON object, else nullptr.
inline const nlohmann::json* find_object(const nlohmann::json& j, detail::KeyRef key) {
    const auto* v = find_member(j, key);
    return v && v->is_object() ? v : nullptr;
}

/// The value under @p key when it is a JSON array, else nullptr.
inline const nlohmann::json* find_array(const nlohmann::json& j, detail::KeyRef key) {
    const auto* v = find_member(j, key);
    return v && v->is_array() ? v : nullptr;
}

/// Mutable forms of find_member / find_object / find_array, for code that edits
/// the value it finds (config migrations). Same guards: nullptr when @p j is
/// not an object, lacks the key, or holds another type.
nlohmann::json* find_member(nlohmann::json& j, detail::KeyRef key);

inline nlohmann::json* find_object(nlohmann::json& j, detail::KeyRef key) {
    auto* v = find_member(j, key);
    return v && v->is_object() ? v : nullptr;
}

inline nlohmann::json* find_array(nlohmann::json& j, detail::KeyRef key) {
    auto* v = find_member(j, key);
    return v && v->is_array() ? v : nullptr;
}

/// The value reached by walking @p key then each of @p rest through nested
/// objects, or nullptr when any step is missing or not an object. A Moonraker
/// reply nests what a caller wants two or three levels down
/// (`find_path(reply, "result", "status")`), and every level needs the same
/// guard.
template <typename... Rest>
const nlohmann::json* find_path(const nlohmann::json& j, const char* key, Rest... rest) {
    const auto* v = find_member(j, key);
    if constexpr (sizeof...(rest) == 0) {
        return v;
    } else {
        return v ? find_path(*v, rest...) : nullptr;
    }
}

/// A string value. @p accept_number also takes a JSON integer, returned as its
/// decimal text. Off by default because a number arriving where a string was
/// declared is usually a bug worth defaulting away. Some firmwares do send one
/// anyway - a field they format back unquoted makes the round trip as a number
/// even though their own schema calls it a string - and a reader that has
/// confirmed that is the case opts in here rather than hand-rolling the
/// widened copy.
inline std::string as_string(const nlohmann::json& v, const std::string& def = "",
                             bool accept_number = false) {
    if (v.is_string()) {
        return v.get<std::string>();
    }
    if (accept_number && v.is_number_integer()) {
        return std::to_string(v.get<long long>());
    }
    return def;
}

/// A float from a number or a numeric string; non-finite values yield @p def.
inline float as_float(const nlohmann::json& v, float def = 0.0f) {
    float result = def;
    if (v.is_number()) {
        result = v.get<float>();
    } else if (v.is_string()) {
        result = text_io::parse_leading<float>(v.get_ref<const std::string&>()).value_or(def);
    }
    return std::isfinite(result) ? result : def;
}

/// A double from a number or a numeric string; non-finite values yield @p def.
inline double as_double(const nlohmann::json& v, double def = 0.0) {
    double result = def;
    if (v.is_number()) {
        result = v.get<double>();
    } else if (v.is_string()) {
        result = text_io::parse_leading<double>(v.get_ref<const std::string&>()).value_or(def);
    }
    return std::isfinite(result) ? result : def;
}

/// A bool from a bool, number or string.
///
/// Coercion policy (deliberate — do not widen without thought):
///   - JSON bool              -> used directly
///   - JSON number            -> 0 is false, any other finite value is true.
///                               Non-finite (NaN/Inf) returns `def`.
///   - JSON string            -> ONLY an exact, case-insensitive match against
///                               "true"/"false", "1"/"0", "yes"/"no", "on"/"off"
///                               is honored. Anything else returns `def`.
///   - null / missing / other -> `def`
///
/// The string whitelist is closed on purpose. The tempting shorthand — treating
/// any non-empty string as true — reads the string "false" as TRUE, which is
/// strictly worse than having no value at all. An unrecognized spelling is a
/// payload we do not understand, so we return the caller's default rather than
/// guess at it.
///
/// Prefer `.find()` + `is_boolean()` at sites where a wrong-typed value should
/// be treated as "no reading available" and skipped entirely, rather than
/// silently collapsing to `def` — see ams_backend_snapmaker.cpp for that idiom.
/// Use this helper when a default genuinely is the right answer.
inline bool as_bool(const nlohmann::json& v, bool def = false) {
    if (v.is_boolean()) {
        return v.get<bool>();
    }
    if (v.is_number()) {
        const double d = v.get<double>();
        if (!std::isfinite(d)) {
            return def;
        }
        return d != 0.0;
    }
    if (v.is_string()) {
        std::string s = v.get<std::string>();
        for (char& c : s) {
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
        if (s == "true" || s == "1" || s == "yes" || s == "on") {
            return true;
        }
        if (s == "false" || s == "0" || s == "no" || s == "off") {
            return false;
        }
        return def;
    }
    return def;
}

/// An int from a number or a numeric string. Values outside the int range
/// yield @p def: a JSON 5000000000 is `def`, not a truncated 705032704.
inline int as_int(const nlohmann::json& v, int def = 0) {
    std::int64_t out = 0;
    if (!detail::to_i64(v, out) || out < std::numeric_limits<int>::min() ||
        out > std::numeric_limits<int>::max()) {
        return def;
    }
    return static_cast<int>(out);
}

/// An int64_t from a number or a numeric string.
inline std::int64_t as_int64(const nlohmann::json& v, std::int64_t def = 0) {
    std::int64_t out = 0;
    return detail::to_i64(v, out) ? out : def;
}

/// A uint64_t from a number or a numeric string. Negative values, including
/// the string "-1" that strtoull would otherwise wrap, yield @p def.
inline std::uint64_t as_uint64(const nlohmann::json& v, std::uint64_t def = 0) {
    std::uint64_t out = 0;
    return detail::to_u64(v, out) ? out : def;
}

/// As as_uint64, plus a narrowing guard: on 32-bit targets (AD5M/MIPS32, K1
/// armv7) a value that fits in a uint64_t but not a size_t yields @p def
/// rather than truncating.
inline std::size_t as_size_t(const nlohmann::json& v, std::size_t def = 0) {
    std::uint64_t out = 0;
    if (!detail::to_u64(v, out)) {
        return def;
    }
    // Round-trip rather than compare against size_t's max. Where the two types
    // are the same width that comparison is tautologically false, and clang
    // diagnoses it under -Werror even though the if-constexpr discards the
    // branch — the body of a discarded branch is still analysed outside a
    // template. Narrow-then-widen is correct at every width and needs no guard.
    const std::size_t narrowed = static_cast<std::size_t>(out);
    if (static_cast<std::uint64_t>(narrowed) != out) {
        return def;
    }
    return narrowed;
}

inline std::string safe_string(const nlohmann::json& j, const char* key,
                               const std::string& def = "", bool accept_number = false) {
    const auto* v = find_member(j, key);
    return v ? as_string(*v, def, accept_number) : def;
}

inline float safe_float(const nlohmann::json& j, const char* key, float def = 0.0f) {
    const auto* v = find_member(j, key);
    return v ? as_float(*v, def) : def;
}

inline double safe_double(const nlohmann::json& j, const char* key, double def = 0.0) {
    const auto* v = find_member(j, key);
    return v ? as_double(*v, def) : def;
}

inline bool safe_bool(const nlohmann::json& j, const char* key, bool def = false) {
    const auto* v = find_member(j, key);
    return v ? as_bool(*v, def) : def;
}

inline int safe_int(const nlohmann::json& j, const char* key, int def = 0) {
    const auto* v = find_member(j, key);
    return v ? as_int(*v, def) : def;
}

inline std::int64_t safe_int64(const nlohmann::json& j, const char* key, std::int64_t def = 0) {
    const auto* v = find_member(j, key);
    return v ? as_int64(*v, def) : def;
}

inline std::uint64_t safe_uint64(const nlohmann::json& j, const char* key, std::uint64_t def = 0) {
    const auto* v = find_member(j, key);
    return v ? as_uint64(*v, def) : def;
}

inline std::size_t safe_size_t(const nlohmann::json& j, const char* key, std::size_t def = 0) {
    const auto* v = find_member(j, key);
    return v ? as_size_t(*v, def) : def;
}

// The read_* forms below are strict where the as_*/safe_* forms coerce: a value
// of another type is nullopt rather than a default, so a caller can skip a field
// it cannot read instead of showing a made-up value for it. Numbers are not
// range-checked: get<T>() narrows them exactly as a hand-written
// `is_number() && get<T>()` guard does.

/// The value of @p v as a T, or nullopt when it is not one. Numbers read as any
/// arithmetic T except bool, which only a JSON boolean satisfies; a float read
/// as an integral T truncates toward zero. Strings are never parsed as numbers.
template <typename T> [[nodiscard]] std::optional<T> read_scalar(const nlohmann::json& v) {
    if constexpr (std::is_same_v<T, bool>) {
        if (v.is_boolean()) {
            return v.get<bool>();
        }
    } else if constexpr (std::is_same_v<T, std::string>) {
        if (v.is_string()) {
            return v.get<std::string>();
        }
    } else if constexpr (std::is_arithmetic_v<T>) {
        if (v.is_number()) {
            return v.get<T>();
        }
    }
    return std::nullopt;
}

/// A JSON integer (not a float) that fits an int, as an int; nullopt for anything else,
/// a larger integer included rather than wrapped.
[[nodiscard]] inline std::optional<int> read_integer(const nlohmann::json& v) {
    if (v.is_number_unsigned()) {
        const auto u = v.get<std::uint64_t>();
        if (u > static_cast<std::uint64_t>(std::numeric_limits<int>::max())) {
            return std::nullopt;
        }
        return static_cast<int>(u);
    }
    if (v.is_number_integer()) {
        const auto i = v.get<std::int64_t>();
        if (i < std::numeric_limits<int>::min() || i > std::numeric_limits<int>::max()) {
            return std::nullopt;
        }
        return static_cast<int>(i);
    }
    return std::nullopt;
}

/// The member @p key of @p obj as a T, or nullopt when @p obj is not an object,
/// lacks the key, or holds a null or another type there. A delta frame omits
/// what did not change, so absent is "no change" and never a default.
template <typename T>
[[nodiscard]] std::optional<T> read_field(const nlohmann::json& obj, detail::KeyRef key) {
    const auto* v = find_member(obj, key);
    return v ? read_scalar<T>(*v) : std::nullopt;
}

/// The member @p key of @p obj as an integer (floats refused), or nullopt.
[[nodiscard]] inline std::optional<int> read_integer_field(const nlohmann::json& obj,
                                                           detail::KeyRef key) {
    const auto* v = find_member(obj, key);
    return v ? read_integer(*v) : std::nullopt;
}

/// The payload object of a Moonraker notification frame, or nullptr.
///
/// Notifications carry their payload as the single element of a `params` array
/// - `notify_history_changed` and `notify_filelist_changed` both do - and a
/// method callback is handed the whole JSON-RPC message, so every reader has to
/// walk down to it. Returns nullptr for a frame shaped any other way, which is
/// what a caller must treat as "nothing to act on"; reading the fields is left
/// to the caller, because each notification names different ones.
inline const nlohmann::json* notification_payload(const nlohmann::json& msg) {
    const auto params_it = msg.find("params");
    if (params_it == msg.end() || !params_it->is_array() || params_it->empty()) {
        return nullptr;
    }
    const nlohmann::json& payload = (*params_it)[0];
    return payload.is_object() ? &payload : nullptr;
}

/// The `action` field of a Moonraker notification payload, or an empty string.
inline std::string notification_action(const nlohmann::json& msg) {
    const nlohmann::json* payload = notification_payload(msg);
    return payload ? safe_string(*payload, "action") : std::string();
}

/**
 * @brief Whether a notify_filelist_changed operation is one the gcodes listing
 * cares about.
 *
 * Moonraker fires the same notification for every registered directory, and
 * printers write to `config` constantly: an AFC unit rewrites `AFC/AFC.var.unit`
 * on every SET_* command and a SAVE_VARIABLE delayed_gcode rewrites
 * `saved_variables.cfg`. Consumers that only track gcode files must filter on
 * the root or pay a full round trip for each of those writes.
 *
 * `item` always describes the operation's DESTINATION; a move or copy attaches
 * its origin as `source_item`, and either end being `gcodes` counts, because a
 * file moved out of gcodes leaves the listing stale just as one moved in
 * changes it. The two ends fail differently on empty: an empty item root means
 * the payload had no shape we recognise, so treat it as relevant, because going
 * stale is worse than one extra round trip — but `source_item` rides along only
 * on a move or copy, so an empty source root is the norm for uploads, creates
 * and deletes, and treating it as relevant would admit every root again and
 * make the filter inert.
 *
 * Exact match, not a prefix: a separately registered root such as
 * "gcodes_backup" is a different directory.
 *
 * Both ends are required arguments. A caller that looks at the item root alone
 * is the failure this predicate exists to prevent, and a default would let the
 * compiler wave the next one through; pass an empty string for the frames that
 * carry no `source_item`.
 */
inline bool filelist_change_affects_gcodes(const std::string& item_root,
                                           const std::string& source_root) {
    return item_root.empty() || item_root == "gcodes" || source_root == "gcodes";
}

namespace detail {

/// A non-owning reference to a callable, for passing a lambda to an out-of-line
/// function without instantiating std::function's copy and manager thunks. Valid
/// only while the callable it was built from is alive: pass it down, never store it.
template <typename Sig> class FunctionRef;

template <typename R, typename... Args> class FunctionRef<R(Args...)> {
  public:
    template <typename F,
              typename = std::enable_if_t<!std::is_same_v<std::decay_t<F>, FunctionRef> &&
                                          std::is_invocable_r_v<R, F&, Args...>>>
    FunctionRef(F&& f) // NOLINT(google-explicit-constructor): implicit so a lambda binds directly
        : obj_(const_cast<void*>(static_cast<const void*>(&f))),
          call_([](void* o, Args... args) -> R {
              return (*static_cast<std::remove_reference_t<F>*>(o))(std::forward<Args>(args)...);
          }) {}

    R operator()(Args... args) const {
        return call_(obj_, std::forward<Args>(args)...);
    }

  private:
    void* obj_;
    R (*call_)(void*, Args...);
};

} // namespace detail

/**
 * Calls @p fn(key, value) for each member of @p j, in key order. Does nothing
 * when @p j is not an object.
 *
 * A `for (auto it = j.begin(); it != j.end(); ++it)` loop inlines the iterator
 * construction, comparison and increment at every call site; this is the same
 * walk compiled once, out of line. A `continue` in the loop body is a `return`
 * from @p fn.
 */
void for_each_member(const nlohmann::json& j,
                     detail::FunctionRef<void(const std::string&, const nlohmann::json&)> fn);

/// Calls @p fn(element) for each element of @p j when it is an array; does
/// nothing otherwise. The out-of-line counterpart of a range-for over an array.
void for_each_element(const nlohmann::json& j, detail::FunctionRef<void(const nlohmann::json&)> fn);

/// Calls @p pred(element) for each element of @p j in order until it returns
/// true. True when it did; false when none did or @p j is not an array. The
/// out-of-line counterpart of a range-for that returns or breaks at a match.
bool any_element(const nlohmann::json& j, detail::FunctionRef<bool(const nlohmann::json&)> pred);

/// any_element over the members of an object: @p pred(key, value) in key order
/// until it returns true. False when none did or @p j is not an object.
bool any_member(const nlohmann::json& j,
                detail::FunctionRef<bool(const std::string&, const nlohmann::json&)> pred);

/// for_each_member over a mutable object: @p fn may change each value in place.
/// Adding or erasing members of @p j inside @p fn is not allowed.
void for_each_member(nlohmann::json& j,
                     detail::FunctionRef<void(const std::string&, nlohmann::json&)> fn);

/// for_each_element over a mutable array: @p fn may change each element in place.
/// Adding or erasing elements of @p j inside @p fn is not allowed.
void for_each_element(nlohmann::json& j, detail::FunctionRef<void(nlohmann::json&)> fn);

/**
 * A JSON array of the given strings, in order.
 *
 * `json::array({"a", "b"})` builds one `json_ref` per element at the call site,
 * and the compiler inlines that construction into every caller. This builds the
 * same array from a table of pointers in one out-of-line function, so a
 * subscription field list or any other constant string list costs a call
 * instead of a per-element constructor sequence. The result compares equal to
 * the `json::array` form.
 */
nlohmann::json string_array(std::initializer_list<const char*> items);

/// string_array over strings that are only known at run time.
nlohmann::json string_array(const std::vector<std::string>& items);

/**
 * Builds a JSON object one member at a time through out-of-line adds.
 *
 * `json{{"k", v}, ...}` constructs a `json_ref` per member at the call site and
 * the compiler inlines every one; each add() here is a call into one shared
 * function. Overloads exist for the member types the status and persistence
 * code stores, and any other type does not compile (nullptr stores JSON null), so a new one is
 * added here once rather than converted at each call site.
 */
class ObjectBuilder {
  public:
    ObjectBuilder();
    ~ObjectBuilder();
    ObjectBuilder(const ObjectBuilder&) = delete;
    ObjectBuilder& operator=(const ObjectBuilder&) = delete;

    /// A null @p value stores JSON null, as does the nullptr overload below, so an
    /// absent C string reads the same as an explicit null.
    ObjectBuilder& add(const char* key, const char* value);
    ObjectBuilder& add(const char* key, std::nullptr_t);
    ObjectBuilder& add(const char* key, const std::string& value);
    ObjectBuilder& add(const char* key, bool value);
    ObjectBuilder& add(const char* key, int value);
    // long and long long rather than int64_t: int64_t is long on 64-bit hosts and long long
    // on the 32-bit targets, so one int64_t overload makes a long argument resolve on the
    // host and turn ambiguous only in the cross build.
    ObjectBuilder& add(const char* key, long value);
    ObjectBuilder& add(const char* key, long long value);
    ObjectBuilder& add(const char* key, double value);
    ObjectBuilder& add(const char* key, nlohmann::json value);
    /// An array of the strings in @p values, in order.
    ObjectBuilder& add_strings(const char* key, const std::vector<std::string>& values);

    /// The finished object. The builder is left empty.
    nlohmann::json build();

  private:
    nlohmann::json object_;
};

/**
 * An object whose members are the given names, each null: the shape of a
 * Moonraker `objects` map that asks for every field of every named object.
 *
 * `json{{"a", nullptr}, {"b", nullptr}}` builds one `json_ref` pair per name at
 * the call site; this builds the same object in one out-of-line function. The
 * result compares equal to the brace-init form.
 */
nlohmann::json null_object(std::initializer_list<const char*> names);

/// null_object over names that are only known at run time.
nlohmann::json null_object(const std::vector<std::string>& names);

/// `{"objects": objects}`, the params of `printer.objects.query` and
/// `printer.objects.subscribe`, built out of line.
nlohmann::json objects_params(nlohmann::json objects);

/// `{"objects": {"configfile": [fields...]}}`: a `printer.objects.query` for the
/// given configfile sections (`"settings"`, `"config"`). Moonraker has no
/// finer selector, so each call returns the whole resolved config.
nlohmann::json configfile_params(std::initializer_list<const char*> fields);

} // namespace helix::json_util
