// LEONIDA_* on/off switches: one helper pair, read once.
//
// Fork evidence: crates/victory-gpu/src/switch.rs:5-69 (`toggled!` = on unless
// the value is exactly "0"; `asked_for!` = on only when the value is exactly
// "1"; values cached in a OnceLock, read once; the A/B harness flips them live).
//
// The bug class this kills: round 2's review caught two ad-hoc parsers where
// "off" ENABLED the feature. Every new LEONIDA_* boolean must go through
// these two functions; do not add another getenv-based boolean parser.
//
// Semantics (pinned by runtime/test/env_switch_test.cpp):
//   leonida_env_toggled(name)   unset -> true;  "0" -> false; anything else (including "off") -> true
//   leonida_env_asked_for(name) unset -> false; "1" -> true;  anything else (including "off") -> false
//
// Live flips: only the A/B harness may change a value after the first read,
// through leonida_env_set_ab_lookup() (registered by ab_harness.h). No other
// live-flip support is built: the harness is the one caller that needs it,
// and a general live-flip mechanism would re-introduce the stale-read bugs
// this pair exists to prevent. A name the harness owns is decided by the
// harness on every call; a name it does not own uses the cached env value.
//
// Portable: no Windows headers, no Vulkan. Safe to include from any TU.
#pragma once

#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>

namespace leonida {

// Optional A/B override: returns true and sets *out when `name` is owned by
// the A/B harness (see ab_harness.h); false otherwise. Registered once by
// the harness; null when no harness is active.
using env_ab_lookup_fn = bool (*)(const char* name, bool* out);

inline env_ab_lookup_fn& env_ab_lookup_slot() {
    static env_ab_lookup_fn lookup = nullptr;
    return lookup;
}

inline void leonida_env_set_ab_lookup(env_ab_lookup_fn lookup) {
    env_ab_lookup_slot() = lookup;
}

// Read-once cache: one entry per (name, kind). The first read wins for the
// life of the process, matching the fork's OnceLock behaviour.
struct env_cache {
    std::mutex mutex;
    std::unordered_map<std::string, bool> toggled;
    std::unordered_map<std::string, bool> asked_for;
};

inline env_cache& env_cache_instance() {
    static env_cache cache;
    return cache;
}

inline bool leonida_env_read_toggled_uncached(const char* name) {
    if (name == nullptr) return true;
    const char* value = std::getenv(name);
    if (value == nullptr) return true;
    return std::strcmp(value, "0") != 0;
}

inline bool leonida_env_read_asked_for_uncached(const char* name) {
    if (name == nullptr) return false;
    const char* value = std::getenv(name);
    if (value == nullptr) return false;
    return std::strcmp(value, "1") == 0;
}

// On unless the value is exactly "0". Unset counts as on.
inline bool leonida_env_toggled(const char* name) {
    if (name != nullptr) {
        bool out = false;
        if (env_ab_lookup_fn lookup = env_ab_lookup_slot(); lookup != nullptr && lookup(name, &out))
            return out;
    }
    env_cache& cache = env_cache_instance();
    std::lock_guard<std::mutex> guard(cache.mutex);
    const auto it = cache.toggled.find(name == nullptr ? "" : name);
    if (it != cache.toggled.end()) return it->second;
    const bool value = leonida_env_read_toggled_uncached(name);
    cache.toggled.emplace(name == nullptr ? "" : name, value);
    return value;
}

// On only when the value is exactly "1". Unset counts as off.
inline bool leonida_env_asked_for(const char* name) {
    if (name != nullptr) {
        bool out = false;
        if (env_ab_lookup_fn lookup = env_ab_lookup_slot(); lookup != nullptr && lookup(name, &out))
            return out;
    }
    env_cache& cache = env_cache_instance();
    std::lock_guard<std::mutex> guard(cache.mutex);
    const auto it = cache.asked_for.find(name == nullptr ? "" : name);
    if (it != cache.asked_for.end()) return it->second;
    const bool value = leonida_env_read_asked_for_uncached(name);
    cache.asked_for.emplace(name == nullptr ? "" : name, value);
    return value;
}

}  // namespace leonida
