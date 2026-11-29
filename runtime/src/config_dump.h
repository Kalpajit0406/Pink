// Config precedence + dump (cluster E, round 3).
//
// Fork evidence: crates/victory-core/src/config.rs (env > config file >
// defaults) + `victory.exe config` (shows the active config).
//
// Pink's ACTUAL precedence (documented here, and implemented the same way
// in scripts/pink-config.py and scripts/windows-boot/boot.ps1 — the three
// must agree):
//   1. explicit operator overrides (boot.ps1 -SetEnv / trailing KEY=VALUE)
//   2. pink-settings.txt (the saved-settings file, see #31)
//   3. process environment (shell vars + launcher_config.json profile,
//      which the launcher exports into the shell)
//   4. boot.ps1's built-in defaults
//   5. the runtime's compiled-in defaults (lowest)
//
// "Which settings was that run on?" is answered by dumping the resolved
// config: boot.ps1 prints the effective env at launch ([boot] env lines),
// and scripts/pink-config.py --dump resolves the same precedence offline.
// This header is the runtime half: resolve() merges the layers the runtime
// can see (explicit overrides are applied by the launcher before the
// process starts, so at runtime they arrive inside the process env; the
// caller passes the settings-file content as pre-parsed pairs). Settings-file
// and JSON parsing live in scripts/pink-config.py; the runtime side takes
// pre-parsed key/value pairs so the two parsers cannot drift.
#pragma once

#include <algorithm>
#include <cstdio>
#include <string>
#include <utility>
#include <vector>

namespace leonida::config_dump {

using Pair = std::pair<std::string, std::string>;
using Table = std::vector<Pair>;

// Look a key up in a table; empty when absent.
inline std::string lookup(const Table& table, const std::string& key) {
    for (const auto& pair : table) {
        if (pair.first == key) return pair.second;
    }
    return std::string();
}

// Resolve one key: saved settings win over the process env (which carries
// the launcher profile); the env wins over the built-in default. Explicit
// operator overrides arrive inside the process env (the launcher applies
// them before the process starts), so they are the env layer here.
inline std::string resolve_key(const std::string& key, const std::string& env_value,
                               const Table& settings_file,
                               const std::string& builtin_default) {
    const std::string from_settings = lookup(settings_file, key);
    if (!from_settings.empty()) return from_settings;
    if (!env_value.empty()) return env_value;
    return builtin_default;
}

// Merge whole tables into one resolved table, in precedence order. Keys
// present in a higher layer are never overwritten by a lower one. Order:
// settings file, then process env, then built-in defaults.
inline Table resolve_all(const Table& settings_file, const Table& env,
                         const Table& builtin_defaults) {
    Table resolved = builtin_defaults;
    auto put = [&resolved](const Table& layer) {
        for (const auto& pair : layer) {
            bool seen = false;
            for (auto& existing : resolved) {
                if (existing.first == pair.first) {
                    existing.second = pair.second;
                    seen = true;
                    break;
                }
            }
            if (!seen) resolved.push_back(pair);
        }
    };
    put(env);
    put(settings_file);
    std::sort(resolved.begin(), resolved.end(),
              [](const Pair& a, const Pair& b) { return a.first < b.first; });
    return resolved;
}

// The dump: one "[rt] config: KEY=VALUE" line per resolved entry, plus the
// source of each layer, so a run log answers "which settings was that run
// on?" without the launcher's stdout.
inline void dump(const Table& resolved, const char* settings_source) {
    std::fprintf(stderr, "[rt] config: precedence -SetEnv/KEY=VALUE > pink-settings.txt > "
                         "env (incl. launcher profile) > boot.ps1 defaults\n");
    if (settings_source != nullptr && *settings_source != '\0')
        std::fprintf(stderr, "[rt] config: settings file %s\n", settings_source);
    for (const auto& pair : resolved) {
        std::fprintf(stderr, "[rt] config: %s=%s\n", pair.first.c_str(), pair.second.c_str());
    }
    std::fflush(stderr);
}

}  // namespace leonida::config_dump
