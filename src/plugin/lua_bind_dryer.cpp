// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#if HELIX_HAS_PLUGINS

// helix.dryer: a plugin registers a filament dryer that stands beside the printer. The
// registry (standalone_dryer.h) validates every spec and reading; this file converts
// Lua tables to those types, holds the plugin's callbacks, and never lets a callback
// run once its runtime is gone.

#include "lua_bindings.h"
#include "standalone_dryer.h"
#include "utf8_validation.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>
#include <lvgl.h>
#include <map>
#include <memory>
#include <string>
#include <string_view>

namespace helix::plugin {

namespace {

namespace sd = helix::standalone_dryer;

RegistryKey g_dryer_state_key{"dryer_state"};
const char kDryerMeta[] = "helix.dryer";

constexpr const char* kUnavailable = "helix.dryer is not available";
constexpr size_t kMaxNativeObjectBytes = 64;
constexpr double kMaxIntegerInput = 1e9;

/// One registered dryer: the Lua functions its closures call. The closures hold their own
/// copies of the refs, so a registry that outlives this entry cannot read freed memory.
struct DryerEntry {
    std::string id;
    int start_ref = LUA_NOREF;
    int stop_ref = LUA_NOREF;
    int keep_dry_ref = LUA_NOREF;
};

/// Per-runtime state. Dies in the runtime's closer, before lua_close: the registry's own
/// refs go with the Lua state, so the closer unrefs nothing.
struct DryerState {
    std::string owner;
    std::map<uint64_t, DryerEntry> entries; ///< by handle serial
    uint64_t next_serial = 1;
};

DryerState* dryer_state(lua_State* L) {
    lua_rawgetp(L, LUA_REGISTRYINDEX, &g_dryer_state_key);
    auto* s = static_cast<DryerState*>(lua_touserdata(L, -1));
    lua_pop(L, 1);
    return s;
}

sd::IStandaloneDryerSink& sink_of(lua_State* L) {
    sd::IStandaloneDryerSink* sink = context(L).backend.dryers;
    if (!sink)
        luaL_error(L, "%s", kUnavailable);
    return *sink;
}

// --- Lua table readers ---------------------------------------------------------------

/// Calls fn(key) for every entry of the table at `idx` with the value on top of the stack.
/// Raises when a key is not a string.
template <typename Fn> void for_each_field(lua_State* L, int idx, const char* what, Fn&& fn) {
    idx = lua_absindex(L, idx);
    lua_pushnil(L);
    while (lua_next(L, idx) != 0) {
        if (lua_type(L, -2) != LUA_TSTRING)
            luaL_error(L, "%s: keys must be strings", what);
        fn(std::string(lua_tostring(L, -2)));
        lua_pop(L, 1);
    }
}

[[noreturn]] void unknown_key(lua_State* L, const char* what, const std::string& key) {
    luaL_error(L, "%s: unknown key '%s'", what, key.c_str());
    std::abort(); // unreachable: luaL_error throws
}

void require_table(lua_State* L, int idx, const char* what) {
    if (!lua_istable(L, idx))
        luaL_error(L, "%s must be a table", what);
}

std::string lua_string_arg(lua_State* L, int idx, const char* what) {
    if (lua_type(L, idx) != LUA_TSTRING)
        luaL_error(L, "%s must be a string", what);
    size_t len = 0;
    const char* s = lua_tolstring(L, idx, &len);
    return std::string(s, len);
}

bool lua_bool_arg(lua_State* L, int idx, const char* what) {
    if (!lua_isboolean(L, idx))
        luaL_error(L, "%s must be a boolean", what);
    return lua_toboolean(L, idx) != 0;
}

double lua_number_arg(lua_State* L, int idx, const char* what) {
    if (lua_type(L, idx) != LUA_TNUMBER)
        luaL_error(L, "%s must be a number", what);
    const double v = lua_tonumber(L, idx);
    if (!std::isfinite(v))
        luaL_error(L, "%s must be a finite number", what);
    return v;
}

/// Whole numbers only reach the registry; a fraction rounds, a value far outside any
/// dryer's range is refused here so the cast cannot overflow.
int lua_int_arg(lua_State* L, int idx, const char* what) {
    const double v = lua_number_arg(L, idx, what);
    if (std::fabs(v) > kMaxIntegerInput)
        luaL_error(L, "%s is out of range", what);
    return static_cast<int>(std::lround(v));
}

/// "Plugin: <name>" for the box screen. The manifest name is plugin-controlled text, so it is
/// stripped of control characters and cut at a UTF-8 boundary until the whole note fits what
/// the registry accepts; a name that is not valid UTF-8 falls back to the plugin id.
std::string plugin_source_note(const Manifest& manifest) {
    const char* fmt = lv_tr("Plugin: %s");
    const int overhead = std::snprintf(nullptr, 0, fmt, "");
    const size_t budget = overhead >= 0 && static_cast<size_t>(overhead) < sd::kMaxHintBytes
                              ? sd::kMaxHintBytes - static_cast<size_t>(overhead)
                              : 0;
    std::string name = text_io::is_valid_utf8(manifest.name) ? manifest.name : manifest.id;
    name.erase(std::remove_if(name.begin(), name.end(),
                              [](char c) {
                                  const auto u = static_cast<unsigned char>(c);
                                  return u < 0x20 || u == 0x7f;
                              }),
               name.end());
    if (name.size() > budget) {
        size_t cut = budget;
        while (cut > 0 && (static_cast<unsigned char>(name[cut]) & 0xC0) == 0x80)
            --cut;
        name.resize(cut);
    }
    const int len = std::snprintf(nullptr, 0, fmt, name.c_str());
    if (len < 0)
        return {};
    std::string note(static_cast<size_t>(len) + 1, '\0');
    std::snprintf(note.data(), note.size(), fmt, name.c_str());
    note.resize(static_cast<size_t>(len));
    return note;
}

/// Length of the sequence at `idx`, raising when it is longer than `max`.
size_t read_sequence_length(lua_State* L, int idx, size_t max, const char* what) {
    require_table(L, idx, what);
    const size_t n = lua_rawlen(L, idx);
    if (n > max)
        luaL_error(L, "%s has too many entries (at most %d)", what, static_cast<int>(max));
    // A list is only its 1..n entries: any other key would be silently ignored otherwise.
    const int table = lua_absindex(L, idx);
    lua_pushnil(L);
    while (lua_next(L, table) != 0) {
        lua_pop(L, 1);
        const bool in_sequence = lua_type(L, -1) == LUA_TNUMBER && lua_isinteger(L, -1) &&
                                 lua_tointeger(L, -1) >= 1 &&
                                 static_cast<size_t>(lua_tointeger(L, -1)) <= n;
        if (!in_sequence)
            luaL_error(L, "%s must be a plain list of entries", what);
    }
    return n;
}

sd::Limits read_limits(lua_State* L, int idx) {
    require_table(L, idx, "limits");
    sd::Limits lim;
    bool seen[4] = {false, false, false, false};
    for_each_field(L, idx, "limits", [&](const std::string& key) {
        if (key == "min_temp") {
            lim.min_temp_c = static_cast<float>(lua_number_arg(L, -1, "limits.min_temp"));
            seen[0] = true;
        } else if (key == "max_temp") {
            lim.max_temp_c = static_cast<float>(lua_number_arg(L, -1, "limits.max_temp"));
            seen[1] = true;
        } else if (key == "min_minutes") {
            lim.min_minutes = lua_int_arg(L, -1, "limits.min_minutes");
            seen[2] = true;
        } else if (key == "max_minutes") {
            lim.max_minutes = lua_int_arg(L, -1, "limits.max_minutes");
            seen[3] = true;
        } else {
            unknown_key(L, "limits", key);
        }
    });
    static const char* const kNames[] = {"min_temp", "max_temp", "min_minutes", "max_minutes"};
    for (int i = 0; i < 4; ++i)
        if (!seen[i])
            luaL_error(L, "limits.%s is required", kNames[i]);
    return lim;
}

std::vector<sd::ZoneSpec> read_zone_specs(lua_State* L, int idx) {
    const size_t n = read_sequence_length(L, idx, sd::kMaxZonesPerDryer, "zones");
    std::vector<sd::ZoneSpec> zones;
    for (size_t i = 1; i <= n; ++i) {
        lua_rawgeti(L, idx, static_cast<lua_Integer>(i));
        require_table(L, -1, "a zones entry");
        sd::ZoneSpec z;
        bool has_id = false;
        for_each_field(L, -1, "zones entry", [&](const std::string& key) {
            if (key == "id") {
                z.id = lua_string_arg(L, -1, "zone id");
                has_id = true;
            } else if (key == "label") {
                z.label = lua_string_arg(L, -1, "zone label");
            } else {
                unknown_key(L, "zones entry", key);
            }
        });
        if (!has_id)
            luaL_error(L, "a zones entry needs an id");
        if (z.label.empty())
            z.label = z.id;
        zones.push_back(std::move(z));
        lua_pop(L, 1);
    }
    return zones;
}

std::vector<DryingPreset> read_presets(lua_State* L, int idx) {
    const size_t n = read_sequence_length(L, idx, sd::kMaxPresetsPerDryer, "presets");
    std::vector<DryingPreset> presets;
    for (size_t i = 1; i <= n; ++i) {
        lua_rawgeti(L, idx, static_cast<lua_Integer>(i));
        require_table(L, -1, "a presets entry");
        DryingPreset p;
        bool seen[3] = {false, false, false};
        for_each_field(L, -1, "presets entry", [&](const std::string& key) {
            if (key == "name") {
                p.name = lua_string_arg(L, -1, "preset name");
                seen[0] = true;
            } else if (key == "temp") {
                p.temp_c = static_cast<float>(lua_number_arg(L, -1, "preset temp"));
                seen[1] = true;
            } else if (key == "minutes") {
                p.duration_min = lua_int_arg(L, -1, "preset minutes");
                seen[2] = true;
            } else {
                unknown_key(L, "presets entry", key);
            }
        });
        if (!seen[0] || !seen[1] || !seen[2])
            luaL_error(L, "a presets entry needs name, temp and minutes");
        presets.push_back(std::move(p));
        lua_pop(L, 1);
    }
    return presets;
}

HeaterFault read_fault_name(lua_State* L, int idx) {
    const std::string name = lua_string_arg(L, idx, "a fault name");
    if (name == "overtemp")
        return HeaterFault::Overtemp;
    if (name == "sensor")
        return HeaterFault::SensorFault;
    if (name == "comms")
        return HeaterFault::CommsLoss;
    if (name == "other")
        return HeaterFault::Other;
    luaL_error(L, "unknown fault '%s' (use overtemp, sensor, comms or other)", name.c_str());
    return HeaterFault::Other;
}

/// A reading number: `false` clears it to "not reported" (NaN).
std::optional<float> read_clearable_float(lua_State* L, int idx, const char* what) {
    if (lua_isboolean(L, idx)) {
        if (lua_toboolean(L, idx))
            luaL_error(L, "%s must be a number or false", what);
        return std::numeric_limits<float>::quiet_NaN();
    }
    return static_cast<float>(lua_number_arg(L, idx, what));
}

/// A reading in whole minutes: `false` clears it to "not reported" (-1).
std::optional<int> read_clearable_minutes(lua_State* L, int idx, const char* what) {
    if (lua_isboolean(L, idx)) {
        if (lua_toboolean(L, idx))
            luaL_error(L, "%s must be a number or false", what);
        return -1;
    }
    const int minutes = lua_int_arg(L, idx, what);
    if (minutes < 0 || minutes > sd::kHostMaxMinutes) {
        luaL_error(L, "%s must be 0 to %d minutes", what, sd::kHostMaxMinutes);
    }
    return minutes;
}

void read_state(lua_State* L, int idx, sd::ZoneReading& z) {
    if (lua_isboolean(L, idx)) {
        if (lua_toboolean(L, idx))
            luaL_error(L, "zone state must be a string or false");
        z.active = false;
        z.phase = DryingPhase::Unknown;
        return;
    }
    const std::string s = lua_string_arg(L, idx, "zone state");
    if (s == "idle") {
        z.active = false;
        z.phase = DryingPhase::Unknown;
    } else if (s == "heating") {
        z.active = true;
        z.phase = DryingPhase::Heating;
    } else if (s == "holding") {
        z.active = true;
        z.phase = DryingPhase::Holding;
    } else if (s == "drying") {
        z.active = true;
        z.phase = DryingPhase::Unknown;
    } else {
        luaL_error(L, "unknown zone state '%s' (use idle, heating, holding or drying)", s.c_str());
    }
}

sd::ZoneReading read_zone_reading(lua_State* L, int idx) {
    require_table(L, idx, "a zone reading");
    sd::ZoneReading z;
    for_each_field(L, idx, "zone reading", [&](const std::string& key) {
        if (key == "temperature") {
            z.temperature_c = read_clearable_float(L, -1, "temperature");
        } else if (key == "humidity") {
            z.humidity_pct = read_clearable_float(L, -1, "humidity");
        } else if (key == "target") {
            z.target_temp_c = read_clearable_float(L, -1, "target");
        } else if (key == "remaining") {
            z.remaining_min = read_clearable_minutes(L, -1, "remaining");
        } else if (key == "duration") {
            z.duration_min = read_clearable_minutes(L, -1, "duration");
        } else if (key == "state") {
            read_state(L, -1, z);
        } else if (key == "keep_dry") {
            z.keep_dry = lua_bool_arg(L, -1, "keep_dry");
        } else if (key == "faults") {
            std::vector<HeaterFault> faults;
            if (!lua_isboolean(L, -1) || lua_toboolean(L, -1)) {
                if (lua_isboolean(L, -1))
                    luaL_error(L, "faults must be a table or false");
                const size_t n = read_sequence_length(L, -1, sd::kMaxFaultsPerZone, "faults");
                for (size_t i = 1; i <= n; ++i) {
                    lua_rawgeti(L, -1, static_cast<lua_Integer>(i));
                    faults.push_back(read_fault_name(L, -1));
                    lua_pop(L, 1);
                }
            }
            z.faults = std::move(faults);
        } else {
            unknown_key(L, "zone reading", key);
        }
    });
    return z;
}

sd::DryerReading read_reading(lua_State* L, int idx) {
    require_table(L, idx, "the reading");
    sd::DryerReading r;
    for_each_field(L, idx, "update", [&](const std::string& key) {
        if (key == "offline") {
            r.offline = lua_bool_arg(L, -1, "offline");
        } else if (key == "hint") {
            if (lua_isboolean(L, -1) && !lua_toboolean(L, -1))
                r.setup_hint = std::string();
            else
                r.setup_hint = lua_string_arg(L, -1, "hint");
        } else if (key == "max_temp") {
            r.max_temp_c = static_cast<float>(lua_number_arg(L, -1, "max_temp"));
        } else if (key == "max_minutes") {
            r.max_minutes = lua_int_arg(L, -1, "max_minutes");
        } else if (key == "presets") {
            r.presets = read_presets(L, lua_gettop(L));
        } else if (key == "zones") {
            require_table(L, -1, "zones");
            const int zones_idx = lua_gettop(L);
            size_t count = 0;
            for_each_field(L, zones_idx, "zones", [&](const std::string& zone_id) {
                if (++count > sd::kMaxZonesPerDryer)
                    luaL_error(L, "zones has too many entries (at most %d)",
                               static_cast<int>(sd::kMaxZonesPerDryer));
                r.zones.emplace_back(zone_id, read_zone_reading(L, -1));
            });
        } else {
            unknown_key(L, "update", key);
        }
    });
    return r;
}

// --- Callbacks the registry calls ----------------------------------------------------

AmsError runtime_gone() {
    return AmsError(AmsResult::NOT_CONNECTED, "the plugin that drives this dryer is not running");
}

/// Runs the Lua function behind `ref` as its own entry. The closure holds the runtime by
/// pointer; the token and faulted() say whether that pointer may still be used.
AmsError run_callback(LuaRuntime* rt, const LifetimeToken& token, int ref,
                      const LuaRuntime::PushFn& args) {
    if (token.expired() || rt->faulted())
        return runtime_gone();
    rt->invoke(ref, args);
    return AmsError();
}

sd::DryerControl make_control(LuaRuntime* rt, const DryerEntry& e) {
    LifetimeToken token = rt->token();
    sd::DryerControl c;
    c.start = [rt, token, ref = e.start_ref](const std::string& zone, int temp_c, int minutes) {
        return run_callback(rt, token, ref, [zone, temp_c, minutes](lua_State* co) {
            lua_pushlstring(co, zone.data(), zone.size());
            lua_pushinteger(co, temp_c);
            lua_pushinteger(co, minutes);
            return 3;
        });
    };
    c.stop = [rt, token, ref = e.stop_ref](const std::string& zone) {
        return run_callback(rt, token, ref, [zone](lua_State* co) {
            lua_pushlstring(co, zone.data(), zone.size());
            return 1;
        });
    };
    if (e.keep_dry_ref != LUA_NOREF) {
        c.set_keep_dry = [rt, token, ref = e.keep_dry_ref](const std::string& zone, bool on) {
            return run_callback(rt, token, ref, [zone, on](lua_State* co) {
                lua_pushlstring(co, zone.data(), zone.size());
                lua_pushboolean(co, on ? 1 : 0);
                return 2;
            });
        };
    }
    return c;
}

// --- helix.dryer ---------------------------------------------------------------------

/// Pushes a reference to the function at `idx`, raising when it is not one.
int ref_function(lua_State* L, int idx, const char* what) {
    if (!lua_isfunction(L, idx))
        luaL_error(L, "%s must be a function", what);
    return context(L).rt.ref_value(L, idx);
}

void release_entry(LuaRuntime& rt, DryerEntry& e) {
    for (int* ref : {&e.start_ref, &e.stop_ref, &e.keep_dry_ref}) {
        if (*ref != LUA_NOREF)
            rt.unref(*ref);
        *ref = LUA_NOREF;
    }
}

int dryer_native(lua_State* L) {
    sd::IStandaloneDryerSink& sink = sink_of(L);
    const std::string object = lua_string_arg(L, 1, "helix.dryer.native: object");
    bool printable = !object.empty() && object.size() <= kMaxNativeObjectBytes;
    for (unsigned char c : object)
        printable = printable && c >= 0x20 && c < 0x7f;
    if (!printable)
        return luaL_error(L, "helix.dryer.native: object must be 1 to %d printable ASCII bytes",
                          static_cast<int>(kMaxNativeObjectBytes));
    lua_pushboolean(L, sink.handled_natively(object) ? 1 : 0);
    return 1;
}

int dryer_register(lua_State* L) {
    forbid_in_check(L, "helix.dryer.register");
    sd::IStandaloneDryerSink& sink = sink_of(L);
    PluginContext& ctx = context(L);
    DryerState* st = dryer_state(L);
    require_table(L, 1, "helix.dryer.register: spec");

    sd::DryerSpec spec;
    // The host names the owner; a plugin never supplies source_note.
    spec.source_note = plugin_source_note(ctx.manifest);
    DryerEntry entry;
    bool has_limits = false, has_zones = false, has_keep_dry = false;

    // The refs are released if anything below raises or the sink refuses the spec.
    struct Release {
        LuaRuntime& rt;
        DryerEntry& e;
        bool armed = true;
        ~Release() {
            if (armed)
                release_entry(rt, e);
        }
    } release{ctx.rt, entry};

    for_each_field(L, 1, "helix.dryer.register", [&](const std::string& key) {
        if (key == "id") {
            spec.id = lua_string_arg(L, -1, "id");
        } else if (key == "name") {
            spec.name = lua_string_arg(L, -1, "name");
        } else if (key == "limits") {
            spec.limits = read_limits(L, -1);
            has_limits = true;
        } else if (key == "zones") {
            spec.zones = read_zone_specs(L, -1);
            has_zones = true;
        } else if (key == "presets") {
            spec.presets = read_presets(L, -1);
        } else if (key == "keep_dry") {
            require_table(L, -1, "keep_dry");
            spec.supports_keep_dry = true;
            has_keep_dry = true;
            for_each_field(L, -1, "keep_dry", [&](const std::string& k) {
                if (k == "off_stops_cycle")
                    spec.keep_dry_off_stops_cycle = lua_bool_arg(L, -1, "keep_dry.off_stops_cycle");
                else
                    unknown_key(L, "keep_dry", k);
            });
        } else if (key == "start") {
            entry.start_ref = ref_function(L, -1, "start");
        } else if (key == "stop") {
            entry.stop_ref = ref_function(L, -1, "stop");
        } else if (key == "set_keep_dry") {
            entry.keep_dry_ref = ref_function(L, -1, "set_keep_dry");
        } else {
            unknown_key(L, "helix.dryer.register", key);
        }
    });

    if (spec.id.empty())
        luaL_error(L, "helix.dryer.register: id is required");
    if (spec.name.empty())
        luaL_error(L, "helix.dryer.register: name is required");
    if (!has_limits)
        luaL_error(L, "helix.dryer.register: limits is required");
    if (!has_zones)
        luaL_error(L, "helix.dryer.register: zones is required");
    if (entry.start_ref == LUA_NOREF)
        luaL_error(L, "helix.dryer.register: start is required");
    if (entry.stop_ref == LUA_NOREF)
        luaL_error(L, "helix.dryer.register: stop is required");
    if (has_keep_dry && entry.keep_dry_ref == LUA_NOREF)
        luaL_error(L, "helix.dryer.register: set_keep_dry is required with keep_dry");
    if (!has_keep_dry && entry.keep_dry_ref != LUA_NOREF)
        luaL_error(L, "helix.dryer.register: set_keep_dry needs keep_dry");
    entry.id = spec.id;

    const std::string reason = sink.add_dryer(st->owner, spec, make_control(&ctx.rt, entry));
    if (!reason.empty())
        luaL_error(L, "helix.dryer.register: %s", reason.c_str());

    // The sink replaced any dryer of the same id; its callbacks are dropped with it.
    for (auto it = st->entries.begin(); it != st->entries.end();) {
        if (it->second.id == entry.id) {
            release_entry(ctx.rt, it->second);
            it = st->entries.erase(it);
        } else {
            ++it;
        }
    }
    release.armed = false;
    const uint64_t serial = st->next_serial++;
    st->entries.emplace(serial, entry);

    *static_cast<uint64_t*>(lua_newuserdatauv(L, sizeof(uint64_t), 0)) = serial;
    luaL_setmetatable(L, kDryerMeta);
    return 1;
}

DryerEntry& entry_of(lua_State* L, DryerState* st) {
    const uint64_t serial = *static_cast<uint64_t*>(luaL_checkudata(L, 1, kDryerMeta));
    auto it = st->entries.find(serial);
    if (it == st->entries.end())
        luaL_error(L, "this dryer was removed or replaced");
    return it->second;
}

int dryer_update(lua_State* L) {
    forbid_in_check(L, "dryer:update");
    sd::IStandaloneDryerSink& sink = sink_of(L);
    DryerState* st = dryer_state(L);
    const DryerEntry& e = entry_of(L, st);
    const sd::DryerReading reading = read_reading(L, 2);
    const std::string reason = sink.update_dryer(st->owner, e.id, reading);
    if (!reason.empty())
        luaL_error(L, "dryer:update: %s", reason.c_str());
    return 0;
}

int dryer_remove(lua_State* L) {
    forbid_in_check(L, "dryer:remove");
    sd::IStandaloneDryerSink& sink = sink_of(L);
    DryerState* st = dryer_state(L);
    const uint64_t serial = *static_cast<uint64_t*>(luaL_checkudata(L, 1, kDryerMeta));
    auto it = st->entries.find(serial);
    if (it == st->entries.end())
        return 0; // already removed or replaced: removing again is a no-op
    const std::string id = it->second.id;
    release_entry(context(L).rt, it->second);
    st->entries.erase(it);
    sink.remove_dryer(st->owner, id);
    return 0;
}

} // namespace

void install_dryer_bindings(PluginContext& ctx) {
    lua_State* L = ctx.rt.state();
    auto* state = new DryerState;
    state->owner = sd::plugin_owner(ctx.manifest.id);
    lua_pushlightuserdata(L, state);
    lua_rawsetp(L, LUA_REGISTRYINDEX, &g_dryer_state_key);
    // The sink is read at close time, not now: the owner keeps the context alive until
    // after the runtime is destroyed. Dropping the owner's dryers here also drops every
    // closure that holds this runtime.
    ctx.rt.on_close([state, &ctx] {
        if (ctx.backend.dryers)
            ctx.backend.dryers->remove_owner(state->owner);
        delete state;
    });

    new_locked_metatable(L, kDryerMeta);
    lua_newtable(L);
    static const luaL_Reg methods[] = {
        {"update", &dryer_update}, {"remove", &dryer_remove}, {nullptr, nullptr}};
    luaL_setfuncs(L, methods, 0);
    lua_setfield(L, -2, "__index");
    lua_pop(L, 1);

    static const luaL_Reg fns[] = {
        {"native", &dryer_native}, {"register", &dryer_register}, {nullptr, nullptr}};
    lua_getglobal(L, "helix");
    lua_newtable(L);
    luaL_setfuncs(L, fns, 0);
    lua_setfield(L, -2, "dryer");
    lua_pop(L, 1);
}

} // namespace helix::plugin

#endif // HELIX_HAS_PLUGINS
